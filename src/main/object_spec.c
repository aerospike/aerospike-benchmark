// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

//==========================================================
// Includes.
//

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>

#include <aerospike/as_orderedmap.h>
#include <aerospike/as_pair.h>
#include <aerospike/as_string.h>
#include <aerospike/as_vector.h>
#include <citrusleaf/alloc.h>

#ifdef _TEST
// include libcheck so we can ck_assert in the validation methods below
#include <check.h>
#endif /* _TEST */

#include <common.h>
#include <object_spec.h>


//==========================================================
// Typedefs & constants.
//

// parsing a list currently
#define CONSUMER_TYPE_LIST 0x0
// parsing a map currently
#define CONSUMER_TYPE_MAP  0x1

// in a map and expecting the key next
#define MAP_KEY  0x0
// in a map and expecting the value next
#define MAP_VAL  0x1
// key and value already given, expecing the map to be closed with a '}'
#define MAP_DONE 0x2

struct consumer_state_s {
	// the character which denotes the end of this bin spec
	char delimiter;

	// one of CONSUMER_TYPE_LIST or CONSUMER_TYPE_MAP
	uint8_t type;

	// used only for the map, can be one of MAP_KEY, MAP_VAL, or MAP_DONE
	uint8_t state;

	// set to false by anything that is randomized, meaning if it's true by the
	// time this list/map is finished being parsed, the entire collection is
	// const and can be turned into an as_val
	bool is_const;

	// a pointer to the bin spec that is being built at this layer
	struct bin_spec_s* bin_spec;

	struct consumer_state_s* parent;

	// the vector of bin_specs used to build a list, or the vector of
	// bin_spec_kv_pair's used to build a map
	as_vector* list_builder;

	// the length of the list, accounting for multipliers
	uint32_t list_len;

	// how many lists and maps enclose this one, counting itself
	uint32_t depth;

	// how many bin_specs of the last element in list_builder are initialized,
	// and so freed by _destroy_consumer_states: 0 or 1 for a list element, 0 to
	// 2 for a map's key/value pair (the key, then the value)
	uint8_t n_last_init;
};


//==========================================================
// Forward declarations.
//

LOCAL_HELPER void _print_parse_error(const char* err_msg, const char* obj_spec_str,
		const char* err_loc);
LOCAL_HELPER void bin_spec_free(struct bin_spec_s* bin_spec);
LOCAL_HELPER bool _consumer_state_map_repeat_const_key(struct consumer_state_s* state,
		const struct bin_spec_s* bin_spec);
LOCAL_HELPER void _destroy_consumer_states(struct consumer_state_s* state);
LOCAL_HELPER void _last_initialized(struct consumer_state_s* state);
LOCAL_HELPER int _parse_bin_types(as_vector* bin_specs, as_vector* bin_names,
		uint32_t* n_bins, const char* const obj_spec_str);
LOCAL_HELPER bool _bin_spec_has_gen(const struct bin_spec_s* bin_spec);
LOCAL_HELPER int _populate(const obj_spec_t* obj_spec, as_record* rec,
		as_random* random, const as_bin_name* names, uint32_t* write_bins,
		uint32_t n_write_bins, float compression_ratio,
		const uint64_t* record_seed);
LOCAL_HELPER int _parse_const_val(const char* const obj_spec_str,
		const char** stream, struct bin_spec_s* bin_spec, char delim, uint8_t type, uint8_t map_state);
LOCAL_HELPER void bin_spec_free(struct bin_spec_s* bin_spec);
LOCAL_HELPER as_val* _gen_random_bool(as_random* random);
LOCAL_HELPER as_val* _gen_random_int(uint8_t range, as_random* random);
LOCAL_HELPER uint64_t raw_to_alphanum(uint64_t n);
LOCAL_HELPER as_val* _gen_random_str(uint32_t length, as_random* random);
LOCAL_HELPER as_val* _gen_random_bytes(uint32_t length, as_random* random,
		float compression_ratio);
LOCAL_HELPER as_val* _gen_random_double(as_random* random);
LOCAL_HELPER as_val* _gen_random_list(const struct bin_spec_s* bin_spec,
		as_random* random, float compression_ratio);
LOCAL_HELPER as_val* _gen_random_map(const struct bin_spec_s* bin_spec,
		as_random* random, float compression_ratio);
LOCAL_HELPER as_val* bin_spec_random_val(const struct bin_spec_s* bin_spec,
		as_random* random, float compression_ratio);
LOCAL_HELPER size_t _sprint_bin(const struct bin_spec_s* bin, char** out_str,
		size_t str_size);

#ifdef _TEST
LOCAL_HELPER bool _dbg_as_val_cmp(const as_val* v1, const as_val* v2, bool do_assert);
LOCAL_HELPER bool _dbg_as_bool_cmp(const as_boolean* b1, const as_boolean* b2, bool do_assert);
LOCAL_HELPER bool _dbg_as_int_cmp(const as_integer* i1, const as_integer* i2, bool do_assert);
LOCAL_HELPER bool _dbg_as_string_cmp(const as_string* s1, const as_string* s2, bool do_assert);
LOCAL_HELPER bool _dbg_as_double_cmp(const as_double* d1, const as_double* d2, bool do_assert);
LOCAL_HELPER bool _dbg_as_list_cmp(const as_list* l1, const as_list* l2, bool do_assert);
LOCAL_HELPER bool _dbg_as_map_cmp(const as_map* m1, const as_map* m2, bool do_assert);

LOCAL_HELPER bool _dbg_validate_bool(as_boolean* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_int(uint8_t range, as_integer* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_string(uint32_t length, as_string* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_bytes(uint32_t length, as_bytes* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_double(as_double* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_list(const struct bin_spec_s* bin_spec,
		const as_list* as_val, bool do_assert);
LOCAL_HELPER bool _dbg_validate_map(const struct bin_spec_s* bin_spec,
		const as_map* val, bool do_assert);
LOCAL_HELPER uint8_t
_bin_spec_get_type(const struct bin_spec_s* bin_spec);
LOCAL_HELPER bool
_bin_spec_is_const(const struct bin_spec_s* bin_spec);
#endif /* _TEST */


//==========================================================
// Inlines and macros.
//

LOCAL_HELPER bool
_as_orderedmap_merge(const as_val* key, const as_val* value, void* udata)
{
	as_orderedmap* map = (as_orderedmap*) udata;
	as_val_reserve(key);
	as_val_reserve(value);
	as_orderedmap_set(map, key, value);
	return true;
}

LOCAL_HELPER bool
_keep_iterating(const as_val* key, const as_val* value, void* udata)
{
	(void) key;
	(void) value;
	(void) udata;
	return true;
}

LOCAL_HELPER as_val*
_as_val_copy(const as_val* val)
{
	switch (val->type) {
		case AS_BOOLEAN:
			if (as_boolean_get(as_boolean_fromval(val))) {
				return (as_val*) &as_true;
			}
			else {
				return (as_val*) &as_false;
			}
		case AS_INTEGER:
			return (as_val*) as_integer_new(as_integer_get(as_integer_fromval(val)));
		case AS_STRING: {
			char* str_cpy = strdup(as_string_get(as_string_fromval(val)));
			return (as_val*) as_string_new(str_cpy, true);
		}
		case AS_DOUBLE:
			return (as_val*) as_double_new(as_double_get(as_double_fromval(val)));
		case AS_LIST: {
			as_arraylist* list = (as_arraylist*) as_list_fromval((as_val*) val);
			as_arraylist* list_cpy = as_arraylist_new(as_arraylist_size(list),
					list->block_size);
			for (uint32_t i = 0; i < as_arraylist_size(list); i++) {
				as_val* v = as_arraylist_get(list, i);
				as_val_reserve(v);
				as_arraylist_append(list_cpy, v);
			}
			return (as_val*) list_cpy;
		}
		case AS_MAP: {
			as_orderedmap* map = (as_orderedmap*) as_map_fromval(val);
			as_orderedmap* map_cpy = as_orderedmap_new(map->capacity);
			as_orderedmap_foreach(map, _as_orderedmap_merge, map_cpy);
			return (as_val*) map_cpy;
		}
		default:
			fprintf(stderr, "Cannot copy as_val of type %u\n", val->type);
			return NULL;
	}
}

LOCAL_HELPER bool
_as_orderedmap_merge_cpy(const as_val* key, const as_val* value, void* udata)
{
	as_orderedmap* map = (as_orderedmap*) udata;
	key = _as_val_copy(key);
	value = _as_val_copy(value);
	as_orderedmap_set(map, key, value);
	return true;
}

/*
 * converts a bytevector of 8 values between 0-35 to a bytevector of 8
 * alphanumeric characters
 */
LOCAL_HELPER inline uint64_t
raw_to_alphanum(uint64_t n)
{
	uint64_t x, y;
	// offset each value so 0-9 don't have the 6'th bit set and the rest do
	n += 0x3636363636363636LU;
	// take each value with the 6'th bit set (designated to be alphabetical
	// characters) and make another bytevector with their first bit set
	x = (n >> 6) & 0x0101010101010101LU;
	// take each value whose first bit isn't set in x and turn it into 0x7a
	// (which will act like -6 when we add in the end)
	y = (x + 0x7f7f7f7f7f7f7f7fLU) & 0x7a7a7a7a7a7a7a7aLU;
	// turn each byte in x with value 0x01 into 0x31
	x |= x << 5;
	n += x + y;
	return n & 0x7f7f7f7f7f7f7f7fLU;
}

#ifdef _TEST

LOCAL_HELPER inline uint8_t
_bin_spec_get_type(const struct bin_spec_s* bin_spec)
{
	return bin_spec->type & BIN_SPEC_TYPE_MASK;
}

LOCAL_HELPER inline bool
_bin_spec_is_const(const struct bin_spec_s* bin_spec)
{
	return (bin_spec->type & BIN_SPEC_TYPE_CONST) != 0;
}

#define do_ck_assert_msg(cond, ...) \
	if (do_assert) { \
		ck_assert_msg(cond, __VA_ARGS__); \
	} \
	else if (!(cond)) { \
		fprintf(stderr, __VA_ARGS__); \
		return false; \
	}

#define do_ck_assert(cond) \
	if (do_assert) { \
		ck_assert(cond); \
	} \
	else if (!(cond)) { \
		return false; \
	}

#define do_ck_assert_uint_eq(i1, i2) \
	if (do_assert) { \
		ck_assert_uint_eq(i1, i2); \
	} \
	else if ((i1) != (i2)) { \
		return false; \
	}

#define do_ck_assert_int_eq(i1, i2) \
	if (do_assert) { \
		ck_assert_int_eq(i1, i2); \
	} \
	else if ((i1) != (i2)) { \
		return false; \
	}

#define do_ck_assert_float_eq(f1, f2) \
	if (do_assert) { \
		ck_assert_float_eq(f1, f2); \
	} \
	else if ((f1) != (f2)) { \
		return false; \
	}

#define do_ck_assert_str_eq(s1, s2) \
	if (do_assert) { \
		ck_assert_str_eq(s1, s2); \
	} \
	else if (strcmp((s1), (s2)) != 0) { \
		return false; \
	}

struct as_orderedmap_cmp_state {
	// a pointer to the other hashmap being compared to (against the hashmap
	// being iterated over)
	const as_map* other;
	// defaults to true, set to false when a mismatch is found
	bool same;
	bool do_assert;
};

LOCAL_HELPER bool
_dbg_as_map_cmp_fn(const as_val* key, const as_val* value, void* udata)
{
	struct as_orderedmap_cmp_state* c = (struct as_orderedmap_cmp_state*) udata;
	const as_map* other = c->other;
	bool do_assert = c->do_assert;

	as_val* other_v = as_map_get(other, key);
	if (other_v == NULL) {
		c->same = false;
		do_ck_assert_msg(other_v != NULL, "Key %s not found in other map",
				as_val_tostring(key));
	}

	if (!_dbg_as_val_cmp(value, other_v, do_assert)) {
		c->same = false;
		do_ck_assert_msg(other_v != NULL, "Values for key %s did not match in "
				"maps: %s vs %s",
				as_val_tostring(key), as_val_tostring(value), as_val_tostring(other_v));
	}
	return true;
}

#endif /* _TEST */


//==========================================================
// Public API.
//

int
obj_spec_parse(struct obj_spec_s* base_obj, const char* obj_spec_str)
{
	int err;
	// use as_vector to build the list of bin_specs, as it has dynamic sizing
	as_vector bin_specs;
	as_vector bin_names;
	uint32_t n_bins;

	// begin with a capacity of 8
	as_vector_inita(&bin_specs, sizeof(struct bin_spec_s),
			DEFAULT_LIST_BUILDER_CAPACITY);
	as_vector_inita(&bin_names, sizeof(char*), DEFAULT_LIST_BUILDER_CAPACITY);

	err = _parse_bin_types(&bin_specs, &bin_names, &n_bins, obj_spec_str);
	if (!err) {
		// copy the vector into base_obj before cleaning up
		uint32_t n_specs = bin_specs.size;
		base_obj->bin_specs = as_vector_to_array(&bin_specs, &base_obj->n_bin_specs);

		base_obj->bin_names = NULL;
		for (uint32_t i = 0; i < bin_names.size; i++) {
			if (*(char**) as_vector_get(&bin_names, i) != NULL) {
				uint32_t n_names;
				base_obj->bin_names = as_vector_to_array(&bin_names, &n_names);
				break;
			}
		}

		base_obj->has_gen = false;
		for (uint32_t i = 0; i < n_specs; i++) {
			if (_bin_spec_has_gen(&base_obj->bin_specs[i])) {
				base_obj->has_gen = true;
				break;
			}
		}

		// n_bins is initialized by _parse_bin_types
#ifdef __linux__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif /* __linux__ */
		base_obj->n_bin_specs = n_bins;
#ifdef __linux__
#pragma GCC diagnostic pop
#endif /* __linux__ */

		base_obj->valid = true;
	}
	else {
		for (uint32_t i = 0; i < bin_names.size; i++) {
			cf_free(*(char**) as_vector_get(&bin_names, i));
		}
		base_obj->valid = false;
	}

	// on failure _parse_bin_types has already destroyed bin_specs with the
	// rest of its state
	if (!err) {
		as_vector_destroy(&bin_specs);
	}
	as_vector_destroy(&bin_names);
	return err;
}

void
obj_spec_free(struct obj_spec_s* obj_spec)
{
	if (obj_spec->valid) {
		uint32_t n_specs = 0;
		for (uint32_t i = 0, cnt = 0; cnt < obj_spec->n_bin_specs; i++) {
			cnt += obj_spec->bin_specs[i].n_repeats;
			bin_spec_free(&obj_spec->bin_specs[i]);
			n_specs++;
		}
		if (obj_spec->bin_names != NULL) {
			for (uint32_t i = 0; i < n_specs; i++) {
				cf_free(obj_spec->bin_names[i]);
			}
			cf_free(obj_spec->bin_names);
		}
		cf_free(obj_spec->bin_specs);
		obj_spec->valid = false;
	}
}

bool
obj_spec_is_valid(obj_spec_t* obj_spec)
{
	return obj_spec->valid;
}

void
obj_spec_move(struct obj_spec_s* dst, struct obj_spec_s* src)
{
	// you can only move from a valid src
	assert(src->valid);
	__builtin_memcpy(dst, src, offsetof(struct obj_spec_s, valid));
	dst->valid = true;
	src->valid = false;
}


void
obj_spec_shallow_copy(struct obj_spec_s* dst, const struct obj_spec_s* src)
{
	__builtin_memcpy(dst, src, offsetof(struct obj_spec_s, valid));
	dst->valid = false;
}


uint32_t
obj_spec_n_bins(const struct obj_spec_s* obj_spec)
{
	return obj_spec->n_bin_specs;
}

bool
obj_spec_has_generators(const obj_spec_t* obj_spec)
{
	return obj_spec->has_gen;
}

bool
obj_spec_has_bin_names(const obj_spec_t* obj_spec)
{
	return obj_spec->bin_names != NULL;
}

LOCAL_HELPER uint32_t
_obj_spec_locate(const obj_spec_t* obj_spec, uint32_t bin_idx,
		uint32_t* repeat_idx)
{
	uint32_t i = 0;
	uint32_t tot = 0;
	for (;;) {
		uint32_t n_reps = obj_spec->bin_specs[i].n_repeats;
		if (tot + n_reps > bin_idx) {
			break;
		}
		tot += n_reps;
		i++;
	}
	*repeat_idx = bin_idx - tot;
	return i;
}

void
obj_spec_bin_name(const obj_spec_t* obj_spec, uint32_t bin_idx,
		const char* base, as_bin_name out)
{
	if (obj_spec->bin_names != NULL) {
		uint32_t rep;
		uint32_t spec_idx = _obj_spec_locate(obj_spec, bin_idx, &rep);
		const char* name = obj_spec->bin_names[spec_idx];
		if (name != NULL) {
			gen_bin_name(out, name, rep);
			return;
		}
	}
	gen_bin_name(out, base, bin_idx);
}

int
obj_spec_resolve_bin_names(const obj_spec_t* obj_spec, const char* base,
		as_bin_name* out)
{
	uint32_t n_bins = obj_spec->n_bin_specs;
	for (uint32_t i = 0; i < n_bins; i++) {
		obj_spec_bin_name(obj_spec, i, base, out[i]);
	}
	for (uint32_t i = 0; i < n_bins; i++) {
		for (uint32_t j = i + 1; j < n_bins; j++) {
			if (strcmp(out[i], out[j]) == 0) {
				fprintf(stderr, "Bins %u and %u of the object spec would both be "
						"named \"%s\"\n", i + 1, j + 1, out[i]);
				return -1;
			}
		}
	}
	return 0;
}

const struct bin_spec_s*
obj_spec_bin_spec(const obj_spec_t* obj_spec, uint32_t bin_idx)
{
	uint32_t rep;
	return &obj_spec->bin_specs[_obj_spec_locate(obj_spec, bin_idx, &rep)];
}

as_val*
obj_spec_bin_spec_gen_val(const struct bin_spec_s* bin_spec, as_random* random,
		float compression_ratio)
{
	return bin_spec_random_val(bin_spec, random, compression_ratio);
}

as_val*
obj_spec_gen_bin_val(const obj_spec_t* obj_spec, uint32_t bin_idx,
		as_random* random, float compression_ratio)
{
	return bin_spec_random_val(obj_spec_bin_spec(obj_spec, bin_idx), random,
			compression_ratio);
}

#ifdef _TEST
as_val*
obj_spec_gen_map_key(const obj_spec_t* obj_spec, uint32_t bin_idx,
		as_random* random)
{
	const struct bin_spec_s* bin_spec = obj_spec_bin_spec(obj_spec, bin_idx);
	if ((bin_spec->type & BIN_SPEC_TYPE_MASK) != BIN_SPEC_TYPE_MAP ||
			(bin_spec->type & BIN_SPEC_TYPE_CONST) != 0 ||
			bin_spec->map.n_entries == 0) {
		return NULL;
	}
	return bin_spec_random_val(&bin_spec->map.kv_pairs[0].key, random, 1.f);
}
#endif /* _TEST */

bool
obj_spec_bin_name_compatible(const obj_spec_t* obj_spec, const char* bin_name)
{
	if (bin_name_too_large(strlen(bin_name), obj_spec->n_bin_specs)) {
		// if the key name is too long to fit every key we'll end up generating
		// in an as_bin_name, return an error
		if (obj_spec->n_bin_specs == 1) {
			fprintf(stderr, "Key name \"%s\" will exceed the maximum number of "
					"allowed characters in a single bin (%s)\n",
					bin_name, bin_name);
		}
		else {
			fprintf(stderr, "Key name \"%s\" will exceed the maximum number of "
					"allowed characters in a single bin (%s_%d)\n",
					bin_name, bin_name, obj_spec->n_bin_specs);
		}
		return false;
	}
	return true;
}

#ifdef _TEST
int
obj_spec_populate_bins(const struct obj_spec_s* obj_spec, as_record* rec,
		as_random* random, const char* bin_name, uint32_t* write_bins,
		uint32_t n_write_bins, float compression_ratio)
{
	uint32_t n_bins = obj_spec->n_bin_specs;
	as_bin_name* names = (as_bin_name*) cf_malloc(n_bins * sizeof(as_bin_name));
	for (uint32_t i = 0; i < n_bins; i++) {
		obj_spec_bin_name(obj_spec, i, bin_name, names[i]);
	}
	int ret = _populate(obj_spec, rec, random, (const as_bin_name*) names,
			write_bins, n_write_bins, compression_ratio, NULL);
	cf_free(names);
	return ret;
}
#endif /* _TEST */

int
obj_spec_populate_bins_named(const obj_spec_t* obj_spec, as_record* rec,
		as_random* random, const as_bin_name* bin_names, uint32_t* write_bins,
		uint32_t n_write_bins, float compression_ratio,
		const uint64_t* record_seed)
{
	return _populate(obj_spec, rec, random, bin_names, write_bins,
			n_write_bins, compression_ratio, record_seed);
}

LOCAL_HELPER int
_populate(const obj_spec_t* obj_spec, as_record* rec, as_random* random,
		const as_bin_name* names, uint32_t* write_bins, uint32_t n_write_bins,
		float compression_ratio, const uint64_t* record_seed)
{
	uint32_t n_bin_specs =
		write_bins == NULL ? obj_spec->n_bin_specs : n_write_bins;
	as_bins* bins = &rec->bins;
	as_random bin_random;

	if (n_bin_specs > bins->capacity) {
		fprintf(stderr, "Not enough bins allocated for obj_spec\n");
		return -1;
	}

	if (write_bins == NULL) {
		for (uint32_t i = 0, cnt = 0; cnt < n_bin_specs; i++) {
			const struct bin_spec_s* bin_spec = &obj_spec->bin_specs[i];

			for (uint32_t j = 0; j < bin_spec->n_repeats; j++, cnt++) {
				as_random* r = random;
				if (record_seed != NULL) {
					seed_as_random(&bin_random, *record_seed, cnt);
					r = &bin_random;
				}
				as_val* val = bin_spec_random_val(bin_spec, r,
						compression_ratio);

				if (val == NULL) {
					return -1;
				}

				if (!as_record_set(rec, names[cnt], (as_bin_value*) val)) {
					// failed to set a record, meaning we ran out of space
					fprintf(stderr, "Not enough free bin slots in record\n");
					as_val_destroy(val);
					return -1;
				}
			}
		}
	}
	else {
		FOR_EACH_WRITE_BIN(write_bins, n_write_bins, obj_spec, _k, idx, bin_spec) {
			as_random* r = random;
			if (record_seed != NULL) {
				seed_as_random(&bin_random, *record_seed, idx);
				r = &bin_random;
			}
			as_val* val = bin_spec_random_val(bin_spec, r,
					compression_ratio);

			if (val == NULL) {
				return -1;
			}

			if (!as_record_set(rec, names[idx], (as_bin_value*) val)) {
				// failed to set a record, meaning we ran out of space
				fprintf(stderr, "Not enough free bin slots in record\n");
				as_val_destroy(val);
				return -1;
			}
		}
		END_FOR_EACH_WRITE_BIN(write_bins, n_write_bins, _k, idx);
	}

	return 0;
}


as_val*
obj_spec_gen_value(const struct obj_spec_s* obj_spec, as_random* random,
		uint32_t* write_bins, uint32_t n_write_bins)
{
	return obj_spec_gen_compressible_value(obj_spec, random, write_bins,
			n_write_bins, 1.f);
}

as_val*
obj_spec_gen_compressible_value(const struct obj_spec_s* obj_spec,
		as_random* random, uint32_t* write_bins, uint32_t n_write_bins,
		float compression_ratio)
{

	if (write_bins == NULL) {
		struct bin_spec_s tmp_list;
		tmp_list.type = BIN_SPEC_TYPE_LIST;
		tmp_list.list.length = obj_spec->n_bin_specs;
		tmp_list.list.list = obj_spec->bin_specs;
		return bin_spec_random_val(&tmp_list, random, compression_ratio);
	}
	else {
		as_arraylist* list = as_arraylist_new(n_write_bins, 0);

		FOR_EACH_WRITE_BIN(write_bins, n_write_bins, obj_spec, _k, _idx, bin_spec) {
			as_val* val = bin_spec_random_val(bin_spec, random,
					compression_ratio);

			if (val == NULL) {
				as_list_destroy((as_list*) list);
				return NULL;
			}

			as_list_append((as_list*) list, val);
		}
		END_FOR_EACH_WRITE_BIN(write_bins, n_write_bins, _k, _idx);

		return (as_val*) list;
	}
}

void
snprint_obj_spec(const struct obj_spec_s* obj_spec, char* out_str,
		size_t str_size)
{
	for (uint32_t i = 0, cnt = 0; cnt < obj_spec->n_bin_specs; i++) {
		if (obj_spec->bin_names != NULL && obj_spec->bin_names[i] != NULL) {
			sprint(&out_str, str_size, "%s=", obj_spec->bin_names[i]);
		}
		str_size = _sprint_bin(&obj_spec->bin_specs[i], &out_str, str_size);

		cnt += obj_spec->bin_specs[i].n_repeats;

		if (cnt != obj_spec->n_bin_specs && str_size > 0) {
			sprint(&out_str, str_size, ", ");
		}
	}
	// null-terminate in case str was never written to
	*out_str = '\0';
}

#ifdef _TEST

void
_dbg_obj_spec_assert_valid(const struct obj_spec_s* obj_spec,
		const as_record* rec, uint32_t* write_bins, uint32_t n_write_bins,
		const char* bin_name)
{
	as_bin_name name;

	if (write_bins == NULL) {
		for (uint32_t i = 0, cnt = 0; cnt < obj_spec->n_bin_specs; i++) {
			const struct bin_spec_s* bin_spec = &obj_spec->bin_specs[i];

			for (uint32_t j = 0; j < bin_spec->n_repeats; j++, cnt++) {
				obj_spec_bin_name(obj_spec, cnt, bin_name, name);

				as_val* val = (as_val*) as_record_get(rec, name);
				ck_assert_msg(val != NULL, "expected a record in bin \"%s\"",
						name);
				_dbg_validate_bin_spec(bin_spec, val, true);
			}
		}
	}
	else {
		for (uint32_t i = 0; i < n_write_bins; i++) {
			uint32_t bin_idx = write_bins[i];
			// find the object spec this belongs to
			uint32_t obj_spec_idx = 0;
			uint32_t tot = 0;
			while (1) {
				uint32_t n_reps = obj_spec->bin_specs[obj_spec_idx].n_repeats;
				if (tot + n_reps > bin_idx) {
					break;
				}
				tot += n_reps;
				obj_spec_idx++;
			}
			obj_spec_bin_name(obj_spec, bin_idx, bin_name, name);

			as_val* val = (as_val*) as_record_get(rec, name);
			ck_assert_msg(val != NULL, "expected a record in bin "
					"\"%s\"", name);
			_dbg_validate_bin_spec(&obj_spec->bin_specs[obj_spec_idx], val, true);
		}
	}
}

bool
_dbg_validate_bin_spec(const struct bin_spec_s* bin_spec, const as_val* val, bool do_assert)
{
	if (_bin_spec_is_const(bin_spec)) {
		switch (_bin_spec_get_type(bin_spec)) {
			case BIN_SPEC_TYPE_BOOL: {
				as_boolean* b = as_boolean_fromval(val);
				do_ck_assert_msg(b != NULL, "Expected a boolean, got something else");
				do_ck_assert_uint_eq(as_boolean_get(b),
						as_boolean_get(&bin_spec->const_bool.val));
				break;
			}

			case BIN_SPEC_TYPE_INT: {
				as_integer* i = as_integer_fromval(val);
				do_ck_assert_msg(i != NULL, "Expected an integer, got something else");
				do_ck_assert_int_eq(as_integer_get(i),
						as_integer_get(&bin_spec->const_integer.val));
				break;
			}

			case BIN_SPEC_TYPE_STR: {
				as_string* s = as_string_fromval(val);
				do_ck_assert_msg(s != NULL, "Expected a string, got something else");
				do_ck_assert_str_eq(as_string_get(s),
						as_string_get(&bin_spec->const_string.val));
				break;
			}

			case BIN_SPEC_TYPE_BYTES:
				do_ck_assert_msg(0, "bytes may not be const");
				break;

			case BIN_SPEC_TYPE_DOUBLE: {
				as_double* d = as_double_fromval(val);
				do_ck_assert_msg(d != NULL, "Expected a double, got something else");
				do_ck_assert_float_eq(as_double_get(d),
						as_double_get(&bin_spec->const_double.val));
				break;
			}

			case BIN_SPEC_TYPE_LIST:
				return _dbg_as_val_cmp((const as_val*) &bin_spec->const_list.val,
						val, do_assert);

			case BIN_SPEC_TYPE_MAP:
				return _dbg_as_val_cmp((const as_val*) &bin_spec->const_map.val,
						val, do_assert);

			default:
				do_ck_assert_msg(0, "unknown bin_spec type (0x%x)", bin_spec->type);
				break;
		}
	}
	else {
		switch (_bin_spec_get_type(bin_spec)) {
			case BIN_SPEC_TYPE_BOOL: {
				as_boolean* b = as_boolean_fromval(val);
				return _dbg_validate_bool(b, do_assert);
			}

			case BIN_SPEC_TYPE_INT: {
				as_integer* i = as_integer_fromval(val);
				return _dbg_validate_int(bin_spec->integer.range, i, do_assert);
			}

			case BIN_SPEC_TYPE_STR: {
				as_string* s = as_string_fromval(val);
				return _dbg_validate_string(bin_spec->string.length, s, do_assert);
			}

			case BIN_SPEC_TYPE_BYTES:
				return _dbg_validate_bytes(bin_spec->string.length, as_bytes_fromval(val), do_assert);

			case BIN_SPEC_TYPE_DOUBLE: {
				as_double* d = as_double_fromval(val);
				return _dbg_validate_double(d, do_assert);
			}

			case BIN_SPEC_TYPE_LIST:
				return _dbg_validate_list(bin_spec, as_list_fromval((as_val*) val), do_assert);

			case BIN_SPEC_TYPE_MAP:
				return _dbg_validate_map(bin_spec, as_map_fromval(val), do_assert);

			case BIN_SPEC_TYPE_GEN:
				do_ck_assert_msg(synth_check_val(&bin_spec->gen, val),
						"generated value failed validation for @%s",
						synth_kind_name(bin_spec->gen.kind));
				break;

			default:
				do_ck_assert_msg(0, "unknown bin_spec type (0x%x)", bin_spec->type);
		}
	}
	return true;
}

#endif /* _TEST */


//==========================================================
// Local helpers.
//

LOCAL_HELPER void
_print_parse_error(const char* err_msg, const char* obj_spec_str,
		const char* err_loc)
{
	const char* last_newline;
	const char* next_newline;

	last_newline = memrchr(obj_spec_str, '\n',
			((uint64_t) err_loc) - ((uint64_t) obj_spec_str));
	next_newline = strchrnul(err_loc, '\n');

	if (last_newline == NULL) {
		last_newline = obj_spec_str - 1;
	}

	int32_t line_length = (int32_t)
		(((uint64_t) next_newline) - ((uint64_t) last_newline) - 1);
	int32_t err_offset = (int32_t)
		(((uint64_t) err_loc) - ((uint64_t) last_newline) - 1);

	fprintf(stderr,
			"Object Spec parse error: %s\n"
			"%*s\n"
			"%*s^\n",
			err_msg,
			line_length, last_newline + 1,
			err_offset, "");
}

/*
 * returns true if the const key in bin_spec has been repeated in this state
 * before
 */
LOCAL_HELPER bool
_consumer_state_map_repeat_const_key(struct consumer_state_s* state,
		const struct bin_spec_s* bin_spec)
{
	bool repeated = false;
	for (uint32_t i = 0; !repeated &&
			i < state->list_builder->size - 1; i++) {
		struct bin_spec_kv_pair_s* kv_pair = (struct bin_spec_kv_pair_s*)
			as_vector_get(state->list_builder, i);
		struct bin_spec_s* k = &kv_pair->key;
		if (k->type == bin_spec->type) {
			switch (k->type & BIN_SPEC_TYPE_MASK) {
				case BIN_SPEC_TYPE_BOOL:
					repeated = as_boolean_get(&k->const_bool.val) ==
						as_boolean_get(&bin_spec->const_bool.val);
					break;
				case BIN_SPEC_TYPE_INT:
					repeated = as_integer_get(&k->const_integer.val) ==
						as_integer_get(&bin_spec->const_integer.val);
					break;
				case BIN_SPEC_TYPE_STR:
					repeated = strcmp(as_string_get(&k->const_string.val),
							as_string_get(&bin_spec->const_string.val)) == 0;
					break;
				case BIN_SPEC_TYPE_DOUBLE:
					repeated = as_double_get(&k->const_double.val) ==
						as_double_get(&bin_spec->const_double.val);
					break;
			}
		}
	}
	return repeated;
}

/*
 * to be called when an error is encountered while parsing, and cleanup of the
 * consumer state managers and bin_specs is necessary
 */
LOCAL_HELPER void
_destroy_consumer_states(struct consumer_state_s* state)
{
	struct consumer_state_s* parent;
	as_vector* list_builder;

	while (state != NULL) {
		list_builder = state->list_builder;

		switch (state->type) {
			case CONSUMER_TYPE_LIST:
				// every element but the last is initialized, and the last as far
				// as n_last_init says
				for (uint32_t i = 0; i < list_builder->size; i++) {
					if (i + 1 < list_builder->size || state->n_last_init != 0) {
						bin_spec_free(
								(struct bin_spec_s*) as_vector_get(list_builder, i));
					}
				}
				as_vector_destroy(list_builder);
				break;
			case CONSUMER_TYPE_MAP:
				// every pair but the last is initialized, and the last as far as
				// n_last_init says: its key, then its value
				for (uint32_t i = 0; i < list_builder->size; i++) {
					struct bin_spec_kv_pair_s* kv_pair =
						(struct bin_spec_kv_pair_s*) as_vector_get(list_builder, i);
					uint8_t n_init = i + 1 < list_builder->size ?
						2 : state->n_last_init;

					if (n_init >= 1) {
						bin_spec_free(&kv_pair->key);
					}
					if (n_init == 2) {
						bin_spec_free(&kv_pair->val);
					}
				}
				as_vector_destroy(list_builder);
				break;
			default:
				__builtin_unreachable();
		}

		parent = state->parent;
		// since the root state is allocated on the stack, don't try freeing it
		if (parent != NULL) {
			cf_free(state);
		}
		state = parent;
	}
}

/*
 * to be called once the bin_spec being built in state's last element is
 * initialized, so that _destroy_consumer_states frees it: a list element, or
 * a map pair's key (at MAP_KEY) or value (at MAP_VAL)
 */
LOCAL_HELPER void
_last_initialized(struct consumer_state_s* state)
{
	if (state->type == CONSUMER_TYPE_LIST) {
		state->n_last_init = 1;
	}
	else {
		state->n_last_init = state->state == MAP_KEY ? 1 : 2;
	}
}


LOCAL_HELPER bool
_bin_spec_has_gen(const struct bin_spec_s* bin_spec)
{
	switch (bin_spec->type) {
		case BIN_SPEC_TYPE_GEN:
			return true;
		case BIN_SPEC_TYPE_LIST:
			for (uint32_t i = 0, cnt = 0; cnt < bin_spec->list.length; i++) {
				if (_bin_spec_has_gen(&bin_spec->list.list[i])) {
					return true;
				}
				cnt += bin_spec->list.list[i].n_repeats;
			}
			return false;
		case BIN_SPEC_TYPE_MAP:
			for (uint32_t i = 0; i < bin_spec->map.n_entries; i++) {
				if (_bin_spec_has_gen(&bin_spec->map.kv_pairs[i].key) ||
						_bin_spec_has_gen(&bin_spec->map.kv_pairs[i].val)) {
					return true;
				}
			}
			return false;
		default:
			return false;
	}
}

LOCAL_HELPER bool
_is_bin_name_start(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

LOCAL_HELPER bool
_is_bin_name_char(char c)
{
	return _is_bin_name_start(c) || (c >= '0' && c <= '9') || c == '-';
}

LOCAL_HELPER int
_parse_bin_types(as_vector* bin_specs, as_vector* bin_names, uint32_t* n_bins,
		const char* const obj_spec_str)
{
	struct consumer_state_s begin_state;
	struct consumer_state_s* state;
	struct bin_spec_s* bin_spec;
	const char* str;

	begin_state.delimiter = '\0';
	begin_state.type = CONSUMER_TYPE_LIST;
	// unused for a list, but read alongside type
	begin_state.state = 0;
	// never allow the top-level bin_spec to be reduced to a const_list
	begin_state.is_const = false;
	begin_state.bin_spec = NULL;
	begin_state.parent = NULL;
	begin_state.list_builder = bin_specs;
	begin_state.list_len = 0;
	begin_state.depth = 0;
	begin_state.n_last_init = 0;

	state = &begin_state;
	str = obj_spec_str;

	for(;;) {
		uint8_t delim;
		uint8_t type;
		uint8_t map_state;
		as_vector* list_builder;

		delim = state->delimiter;
		type = state->type;

		map_state = state->state;

		if (*str == delim) {
			// we are finished parsing this collection, commit results back to
			// the bin_spec object being built
			bin_spec = state->bin_spec;
			if (bin_spec != NULL) {
				switch (type) {
					case CONSUMER_TYPE_LIST:
						bin_spec->type = BIN_SPEC_TYPE_LIST;
						bin_spec->list.list =
							as_vector_to_array(state->list_builder,
									&bin_spec->list.length);
						// the length we'll be storing is the effective length,
						// so overwrite what was stored by as_vector_to_array
						bin_spec->list.length = state->list_len;
						as_vector_destroy(state->list_builder);

						if (state->is_const) {
							// turn this bin_spec into an as_arraylist
							as_arraylist* val = (as_arraylist*)
								as_list_fromval(bin_spec_random_val(bin_spec, NULL, 1.f));

							// val currently has pointers to val objects
							// embedded in bin_spec objects, so we need to go
							// through and make a heap copy of each of them
							for (uint32_t i = 0; i < val->size; i++) {
								as_val* old_val = as_arraylist_get(val, i);
								as_val* new_val = _as_val_copy(old_val);
								as_arraylist_set(val, i, new_val);
							}

							// free the old bin_spec that was there
							bin_spec_free(bin_spec);

							// and re-populate it with the const listt
							bin_spec->type = BIN_SPEC_TYPE_LIST | BIN_SPEC_TYPE_CONST;
							// and put the generated val in its place
							as_arraylist_init(&bin_spec->const_list.val,
									val->size, val->block_size);
							as_arraylist_concat(&bin_spec->const_list.val, val);
							as_arraylist_destroy(val);
						}
						break;
					case CONSUMER_TYPE_MAP:
						bin_spec->type = BIN_SPEC_TYPE_MAP;
						switch (map_state) {
							case MAP_KEY:
								if (state->list_builder->size == 0) {
									bin_spec->map.n_entries = 0;
									bin_spec->map.length = 0;
									bin_spec->map.kv_pairs = NULL;

									as_vector_destroy(state->list_builder);
									break;
								}
								else {
									_print_parse_error("Dangling ',' at end of map "
											"declaration",
											obj_spec_str, str);
									_destroy_consumer_states(state);
									return -1;
								}
							case MAP_VAL:
								_print_parse_error("Map value cannot be empty",
										obj_spec_str, str);
								_destroy_consumer_states(state);
								return -1;
							case MAP_DONE:
								bin_spec->map.kv_pairs =
									as_vector_to_array(state->list_builder,
											&bin_spec->map.n_entries);
								bin_spec->map.length = state->list_len;
								as_vector_destroy(state->list_builder);
								break;
							default:
								__builtin_unreachable();
						}

						if (state->is_const) {
							// turn this bin_spec into a hashmap
							as_orderedmap* val = (as_orderedmap*)
								as_map_fromval(bin_spec_random_val(bin_spec, NULL, 1.f));

							// make a shallow copy of all the key/value pairs in
							// val into map, since each key/value is embedded in
							// a bin_spec and will be freed when the bin_spec is
							as_orderedmap map;
							as_orderedmap_init(&map, val->capacity);
							as_orderedmap_foreach(val, _as_orderedmap_merge_cpy, &map);
							as_orderedmap_destroy(val);

							// free the old bin_spec that was there
							bin_spec_free(bin_spec);

							bin_spec->type = BIN_SPEC_TYPE_MAP | BIN_SPEC_TYPE_CONST;
							// and put the generated val in its place
							memcpy(&bin_spec->const_map.val, &map, sizeof(map));
						}
						break;
					default:
						// this is an impossible condition
						__builtin_unreachable();
				}
				str++;
			}
			struct consumer_state_s* new_state = state->parent;
			if (new_state != NULL) {
				// update the parent's const status with this bin_spec's
				new_state->is_const = state->is_const && new_state->is_const;
				// the collection now fills the parent's element
				_last_initialized(new_state);
				cf_free(state);

				delim = new_state->delimiter;
				type = new_state->type;
				map_state = new_state->state;
			}
			else {
				// this is the root-level list, so commit the effective length
				// to the n_bins variable passed by the caller
				*n_bins = state->list_len;
				break;
			}
			state = new_state;
		}
		else {

			// consume the next bin_type
			list_builder = state->list_builder;
			switch (type) {
				case CONSUMER_TYPE_LIST: {
					bin_spec = (struct bin_spec_s*) as_vector_reserve(list_builder);
					state->n_last_init = 0;
					break;
				}
				case CONSUMER_TYPE_MAP: {
					struct bin_spec_kv_pair_s* kv_pair;
					switch (map_state) {
						case MAP_KEY:
							// we are about to consume a new key, reserve a new
							// slot in the list
							kv_pair = (struct bin_spec_kv_pair_s*)
								as_vector_reserve(list_builder);
							state->n_last_init = 0;
							bin_spec = &kv_pair->key;
							break;
						case MAP_VAL:
							// we have already consumed the corresponding key,
							// so the val bin_spec has already been reserved
							kv_pair = (struct bin_spec_kv_pair_s*)
								as_vector_get(list_builder, list_builder->size - 1);
							bin_spec = &kv_pair->val;
							break;
						default:
							// not actually possible to reach this case, since
							// it's checked for in the previous iteration of the
							// loop
							__builtin_unreachable();
					}
					break;
				}
				default:
					// this is an impossible condition
					__builtin_unreachable();
			}

			const char* bin_name = NULL;
			size_t bin_name_len = 0;
			{
				const char* p = str;
				if (_is_bin_name_start(*p)) {
					p++;
					while (_is_bin_name_char(*p)) {
						p++;
					}
				}
				if (p != str && *p == '=') {
					if (state != &begin_state) {
						_print_parse_error("Bin names are only allowed on "
								"top-level bins", obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_name_len = (size_t) (p - str);
					if (bin_name_len >= sizeof(as_bin_name)) {
						char msg[128];
						snprintf(msg, sizeof(msg), "Bin name is longer than %zu "
								"characters", sizeof(as_bin_name) - 1);
						_print_parse_error(msg, obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					for (uint32_t i = 0; i < bin_names->size; i++) {
						const char* other = *(char**) as_vector_get(bin_names, i);
						if (other != NULL && strlen(other) == bin_name_len &&
								strncmp(other, str, bin_name_len) == 0) {
							_print_parse_error("Bin name is used more than once",
									obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}
					}
					bin_name = str;
					str = p + 1;
					if (*str == ' ') {
						str++;
					}
				}
				else if (*p == '=' && p == str) {
					_print_parse_error("Expected a bin name before '='",
							obj_spec_str, str);
					_destroy_consumer_states(state);
					return -1;
				}
			}
			if (state == &begin_state) {
				char* name_cpy = NULL;
				if (bin_name != NULL) {
					name_cpy = (char*) cf_malloc(bin_name_len + 1);
					memcpy(name_cpy, bin_name, bin_name_len);
					name_cpy[bin_name_len] = '\0';
				}
				as_vector_append(bin_names, &name_cpy);
			}

			// first, check to see if a multiplier has been applied to this
			// bin_type
			uint64_t mult;
			char* endptr;
			errno = 0;
			mult = strtoul(str, &endptr, 10);
			if (errno == 0 && *str >= '0' && *str <= '9') {
				// if a multiplier has been specified, expect a '*' next,
				// followed by the bin_spec
				if (*endptr == ' ') {
					endptr++;
				}

				// only parse this as a multiplier if there is a '*' following
				// it, otherwise treat it as a constant integer
				if (*endptr == '*') {
					if (type == CONSUMER_TYPE_MAP && map_state == MAP_VAL &&
							mult != 1) {
						_print_parse_error("Map value cannot have a multiplier",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}

					if (mult == 0) {
						_print_parse_error("Cannot have a multiplier of 0",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}

					if (((uint32_t) mult) != mult) {
						_print_parse_error("Multiplier exceeds maximum unsigned "
								"32-bit integer value",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}

					endptr++;
					if (*endptr == ' ') {
						endptr++;
					}
					str = endptr;
				}
				else {
					// no '*' found, treat this as a constant integer
					mult = 1;
				}
			}
			else {
				// no multiplier has been specified, default to 1
				mult = 1;
			}

			bin_spec->n_repeats = mult;
			if (bin_name != NULL && bin_name_too_large(bin_name_len, mult)) {
				_print_parse_error("Bin name plus its _N repeat suffix would be "
						"longer than 15 characters", obj_spec_str, bin_name);
				_destroy_consumer_states(state);
				return -1;
			}
			bool is_const = false;
			switch (*str) {
				case 'b':
					if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {
						_print_parse_error("Map key cannot be boolean",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_spec->type = BIN_SPEC_TYPE_BOOL;
					str++;
					break;
				case 'I': {
					uint8_t next_char = *(str + 1) - '1';
					if (next_char > BIN_SPEC_MAX_INT_RANGE) {
						// default range is 4
						next_char = BIN_SPEC_DEFAULT_INT_RANGE;
					}
					else {
						str++;
					}
					bin_spec->type = BIN_SPEC_TYPE_INT;
					bin_spec->integer.range = next_char;

					str++;
					break;
				}
				case 'S': {
					uint64_t str_len;
					char* endptr;
					str_len = strtoul(str + 1, &endptr, 10);
					if (endptr == str + 1) {
						_print_parse_error("Expect a number following an 'S' specifier",
								obj_spec_str, str + 1);
						_destroy_consumer_states(state);
						return -1;
					}
					if (str_len != (uint32_t) str_len) {
						_print_parse_error("Invalid string length",
								obj_spec_str, str + 1);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_spec->type = BIN_SPEC_TYPE_STR;
					bin_spec->string.length = (uint32_t) str_len;

					str = endptr;
					break;
				}
				case 'B': {
					uint64_t bytes_len;
					char* endptr;
					bytes_len = strtoul(str + 1, &endptr, 10);
					if (endptr == str + 1) {
						_print_parse_error("Expect a number following a 'B' specifier",
								obj_spec_str, str + 1);
						_destroy_consumer_states(state);
						return -1;
					}
					if (bytes_len != (uint32_t) bytes_len) {
						_print_parse_error("Invalid bytes length",
								obj_spec_str, str + 1);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_spec->type = BIN_SPEC_TYPE_BYTES;
					bin_spec->bytes.length = (uint32_t) bytes_len;

					str = endptr;
					break;
				}
				case 'D':
					if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {
						_print_parse_error("Map key cannot be double",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_spec->type = BIN_SPEC_TYPE_DOUBLE;
					str++;
					break;
				case '[': {
					if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {
						_print_parse_error("Map key must be scalar type, "
								"cannot be list",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					if (state->depth == OBJ_SPEC_MAX_DEPTH) {
						_print_parse_error("Lists and maps nest more than "
								STR(OBJ_SPEC_MAX_DEPTH) " levels deep",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					// begin list parse
					as_vector* list_builder = as_vector_create(sizeof(struct bin_spec_s),
							DEFAULT_LIST_BUILDER_CAPACITY);
					struct consumer_state_s* list_state =
						(struct consumer_state_s*) cf_malloc(sizeof(struct consumer_state_s));
					list_state->delimiter = ']';
					list_state->type = CONSUMER_TYPE_LIST;
					// unused for a list, but read alongside type
					list_state->state = 0;
					list_state->is_const = true;
					list_state->bin_spec = bin_spec;
					list_state->parent = state;
					list_state->list_builder = list_builder;
					list_state->list_len = 0;
					list_state->depth = state->depth + 1;
					list_state->n_last_init = 0;

					str++;
					state = list_state;

					// allow a space after the '['
					if (*str == ' ') {
						str++;
					}
					continue;
				}
				case '@': {
					const char* err_msg;
					const char* err_loc;
					const char* gen_end;
					if (synth_parse(str, &gen_end, &bin_spec->gen, &err_msg,
								&err_loc) != 0) {
						_print_parse_error(err_msg, obj_spec_str, err_loc);
						_destroy_consumer_states(state);
						return -1;
					}
					bin_spec->type = BIN_SPEC_TYPE_GEN;
					_last_initialized(state);

					if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {
						uint8_t out_type = synth_spec_out_type(&bin_spec->gen);
						uint64_t card = synth_spec_cardinality(&bin_spec->gen);
						if (out_type != SYNTH_OUT_STR && out_type != SYNTH_OUT_INT) {
							_print_parse_error("Map key generator must produce a "
									"string or an integer", obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}
						if (mult > card) {
							char msg[160];
							snprintf(msg, sizeof(msg), "@%s has only %" PRIu64
									" distinct values, cannot fill %" PRIu64
									" unique map keys",
									synth_kind_name(bin_spec->gen.kind), card, mult);
							_print_parse_error(msg, obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}
					}
					str = gen_end;
					break;
				}
				case '{': {
					if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {
						_print_parse_error("Map key must be scalar type, "
								"cannot be map",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					if (state->depth == OBJ_SPEC_MAX_DEPTH) {
						_print_parse_error("Lists and maps nest more than "
								STR(OBJ_SPEC_MAX_DEPTH) " levels deep",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
					// begin map parse
					as_vector* list_builder =
						as_vector_create(sizeof(struct bin_spec_kv_pair_s),
								DEFAULT_LIST_BUILDER_CAPACITY);
					struct consumer_state_s* map_state =
						(struct consumer_state_s*) cf_malloc(sizeof(struct consumer_state_s));
					map_state->delimiter = '}';
					map_state->type = CONSUMER_TYPE_MAP;
					map_state->state = MAP_KEY;
					map_state->is_const = true;
					map_state->bin_spec = bin_spec;
					map_state->parent = state;
					map_state->list_builder = list_builder;
					map_state->list_len = 0;
					map_state->depth = state->depth + 1;
					map_state->n_last_init = 0;

					str++;
					state = map_state;

					// allow a space after the '{'
					if (*str == ' ') {
						str++;
					}
					continue;
				}
				default: {
					const char* prev_str = str;
					// try parsing as a constant value
					if (_parse_const_val(obj_spec_str, &str, bin_spec, state->delimiter, state->type, state->state) != 0) {
						_destroy_consumer_states(state);
						return -1;
					}
					_last_initialized(state);
					if (type == CONSUMER_TYPE_MAP &&
							map_state == MAP_KEY) {
						if (mult != 1) {
							_print_parse_error("Map key cannot be a constant value "
									"if it has a multiplier > 1",
									obj_spec_str, prev_str);
							_destroy_consumer_states(state);
							return -1;
						}

						// as_boolean, as_integer, as_double, and as_string are
						// all valid map keys, so no need to verify that here

						if (_consumer_state_map_repeat_const_key(state, bin_spec)) {
							_print_parse_error("Key value is used more than once\n",
									obj_spec_str, prev_str);
							_destroy_consumer_states(state);
							return -1;
						}
					}

					// mark is_const so it isn't unset in the state
					is_const = true;
					break;
				}
			}

			// update is_const to false if we came across a variable bin,
			// otherwise leave it unchanged
			state->is_const = is_const && state->is_const;
			_last_initialized(state);
		}

		switch (type) {
			case CONSUMER_TYPE_LIST:
				state->list_len += bin_spec->n_repeats;
				// check for overflow
				if (state->list_len < bin_spec->n_repeats) {
					_print_parse_error("Too many elements in a list (> 2**32)",
							obj_spec_str, str);
					_destroy_consumer_states(state);
					return -1;
				}

				if (*str == ',') {
					str++;

					// allow a space after a comma
					if (*str == ' ') {
						str++;
					}

					// another element must follow the ','; otherwise the loop
					// head would see the delimiter and close the list,
					// dropping the dangling comma without a word
					if (*str == delim) {
						_print_parse_error(delim == '\0' ?
								"Dangling ',' after the last bin specifier" :
								"Dangling ',' at end of list declaration",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
				}
				else {
					// allow a space before the ']'
					if (*str == ' ') {
						str++;
					}

					if (*str != delim) {
						_print_parse_error("Expect ',' separating bin specifiers in a list",
								obj_spec_str, str);
						_destroy_consumer_states(state);
						return -1;
					}
				}
				break;
			case CONSUMER_TYPE_MAP:
				// advance map to the next state since the key/value for this
				// state has now been fully initialized

				switch (map_state) {
					case MAP_KEY:
						state->state = MAP_VAL;
						state->list_len += bin_spec->n_repeats;

						// check for overflow
						if (state->list_len < bin_spec->n_repeats) {
							_print_parse_error("Too many elements in a map (> 2**32)",
									obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}

						// allow a space before the ':'
						if (*str == ' ') {
							str++;
						}
						if (*str != ':') {
							_print_parse_error("Expect ':' separating key and "
									"value pair in a map",
									obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}
						str++;
						// allow a space after the ':'
						if (*str == ' ') {
							str++;
						}
						break;
					case MAP_VAL:
						state->state = MAP_DONE;
						// allow a space before the '}' or ','
						if (*str == ' ') {
							str++;
						}

						if (*str == ',') {
							// this means there are more key-value pairs in this
							// map to be parsed
							state->state = MAP_KEY;
							str++;

							// allow a space after a comma
							if (*str == ' ') {
								str++;
							}
						}
						else if (*str != delim) {
							_print_parse_error("Expect '}' after key/value "
									"pair specifier in a map",
									obj_spec_str, str);
							_destroy_consumer_states(state);
							return -1;
						}
						break;
				}
				break;
			default:
				// this is an impossible condition
				__builtin_unreachable();
		}

	}

	return 0;
}

LOCAL_HELPER int
_parse_const_val(const char* const obj_spec_str,
		const char** str_ptr, struct bin_spec_s* bin_spec, char delim, uint8_t type, uint8_t map_state)
{
	const char* str = *str_ptr;
	switch (*str) {
		case 'T':
			if (!isalpha(str[1])) {
				if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {  // Reject bool as map key
					_print_parse_error("Map key cannot be boolean", obj_spec_str, str);
					return -1;
				}
				bin_spec->type = BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST;
				bin_spec->const_bool.val = as_true;
				*str_ptr = str + 1;
				return 0;
			}
		case 't':
			if (strncasecmp(str, "true", 4) == 0 && !isalpha(str[4])) {
				if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {  // Reject bool as map key
					_print_parse_error("Map key cannot be boolean", obj_spec_str, str);
					return -1;
				}
				bin_spec->type = BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST;
				bin_spec->const_bool.val = as_true;
				*str_ptr = str + 4;
				return 0;
			}
			break;

		case 'F':
			if (!isalpha(str[1])) {
				if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {  // Reject bool as map key
					_print_parse_error("Map key cannot be boolean", obj_spec_str, str);
					return -1;
				}
				bin_spec->type = BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST;
				bin_spec->const_bool.val = as_false;
				*str_ptr = str + 1;
				return 0;
			}
		case 'f':
			if (strncasecmp(str, "false", 5) == 0 && !isalpha(str[5])) {
				if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {  // Reject bool as map key
					_print_parse_error("Map key cannot be boolean", obj_spec_str, str);
					return -1;
				}
				bin_spec->type = BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST;
				bin_spec->const_bool.val = as_false;
				*str_ptr = str + 5;
				return 0;
			}
			break;

		case '"': {
			// try parsing as a string
			const char* endptr;
			char* str_literal = parse_string_literal(str, &endptr);
			if (str_literal == NULL) {
				break;
			}

			bin_spec->type = BIN_SPEC_TYPE_STR | BIN_SPEC_TYPE_CONST;
			as_string_init(&bin_spec->const_string.val, str_literal, true);
			*str_ptr = endptr;
			return 0;
		}

		default: {
			// try parsing as an int/float
			const char* next_comma = strchrnul(str, ',');
			const char* next_delim = strchrnul(str, delim);
			const char* end = (const char*) MIN((uint64_t) next_comma, (uint64_t) next_delim);

			// the number is floating point iff it contains a '.'
			if (memchr(str, '.', end - str) != NULL) {
				char* endptr;
				errno = 0;

				double val = strtod(str, &endptr);
				if (errno != 0 || endptr == str) {
					_print_parse_error("Invalid floating point value",
							obj_spec_str, str);
					return -1;
				}

				if (type == CONSUMER_TYPE_MAP && map_state == MAP_KEY) {  // Reject double as map key
					_print_parse_error("Map key cannot be double", obj_spec_str, str);
					return -1;
				}

				bin_spec->type = BIN_SPEC_TYPE_DOUBLE | BIN_SPEC_TYPE_CONST;
				as_double_init(&bin_spec->const_double.val, val);

				if (*endptr == 'f') {
					endptr++;
				}
				*str_ptr = endptr;
			}
			else {
				char* endptr;
				int64_t val;
				errno = 0;

				if (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
					val = (int64_t) strtoul(str, &endptr, 16);
				}
				else {
					val = strtol(str, &endptr, 10);
				}
				if (errno == ERANGE || endptr == str) {
					_print_parse_error("Invalid integer value",
							obj_spec_str, str);
					return -1;
				}

				bin_spec->type = BIN_SPEC_TYPE_INT | BIN_SPEC_TYPE_CONST;
				as_integer_init(&bin_spec->const_integer.val, val);
				*str_ptr = endptr;
			}
			return 0;
		}
	}
	_print_parse_error("Expect 'b', 'I', 'S', 'B', or 'D' specifier, "
			"an @generator, a const value, or a list/map",
			obj_spec_str, str);
	return -1;
}

LOCAL_HELPER void
bin_spec_free(struct bin_spec_s* bin_spec)
{
	switch (bin_spec->type) {
		case BIN_SPEC_TYPE_BOOL:
		case BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST:
		case BIN_SPEC_TYPE_INT:
		case BIN_SPEC_TYPE_INT | BIN_SPEC_TYPE_CONST:
		case BIN_SPEC_TYPE_BYTES:
		case BIN_SPEC_TYPE_DOUBLE:
		case BIN_SPEC_TYPE_DOUBLE | BIN_SPEC_TYPE_CONST:
		case BIN_SPEC_TYPE_STR:
			// no-op, scalar types use no disjointed memory
			break;

		case BIN_SPEC_TYPE_STR | BIN_SPEC_TYPE_CONST:
			as_string_destroy(&bin_spec->const_string.val);
			break;

		case BIN_SPEC_TYPE_LIST:
			for (uint32_t i = 0, cnt = 0; cnt < bin_spec->list.length; i++) {
				cnt += bin_spec->list.list[i].n_repeats;
				bin_spec_free(&bin_spec->list.list[i]);
			}
			cf_free(bin_spec->list.list);
			break;

		case BIN_SPEC_TYPE_LIST | BIN_SPEC_TYPE_CONST:
			as_arraylist_destroy(&bin_spec->const_list.val);
			break;

		case BIN_SPEC_TYPE_MAP:
			for (uint32_t i = 0, cnt = 0; cnt < bin_spec->list.length; i++) {
				cnt += bin_spec->map.kv_pairs[i].key.n_repeats;
				bin_spec_free(&bin_spec->map.kv_pairs[i].key);
				bin_spec_free(&bin_spec->map.kv_pairs[i].val);
			}
			cf_free(bin_spec->map.kv_pairs);
			break;

		case BIN_SPEC_TYPE_MAP | BIN_SPEC_TYPE_CONST:
			as_orderedmap_destroy(&bin_spec->const_map.val);
			break;

		case BIN_SPEC_TYPE_GEN:
			synth_spec_free(&bin_spec->gen);
			break;
	}
}

LOCAL_HELPER as_val*
_gen_random_bool(as_random* random)
{
	uint32_t r = as_random_next_uint32(random);
	return (as_val*) (((bool) (r & 1)) ? &as_true : &as_false);
}

LOCAL_HELPER as_val*
_gen_random_int(uint8_t range, as_random* random)
{
	as_integer* val;
	uint64_t r;
	uint64_t min;
	uint64_t range_size;
	if (range > 7) {
		fprintf(stderr, "bin_spec integer range must be between 0-7, got %u\n",
				range);
		return NULL;
	}

	/*
	 * min values for ranges are:
	 * 	0: 0
	 * 	1: 256
	 * 	2: 2^16
	 * 	3: 2^24
	 * 	...
	 * 	so they are just 2^(8*range), with the exception of 0
	 *
	 * 	and the sizes of each range is just 2^(8*range + 8) - 2^(8*range) =
	 * 	    0xff << (8*range), with the exception of range 0, which has one
	 * 	    extra possible value (0)
	 */
	min = (0x1LU << (range * 8)) & ~0x1LU;
	range_size = (0xffLU << (range * 8)) + !range;

	r = gen_rand_range_64(random, range_size) + min;

	val = as_integer_new(r);
	return (as_val*) val;
}

/*
 * the number of random alphanumeric digits we can pull from 64 bits of random
 * data
 */
#define ALPHANUM_PER_64_BITS 12LU
/*
 * the number of possible alphanumeric characters [a-z1-9]
 */
#define N_ALPHANUM 36LU

/*
 * the maximum allowable seed (to prevent modulo bias)
 * i.e. 36**12
 */
#define MAX_SEED 4738381338321616896LU

LOCAL_HELPER as_val*
_gen_random_str(uint32_t length, as_random* random)
{
	as_string* val;
	char* buf;
	uint32_t i = 0, j;

	buf = (char*) cf_malloc(length + 1);

	// take groups of 24 characters and batch-generate all random alphanumeric
	// values with just 2 random 64-bit values
	while (i + (2 * ALPHANUM_PER_64_BITS) <= length) {
		uint64_t s1 = gen_rand_range_64(random, MAX_SEED);
		uint64_t s2 = gen_rand_range_64(random, MAX_SEED);

		// c1-c3 will be 3 vectors of 8 byte-values, which range from 0-35
		uint64_t c1 = (s1 % N_ALPHANUM);
		for (uint32_t k = 1; k < 8; k++) {
			s1 /= N_ALPHANUM;
			c1 |= (s1 % N_ALPHANUM) << (k * 8);
		}

		s1 /= N_ALPHANUM;
		uint64_t c2 = (s1 % N_ALPHANUM);
		for (uint32_t k = 1; k < 4; k++) {
			s1 /= N_ALPHANUM;
			c2 |= (s1 % N_ALPHANUM) << (k * 8);
		}
		for (uint32_t k = 4; k < 8; k++) {
			c2 |= (s2 % N_ALPHANUM) << (k * 8);
			s2 /= N_ALPHANUM;
		}

		uint64_t c3 = (s2 % N_ALPHANUM);
		for (uint32_t k = 1; k < 8; k++) {
			s2 /= N_ALPHANUM;
			c3 |= (s2 % N_ALPHANUM) << (k * 8);
		}

		// turn each of these byte-vectors with values 0-35 into byte-vectors
		// of alphanumeric characters
		c1 = raw_to_alphanum(c1);
		c2 = raw_to_alphanum(c2);
		c3 = raw_to_alphanum(c3);

		// write them to memory
		*((uint64_t*) &buf[i + 0])  = c1;
		*((uint64_t*) &buf[i + 8])  = c2;
		*((uint64_t*) &buf[i + 16]) = c3;

		i += 2 * ALPHANUM_PER_64_BITS;
	}
	// for the remaining characters, use a single randomly generated value to
	// make sets of 12 characters
	while (i < length) {
		uint64_t r;
		uint32_t sz = MIN(length - i, ALPHANUM_PER_64_BITS);
		uint64_t s = gen_rand_range_64(random, MAX_SEED);

		r = s % N_ALPHANUM;
		buf[i] = r < 10 ? r + '0' : r + 'a' - 10;
		for (j = 1; j < sz; j++) {
			s /= N_ALPHANUM;
			r = s % N_ALPHANUM;
			buf[i + j] = r < 10 ? r + '0' : r + 'a' - 10;
		}
		i += sz;
	}

	// null-terminate the string
	buf[length] = '\0';

	val = as_string_new_wlen(buf, length, 1);
	return (as_val*) val;
}

LOCAL_HELPER as_val*
_gen_random_bytes(uint32_t length, as_random* random, float compression_ratio)
{
	as_bytes* val;
	uint8_t* buf;

	buf = (uint8_t*) cf_calloc(1, length);
	uint32_t c_len = (uint32_t) (compression_ratio * length);
	as_random_next_bytes(random, buf, c_len);

	val = as_bytes_new_wrap(buf, length, 1);
	return (as_val*) val;
}

LOCAL_HELPER as_val*
_gen_random_double(as_random* random)
{
	as_double* val;
	// for now, just generate random uint64 and reinterpret as double
	uint64_t bytes = as_random_next_uint64(random);
	val = as_double_new(*(double*) &bytes);
	return (as_val*) val;
}

LOCAL_HELPER as_val*
_gen_random_list(const struct bin_spec_s* bin_spec, as_random* random,
		float compression_ratio)
{
	as_arraylist* list;

	/*
	 * we'll build the list as an arraylist, which we can't do directly in the
	 * bin, since the bin is only large enough to hold as_list fields
	 */
	list = as_arraylist_new(bin_spec->list.length, 0);

	// iterate over the list elements and recursively generate their
	// values
	for (uint32_t i = 0, cnt = 0; cnt < bin_spec->list.length; i++) {
		const struct bin_spec_s* ele_bin = &bin_spec->list.list[i];

		for (uint32_t j = 0; j < ele_bin->n_repeats; j++, cnt++) {
			as_val* val = bin_spec_random_val(ele_bin, random,
					compression_ratio);

			if (val) {
				as_list_append((as_list*) list, val);
			}
			else {
				as_list_destroy((as_list*) list);
				return NULL;
			}
		}
	}

	return (as_val*) list;
}

LOCAL_HELPER as_val*
_gen_random_map(const struct bin_spec_s* bin_spec, as_random* random,
		float compression_ratio)
{
	as_orderedmap* map;
	uint32_t n_entries = bin_spec->map.n_entries;
	uint32_t map_len = bin_spec->map.length;
	const struct bin_spec_kv_pair_s* kv_pairs;

	kv_pairs = bin_spec->map.kv_pairs;

	map = as_orderedmap_new(2 * map_len);

	for (uint32_t entry_idx = 0; entry_idx < n_entries; entry_idx++) {
		const struct bin_spec_kv_pair_s* kv_pair = &kv_pairs[entry_idx];
		uint64_t retry_count = 0;
		uint32_t n_repeats = kv_pair->key.n_repeats;

		for (uint32_t i = 0; i < n_repeats; i++) {
			as_val* key;
			while (retry_count < MAX_KEY_ENTRY_RETRIES) {
				key = bin_spec_random_val(&kv_pair->key, random,
						compression_ratio);

				if (as_orderedmap_get(map, key) == NULL) {
					break;
				}
				as_val_destroy(key);
				retry_count++;
			}
			if (retry_count >= MAX_KEY_ENTRY_RETRIES) {
				as_val_destroy(key);
				break;
			}

			as_val* val = bin_spec_random_val(&kv_pair->val, random,
					compression_ratio);

			as_orderedmap_set(map, key, val);
		}
	}

	// A map that was set out of order keeps some entries in a hold table
	// (with more than 1000 entries), which its first iteration merges into
	// its main table, freeing the old one. Serializing the map iterates it, so
	// a stage's fixed records, which the event loops of an async stage share,
	// would be merged by whichever threads serialize them first, and two at
	// once would free the same table. Merge it here, on the thread that built
	// it, so that serializing it only reads it.
	as_orderedmap_foreach(map, _keep_iterating, NULL);

	return (as_val*) map;
}


LOCAL_HELPER as_val*
bin_spec_random_val(const struct bin_spec_s* bin_spec, as_random* random,
		float compression_ratio)
{
	as_val* val;
	switch (bin_spec->type) {
		case BIN_SPEC_TYPE_BOOL:
			val = _gen_random_bool(random);
			break;

		case BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_bool.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_INT:
			val = _gen_random_int(bin_spec->integer.range, random);
			break;

		case BIN_SPEC_TYPE_INT | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_integer.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_STR:
			val = _gen_random_str(bin_spec->string.length, random);
			break;

		case BIN_SPEC_TYPE_STR | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_string.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_BYTES:
			val = _gen_random_bytes(bin_spec->bytes.length, random,
					compression_ratio);
			break;

		case BIN_SPEC_TYPE_DOUBLE:
			val = _gen_random_double(random);
			break;

		case BIN_SPEC_TYPE_DOUBLE | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_double.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_LIST:
			val = _gen_random_list(bin_spec, random, compression_ratio);
			break;

		case BIN_SPEC_TYPE_LIST | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_list.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_MAP:
			val = _gen_random_map(bin_spec, random, compression_ratio);
			break;

		case BIN_SPEC_TYPE_MAP | BIN_SPEC_TYPE_CONST:
			val = (as_val*) &bin_spec->const_map.val;
			as_val_reserve(val);
			break;

		case BIN_SPEC_TYPE_GEN:
			val = synth_gen_val(&bin_spec->gen, random);
			break;

		default:
			fprintf(stderr, "Unknown bin_spec type (0x%x)\n", bin_spec->type);
			val = NULL;
			break;
	}

	return val;
}

LOCAL_HELPER size_t
_sprint_bin(const struct bin_spec_s* bin, char** out_str, size_t str_size)
{
	if (bin->n_repeats != 1) {
		sprint(out_str, str_size, "%d*", bin->n_repeats);
	}
	switch (bin->type) {
		case BIN_SPEC_TYPE_BOOL:
			sprint(out_str, str_size, "b");
			break;

		case BIN_SPEC_TYPE_BOOL | BIN_SPEC_TYPE_CONST:
			sprint(out_str, str_size, "%s", boolstring(as_boolean_get(&bin->const_bool.val)));
			break;

		case BIN_SPEC_TYPE_INT:
			sprint(out_str, str_size, "I%d", bin->integer.range + 1);
			break;

		case BIN_SPEC_TYPE_INT | BIN_SPEC_TYPE_CONST:
			sprint(out_str, str_size, "%" PRId64, as_integer_get(&bin->const_integer.val));
			break;

		case BIN_SPEC_TYPE_STR:
			sprint(out_str, str_size, "S%u", bin->string.length);
			break;

		case BIN_SPEC_TYPE_STR | BIN_SPEC_TYPE_CONST: {
			int32_t len = (int32_t)
				as_string_len((as_string*) &bin->const_string.val);
			sprint(out_str, str_size, "\"%*.*s\"", len, len,
					as_string_get(&bin->const_string.val));
			break;
		}

		case BIN_SPEC_TYPE_BYTES:
			sprint(out_str, str_size, "B%u", bin->bytes.length);
			break;

		case BIN_SPEC_TYPE_DOUBLE:
			sprint(out_str, str_size, "D");
			break;

		case BIN_SPEC_TYPE_DOUBLE | BIN_SPEC_TYPE_CONST:
			sprint(out_str, str_size, "%.10lgf", as_double_get(&bin->const_double.val));
			break;

		case BIN_SPEC_TYPE_LIST:
			sprint(out_str, str_size, "[");
			for (uint32_t i = 0, cnt = 0; cnt < bin->list.length; i++) {
				str_size = _sprint_bin(&bin->list.list[i], out_str, str_size);
				cnt += bin->list.list[i].n_repeats;
				if (cnt != bin->list.length) {
					sprint(out_str, str_size, ",");
				}
			}
			sprint(out_str, str_size, "]");
			break;

		case BIN_SPEC_TYPE_LIST | BIN_SPEC_TYPE_CONST: {
			char* list_obj_str = as_val_tostring((as_val*) &bin->const_list.val);
			sprint(out_str, str_size, "%s", list_obj_str);
			cf_free(list_obj_str);
			break;
		}

		case BIN_SPEC_TYPE_MAP: {
			sprint(out_str, str_size, "{");
			uint32_t n_entries = bin->map.n_entries;
			const struct bin_spec_kv_pair_s* kv_pairs = bin->map.kv_pairs;

			for (uint32_t entry_idx = 0; entry_idx < n_entries; entry_idx++) {
				const struct bin_spec_kv_pair_s* kv_pair = &kv_pairs[entry_idx];

				str_size = _sprint_bin(&kv_pair->key, out_str, str_size);
				sprint(out_str, str_size, ":");
				str_size = _sprint_bin(&kv_pair->val, out_str, str_size);
				if (entry_idx < n_entries - 1) {
					sprint(out_str, str_size, ",");
				}
			}
			sprint(out_str, str_size, "}");
			break;
		}

		case BIN_SPEC_TYPE_MAP | BIN_SPEC_TYPE_CONST: {
			char* map_obj_str = as_val_tostring((as_val*) &bin->const_map.val);
			sprint(out_str, str_size, "%s", map_obj_str);
			cf_free(map_obj_str);
			break;
		}

		case BIN_SPEC_TYPE_GEN:
			str_size = synth_spec_sprint(&bin->gen, out_str, str_size);
			break;
	}
	return str_size;
}

#ifdef _TEST

// this should mirror the behavior of as_val_cmp from aeropsike common
LOCAL_HELPER bool
_dbg_as_val_cmp(const as_val* v1, const as_val* v2, bool do_assert)
{
	do_ck_assert_msg(v1->type == v2->type, "Const values do not have the same type");
	switch (v1->type) {
		case AS_BOOLEAN:
			return _dbg_as_bool_cmp(as_boolean_fromval(v1), as_boolean_fromval(v2), do_assert);
		case AS_INTEGER:
			return _dbg_as_int_cmp(as_integer_fromval(v1), as_integer_fromval(v2), do_assert);
		case AS_STRING:
			return _dbg_as_string_cmp(as_string_fromval(v1), as_string_fromval(v2), do_assert);
		case AS_DOUBLE:
			return _dbg_as_double_cmp(as_double_fromval(v1), as_double_fromval(v2), do_assert);
		case AS_LIST:
			return _dbg_as_list_cmp(as_list_fromval((as_val*) v1),
					as_list_fromval((as_val*) v2), do_assert);
		case AS_MAP:
			return _dbg_as_map_cmp(as_map_fromval(v1), as_map_fromval(v2), do_assert);
		default:
			do_ck_assert_msg(false, "Illegal const as_val type %d", v1->type);
	}
	return true;
}

LOCAL_HELPER bool
_dbg_as_bool_cmp(const as_boolean* b1, const as_boolean* b2, bool do_assert)
{
	do_ck_assert_msg(b1 != NULL, "Expected a boolean, got something else");
	do_ck_assert_msg(b2 != NULL, "Expected a boolean, got something else");
	do_ck_assert_msg(as_boolean_get(b1) == as_boolean_get(b2),
			"Const boolean values did not match (%s vs %s)",
			boolstring(as_boolean_get(b1)), boolstring(as_boolean_get(b2)));
	return true;
}

LOCAL_HELPER bool
_dbg_as_int_cmp(const as_integer* i1, const as_integer* i2, bool do_assert)
{
	do_ck_assert_msg(i1 != NULL, "Expected an integer, got something else");
	do_ck_assert_msg(i2 != NULL, "Expected an integer, got something else");
	do_ck_assert_msg(as_integer_get(i1) == as_integer_get(i2),
			"Const integer values did not match (%" PRId64 " vs %" PRId64 ")",
			as_integer_get(i1), as_integer_get(i2));
	return true;
}

LOCAL_HELPER bool
_dbg_as_string_cmp(const as_string* s1, const as_string* s2, bool do_assert)
{
	do_ck_assert_msg(s1 != NULL, "Expected a string, got something else");
	do_ck_assert_msg(s2 != NULL, "Expected a string, got something else");
	do_ck_assert_msg(strcmp(as_string_get(s1), as_string_get(s2)) == 0,
			"Const string values did not match (\"%s\" vs \"%s\")",
			as_string_get(s1), as_string_get(s2));
	return true;
}

LOCAL_HELPER bool
_dbg_as_double_cmp(const as_double* d1, const as_double* d2, bool do_assert)
{
	do_ck_assert_msg(d1 != NULL, "Expected a double, got something else");
	do_ck_assert_msg(d2 != NULL, "Expected a double, got something else");
	do_ck_assert_msg(as_double_get(d1) == as_double_get(d2),
			"Const double values did not match (%lf vs %lf)",
			as_double_get(d1), as_double_get(d2));
	return true;
}

LOCAL_HELPER bool
_dbg_as_list_cmp(const as_list* l1, const as_list* l2, bool do_assert)
{
	do_ck_assert_msg(l1 != NULL, "Expected a list, got something else");
	do_ck_assert_msg(l2 != NULL, "Expected a list, got something else");
	do_ck_assert_int_eq(as_list_size(l1), as_list_size(l2));

	uint32_t size = as_list_size(l1);
	for (uint32_t i = 0; i < size; i++) {
		do_ck_assert(_dbg_as_val_cmp(as_list_get(l1, i), as_list_get(l2, i), do_assert));
	}
	return true;
}

LOCAL_HELPER bool
_dbg_as_map_cmp(const as_map* m1, const as_map* m2, bool do_assert)
{
	do_ck_assert_msg(m1 != NULL, "Expected a map, got something else");
	do_ck_assert_msg(m2 != NULL, "Expected a map, got something else");
	do_ck_assert_int_eq(as_map_size(m1), as_map_size(m2));

	struct as_orderedmap_cmp_state cmp_state = {
		.other = m2,
		.same = true,
		.do_assert = do_assert
	};
	as_map_foreach(m1, _dbg_as_map_cmp_fn, &cmp_state);
	do_ck_assert(cmp_state.same);

	return true;
}

LOCAL_HELPER bool
_dbg_validate_bool(as_boolean* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected a boolean, got something else");
	return true;
}

LOCAL_HELPER bool
_dbg_validate_int(uint8_t range, as_integer* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected an integer, got something else");
	do_ck_assert_msg(range <= 7, "invalid bin_spec integer range (%u)\n", range);

	uint64_t val = (uint64_t) as_integer_get(as_val);
	switch (range) {
		case 0:
			do_ck_assert_msg(0 <= val && val < 256, "Integer value (%" PRIu64 ") is out "
					"of range", val);
			break;
		case 1:
			do_ck_assert_msg(256 <= val && val < 65536, "Integer value (%" PRIu64 ") is "
					"out of range", val);
			break;
		case 2:
			do_ck_assert_msg(65536 <= val && val < 0x1000000, "Integer value "
					"(%" PRIu64 ") is out of range", val);
			break;
		case 3:
			do_ck_assert_msg(0x1000000 <= val && val < 0x100000000, "Integer "
					"value (%" PRIu64 ") is out of range", val);
			break;
		case 4:
			do_ck_assert_msg(0x100000000 <= val && val < 0x10000000000, "Integer "
					"value (%" PRIu64 ") is out of range", val);
			break;
		case 5:
			do_ck_assert_msg(0x10000000000 <= val && val < 0x1000000000000,
					"Integer value (%" PRIu64 ") is out of range", val);
			break;
		case 6:
			do_ck_assert_msg(0x1000000000000 <= val && val < 0x100000000000000,
					"Integer value (%" PRIu64 ") is out of range", val);
			break;
		case 7:
			do_ck_assert_msg(0x100000000000000 <= val,
					"Integer value (%" PRIu64 ") is out of range", val);
			break;
	}
	return true;
}

LOCAL_HELPER bool
_dbg_validate_string(uint32_t length, as_string* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected a string, got something else");

	size_t str_len = as_string_len(as_val);
	do_ck_assert_int_eq(length, str_len);

	for (uint32_t i = 0; i < str_len; i++) {
		char c = as_string_get(as_val)[i];
		do_ck_assert(('a' <= c && c <= 'z') || ('0' <= c && c <= '9'));
	}
	return true;
}

LOCAL_HELPER bool
_dbg_validate_bytes(uint32_t length, as_bytes* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected a bytes array, got something else");

	do_ck_assert_int_eq(length, as_bytes_size(as_val));
	return true;
}

LOCAL_HELPER bool
_dbg_validate_double(as_double* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected a double, got something else");
	return true;
}

LOCAL_HELPER bool
_dbg_validate_list(const struct bin_spec_s* bin_spec, const as_list* as_val, bool do_assert)
{
	do_ck_assert_msg(as_val != NULL, "Expected a list, got something else");
	size_t list_len = as_list_size(as_val);
	do_ck_assert_int_eq(list_len, bin_spec->list.length);

	for (uint32_t i = 0, cnt = 0; cnt < list_len; i++) {
		const struct bin_spec_s* ele_bin = &bin_spec->list.list[i];

		for (uint32_t j = 0; j < ele_bin->n_repeats; j++, cnt++) {
			_dbg_validate_bin_spec(ele_bin, as_list_get(as_val, cnt), do_assert);
		}
	}
	return true;
}

LOCAL_HELPER bool
_dbg_validate_map(const struct bin_spec_s* bin_spec, const as_map* val, bool do_assert)
{
	as_orderedmap_iterator iter;

	do_ck_assert_msg(val != NULL, "Expected a map, got something else");
	uint32_t map_size = as_map_size(val);
	do_ck_assert_int_eq(map_size, bin_spec->map.length);

	// n_remaining will hold the number of this specific bin spec we are
	// expecting to see
	uint32_t* n_remaining = (uint32_t*) alloca(bin_spec->map.n_entries * sizeof(uint32_t));
	for (uint32_t i = 0; i < bin_spec->map.n_entries; i++) {
		n_remaining[i] = bin_spec->map.kv_pairs[i].key.n_repeats;
	}

	for (as_orderedmap_iterator_init(&iter, (as_orderedmap*) val);
			as_orderedmap_iterator_has_next(&iter);) {

		const as_val* kv_pair = as_orderedmap_iterator_next(&iter);
		const as_val* key = as_pair_1(as_pair_fromval(kv_pair));
		const as_val* val = as_pair_2(as_pair_fromval(kv_pair));

		// iterate over the available kv_pairs to look for a matching one
		uint32_t i;
		for (i = 0; i < bin_spec->map.n_entries; i++) {
			if (n_remaining[i] == 0) {
				continue;
			}

			const struct bin_spec_s* key_spec = &bin_spec->map.kv_pairs[i].key;
			const struct bin_spec_s* val_spec = &bin_spec->map.kv_pairs[i].val;

			if (_dbg_validate_bin_spec(key_spec, key, false) &&
					_dbg_validate_bin_spec(val_spec, val, false)) {
				n_remaining[i]--;
				break;
			}
		}
		if (i == bin_spec->map.n_entries) {
			do_ck_assert_msg(false, "No matching bin_spec found for entry %s",
					as_val_tostring(kv_pair));
		}
	}

	// make sure all of n_remaining is 0
	for (uint32_t i = 0; i < bin_spec->map.n_entries; i++) {
		do_ck_assert_int_eq(0, n_remaining[i]);
	}
	return true;
}

#endif /* _TEST */

