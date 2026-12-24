// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

//==========================================================
// Includes.
//

#include <transaction.h>

#include <assert.h>
#ifndef __aarch64__
#include <xmmintrin.h>
#endif

#include <aerospike/aerospike_batch.h>
#include <aerospike/aerospike_key.h>
// as_event_execute(), to run a task on an event loop's thread
#include <aerospike/as_event_internal.h>
#include <citrusleaf/cf_clock.h>

#include <benchmark.h>
#include <common.h>
#include <coordinator.h>
#include <queue.h>
#include <workload.h>


//==========================================================
// Typedefs & constants.
//

struct async_run_s;

struct async_data_s {
	cdata_t* cdata;
	stage_t* stage;
	// the async stage this slot runs in
	struct async_run_s* run;
	// queue to place this item back on once the callback has finished
	queue_t* adata_q;

	// keep each async_data in the same event loop to prevent the possibility
	// of overflowing an event loop due to bad scheduling
	as_event_loop* ev_loop;

	// the time at which the async call was made
	uint64_t start_time;

	// the key to be used in the async calls
	as_key key;

	// what type of operation is being performed
	enum {
		read_op,
		write_op,
		delete_op,
		udf_op
	} op;
};

// the slots an event loop's completions freed, which one task on that loop
// issues together. Only that loop's thread touches them.
struct async_pending_s {
	struct async_data_s** slots;
	uint32_t n;
	bool scheduled;
};

// An async stage's commands. An unthrottled stage issues each next command
// from the completion of the last (TOOLS-2054): its dispatcher thread only
// starts the first commands, rather than spinning while waiting for a free
// slot. A completion doesn't issue the next command from within itself: it
// adds its slot to its event loop's pending slots, and one task, queued to
// that loop, issues all that have gathered. Issuing each command from within
// its completion was 17% to 35% slower with one event loop, and a task for
// each command costs a lock and a wakeup each. A throttled stage issues every
// command from the dispatcher, which sleeps between them.
struct async_run_s {
	tdata_t* tdata;
	cdata_t* cdata;
	const stage_t* stage;
	queue_t* adata_q;

	// whether completions issue the next commands
	bool from_completions;
	// a copy of tdata for each event loop, with its own random generator, for
	// the commands that loop's completions issue
	tdata_t* loop_tdatas;
	uint32_t n_loops;
	struct async_pending_s* pending;

	// a linear stage's next key, which every issuer takes from
	_Atomic(uint64_t) next_key;

	// cumulative shares of the random workloads, in _random_fp() units
	uint32_t read_pct;
	uint32_t write_pct;
};

// how deep this thread is in issuing a command from a completion, or the
// dispatcher's issue of one. A command that fails before it is sent calls its
// listener from within the issue, which must not issue again from there.
static _Thread_local uint32_t tl_issue_depth = 0;

// the kind of command an async listener completes, which its -d label names
typedef enum {
	ASYNC_SINGLE,
	ASYNC_BATCH,
	ASYNC_CDT
} async_kind_t;


//==========================================================
// Forward Declarations.
//

// Random number helper methods
LOCAL_HELPER uint32_t _pct_to_fp(float pct);
LOCAL_HELPER uint32_t _random_fp(as_random*);

// Latency recrding helpers
LOCAL_HELPER void _record_read(cdata_t* cdata, uint64_t dt_us);
LOCAL_HELPER void _record_write(cdata_t* cdata, uint64_t dt_us);
LOCAL_HELPER void _record_udf(cdata_t* cdata, uint64_t dt_us);

// Read/Write singular/batch synchronous operations
LOCAL_HELPER int _write_record_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_key* key, as_record* rec, bool is_delete);
LOCAL_HELPER int _read_record_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, as_key* key);
LOCAL_HELPER int _batch_read_record_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_batch_read_records* records);
LOCAL_HELPER int _apply_udf_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, as_key* key);
LOCAL_HELPER int _batch_write_record_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_batch_records* records, bool is_delete);

// Read/Write singular/batch asynchronous operations
LOCAL_HELPER int _write_record_async(as_key* key, as_record* rec,
		struct async_data_s* adata, tdata_t* tdata, cdata_t* cdata);
LOCAL_HELPER int _read_record_async(as_key* key, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata, const stage_t* stage);
LOCAL_HELPER int _batch_read_record_async(as_batch_read_records* keys,
		struct async_data_s* adata, tdata_t* tdata, cdata_t* cdata);
LOCAL_HELPER int _apply_udf_async(as_key* key, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata, const stage_t* stage);
LOCAL_HELPER int _batch_write_record_async(as_batch_records* keys, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata);

// Thread worker helper methods
LOCAL_HELPER void _calculate_subrange(uint64_t key_start, uint64_t key_end,
		uint32_t t_idx, uint32_t n_threads, uint64_t* t_start, uint64_t* t_end);
LOCAL_HELPER void _gen_key(uint64_t key_val, as_key* key, const cdata_t* cdata);
LOCAL_HELPER as_record* _gen_record(uint64_t key_val, const cdata_t* cdata,
		tdata_t* tdata, const stage_t* stage);
LOCAL_HELPER bool _deletes_records(const stage_t* stage);
LOCAL_HELPER as_record* _gen_nil_record(tdata_t* tdata, const stage_t* stage);
LOCAL_HELPER void _destroy_batch_records(as_batch_records* records);
LOCAL_HELPER void _destroy_record(as_record* rec, const stage_t* stage);
LOCAL_HELPER as_batch_records* _gen_batch_writes(const cdata_t* cdata,
		tdata_t* tdata, const stage_t* stage, bool randomKeys, uint64_t key_start);
LOCAL_HELPER as_batch_records* _gen_batch_deletes(const cdata_t* cdata,
		tdata_t* tdata,	const stage_t* stage, bool randomKeys,
		uint64_t start_key);
LOCAL_HELPER as_batch_records*
_gen_batch_writes_sequential_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage, uint64_t start_key);
LOCAL_HELPER as_batch_records*
_gen_batch_writes_random_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage);
LOCAL_HELPER void throttle(tdata_t* tdata, thr_coord_t* coord);
LOCAL_HELPER as_batch_records* _gen_batch_deletes_random_keys(
		const cdata_t* cdata, tdata_t* tdata, const stage_t* stage);
LOCAL_HELPER as_batch_records* _gen_batch_deletes_sequential_keys(
		const cdata_t* cdata, tdata_t* tdata, const stage_t* stage, uint64_t start_key);
// Synchronous workload helper methods
LOCAL_HELPER void random_read(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER void random_write(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER void random_udf(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER void random_delete(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);

// Synchronous workload methods
LOCAL_HELPER void linear_writes(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage);
LOCAL_HELPER void random_read_write(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER void random_read_write_udf(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER void linear_deletes(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage);
LOCAL_HELPER void random_read_write_delete(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);

// Asynchronous workload helper methods
LOCAL_HELPER void random_read_async(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage, struct async_data_s* adata);
LOCAL_HELPER void random_write_async(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage, struct async_data_s* adata);
LOCAL_HELPER void random_udf_async(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage, struct async_data_s* adata);
LOCAL_HELPER void random_delete_async(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage, struct async_data_s* adata);

// Asynchronous workload methods
LOCAL_HELPER void _async_count_failure(cdata_t* cdata, int op, bool timeout);
LOCAL_HELPER void _async_log_error(const struct async_data_s* adata,
		const as_error* err, async_kind_t kind);
LOCAL_HELPER void _async_listener(as_error* err, void* udata,
		as_event_loop* event_loop, async_kind_t kind);
LOCAL_HELPER void _async_read_listener(as_error* err, as_record* rec, void* udata,
		as_event_loop* event_loop);
LOCAL_HELPER void _async_write_listener(as_error* err, void* udata,
		as_event_loop* event_loop);
LOCAL_HELPER void _async_batch_read_listener(as_error* err,
		as_batch_read_records* records, void* udata, as_event_loop* event_loop);
LOCAL_HELPER void _async_batch_write_listener(as_error* err, as_batch_read_records* records,
		void* udata, as_event_loop* event_loop);
LOCAL_HELPER void _async_val_listener(as_error* err, as_val* val, void* udata,
		as_event_loop* event_loop);
LOCAL_HELPER void _async_cdt_listener(as_error* err, as_record* rec, void* udata,
		as_event_loop* event_loop);

// Main worker thread helper methods
LOCAL_HELPER void _set_stage_policies(tdata_t* tdata, stage_t* stage);

// Main worker thread loop
LOCAL_HELPER void do_sync_workload(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, stage_t* stage);
LOCAL_HELPER void do_async_workload(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, stage_t* stage);
LOCAL_HELPER void init_stage(const cdata_t* cdata, tdata_t* tdata,
		stage_t* stage);

// CDT workload helpers
LOCAL_HELPER uint16_t _cdt_count_write_ops(const stage_t* stage);
LOCAL_HELPER void _build_cdt_write_ops(tdata_t* tdata, const cdata_t* cdata,
		const stage_t* stage, as_operations* ops);
LOCAL_HELPER void _build_cdt_read_ops(tdata_t* tdata, const stage_t* stage,
		as_operations* ops);
LOCAL_HELPER int _cdt_op_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_key* key, const as_operations* ops,
		bool is_write);
LOCAL_HELPER int _cdt_op_async(as_key* key, const as_operations* ops,
		struct async_data_s* adata, tdata_t* tdata, cdata_t* cdata);
LOCAL_HELPER void random_cdt_op(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage, bool is_write);
LOCAL_HELPER void random_cdt(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage);
LOCAL_HELPER bool _async_issue(struct async_run_s* run, tdata_t* tdata,
		struct async_data_s* adata);
LOCAL_HELPER bool _async_issue_guarded(struct async_run_s* run,
		tdata_t* tdata, struct async_data_s* adata);
LOCAL_HELPER void _async_issue_pending(as_event_loop* event_loop, void* udata);
LOCAL_HELPER void _init_cdt_stage(const cdata_t* cdata, tdata_t* tdata,
		const stage_t* stage);
LOCAL_HELPER void _terminate_cdt_stage(tdata_t* tdata);
LOCAL_HELPER void terminate_stage(const cdata_t* cdata, tdata_t* tdata,
		stage_t* stage);


//==========================================================
// Public API.
//

void*
transaction_worker(void* udata)
{
	tdata_t* tdata = (tdata_t*) udata;
	cdata_t* cdata = tdata->cdata;
	thr_coord_t* coord = tdata->coord;

	while (!tdata->finished) {
		uint32_t stage_idx = tdata->stage_idx;
		stage_t* stage = &cdata->stages.stages[stage_idx];

		init_stage(cdata, tdata, stage);

		if (stage->async) {
			do_async_workload(tdata, cdata, coord, stage);
		}
		else {
			do_sync_workload(tdata, cdata, coord, stage);
		}
		// check tdata->finished before locking
		if (tdata->finished) {
			break;
		}
		terminate_stage(cdata, tdata, stage);
		thr_coordinator_wait(coord);
	}

	return NULL;
}


//==========================================================
// Local helpers.
//

/******************************************************************************
 * Random number helper methods
 *****************************************************************************/

LOCAL_HELPER uint32_t
_pct_to_fp(float pct)
{
	// multiply pct by 2**24 before dividing by 100 and casting to an int,
	// since floats have 24 bits of precision including the leading 1,
	// so that read_pct is pct% between 0 and 2**24
	return (uint32_t) ((0x01000000 * pct) / 100);
}

LOCAL_HELPER uint32_t
_random_fp(as_random* random)
{
	uint32_t die = as_random_next_uint32(random);
	// floats have 24 bits of precision (including implicit leading 1)
	return die & 0x00ffffff;
}

/******************************************************************************
 * Latency recording helpers
 *
 * The HDR histograms exist with --latency or --hdr-hist (see
 * initialize_histograms), and the others are set up with --output-file.
 *****************************************************************************/

LOCAL_HELPER void
_record_read(cdata_t* cdata, uint64_t dt_us)
{
	if (cdata->read_hdr != NULL) {
		hdr_record_value_atomic(cdata->read_hdr, dt_us);
	}
	if (cdata->histogram_output != NULL) {
		histogram_incr(&cdata->read_histogram, dt_us);
	}
	cdata->read_hit_count++;
}

LOCAL_HELPER void
_record_write(cdata_t* cdata, uint64_t dt_us)
{
	if (cdata->write_hdr != NULL) {
		hdr_record_value_atomic(cdata->write_hdr, dt_us);
	}
	if (cdata->histogram_output != NULL) {
		histogram_incr(&cdata->write_histogram, dt_us);
	}
	cdata->write_count++;
}

LOCAL_HELPER void
_record_udf(cdata_t* cdata, uint64_t dt_us)
{
	if (cdata->udf_hdr != NULL) {
		hdr_record_value_atomic(cdata->udf_hdr, dt_us);
	}
	if (cdata->histogram_output != NULL) {
		histogram_incr(&cdata->udf_histogram, dt_us);
	}
	cdata->udf_count++;
}


/******************************************************************************
 * Read/Write singular/batch synchronous operations
 *****************************************************************************/

LOCAL_HELPER int
_write_record_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		as_key* key, as_record* rec, bool is_delete)
{
	as_status status;
	as_error err;

	uint64_t start = cf_getus();
	if (rec == NULL) {
		// a delete of the whole record
		status = aerospike_key_remove(&cdata->client, &err,
				&tdata->policies.remove, key);
	}
	else {
		status = aerospike_key_put(&cdata->client, &err, &tdata->policies.write,
				key, rec);
	}
	uint64_t end = cf_getus();

	if (status == AEROSPIKE_OK) {
		_record_write(cdata, end - start);
		throttle(tdata, coord);
		return 0;
	}

	// Handle error conditions.
	if (status == AEROSPIKE_ERR_RECORD_NOT_FOUND) {
		// writes create a missing record (exists is IGNORE or
		// CREATE_OR_REPLACE), so only a delete, a record delete or a write of
		// nil bins, finds no record. That is a miss, as for a read, not an
		// error.
		cdata->write_miss_count++;
	}
	else if (status == AEROSPIKE_ERR_TIMEOUT) {
		cdata->write_timeout_count++;
	}
	else {
		cdata->write_error_count++;

		if (cdata->debug) {
			blog_error("%s error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n", is_delete ? "Delete" : "Write",
					cdata->namespace, cdata->set, key->value.integer.value,
					status, err.message);
		}
	}
	throttle(tdata, coord);
	return -1;
}

LOCAL_HELPER int
_batch_write_record_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_batch_records* records, bool is_delete)
{
	as_status status;
	as_error err;

	uint64_t start = cf_getus();
	status = aerospike_batch_write(&cdata->client, &err, &tdata->policies.batch,
			records);
	uint64_t end = cf_getus();

	if (status == AEROSPIKE_OK) {
		_record_write(cdata, end - start);
		throttle(tdata, coord);
		return status;
	}

	// Handle error conditions.
	if (status == AEROSPIKE_ERR_TIMEOUT) {
		cdata->write_timeout_count++;
	}
	else {
		cdata->write_error_count++;

		if (cdata->debug) {
			blog_error("Batch %s error: ns=%s set=%s code=%d "
					"message=%s\n", is_delete ? "delete" : "write",
					cdata->namespace, cdata->set, status, err.message);
		}
	}

	throttle(tdata, coord);
	return status;
}

LOCAL_HELPER int
_read_record_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, as_key* key)
{
	as_record* rec = NULL;
	as_status status;
	as_error err;

	uint64_t start, end;
	if (stage->read_bins) {
		start = cf_getus();
		status = aerospike_key_select(&cdata->client, &err, &tdata->policies.read,
				key, (const char**) stage->read_bins, &rec);
		end = cf_getus();
	}
	else {
		start = cf_getus();
		status = aerospike_key_get(&cdata->client, &err, &tdata->policies.read,
				key, &rec);
		end = cf_getus();
	}

	if (status == AEROSPIKE_OK) {
		_record_read(cdata, end - start);
		as_record_destroy(rec);
		throttle(tdata, coord);
		return status;
	}

	// Handle error conditions.
	if (status == AEROSPIKE_ERR_RECORD_NOT_FOUND) {
		cdata->read_miss_count++;
	}
	else if (status == AEROSPIKE_ERR_TIMEOUT) {
		cdata->read_timeout_count++;
	}
	else {
		cdata->read_error_count++;

		if (cdata->debug) {
			blog_error("Read error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n",
					cdata->namespace, cdata->set, key->value.integer.value,
					status, err.message);
		}
	}

	as_record_destroy(rec);
	throttle(tdata, coord);
	return status;
}

LOCAL_HELPER int
_batch_read_record_sync(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, as_batch_read_records* records)
{
	as_status status;
	as_error err;

	uint64_t start = cf_getus();
	status = aerospike_batch_read(&cdata->client, &err, &tdata->policies.batch,
			records);
	uint64_t end = cf_getus();

	if (status == AEROSPIKE_OK) {
		_record_read(cdata, end - start);
		throttle(tdata, coord);
		return status;
	}

	// Handle error conditions.
	if (status == AEROSPIKE_ERR_TIMEOUT) {
		cdata->read_timeout_count++;
	}
	else {
		cdata->read_error_count++;

		if (cdata->debug) {
			blog_error("Batch read error: ns=%s set=%s code=%d "
					"message=%s\n",
					cdata->namespace, cdata->set, status, err.message);
		}
	}

	throttle(tdata, coord);
	return status;
}

LOCAL_HELPER int
_apply_udf_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, as_key* key)
{
	as_status status;
	as_error err;
	uint64_t start, end;
	// the client sets val only when the apply gets a reply
	as_val* val = NULL;

	as_list* args;
	if (stage->random) {
		as_val* args_val = obj_spec_gen_value(&stage->udf_fn_args, tdata->random,
				NULL, 0);
		args = as_list_fromval(args_val);
		assert(args != NULL);
	}
	else {
		args = tdata->fixed_udf_fn_args;
	}

	start = cf_getus();
	status = aerospike_key_apply(&cdata->client, &err, &tdata->policies.apply, key,
			stage->udf_package_name, stage->udf_fn_name, args, &val);
	end = cf_getus();

	if (status == AEROSPIKE_OK || status == AEROSPIKE_ERR_RECORD_NOT_FOUND) {
		_record_udf(cdata, end - start);
		as_val_destroy(val);
		if (stage->random) {
			as_val_destroy((as_val*) args);
		}
		throttle(tdata, coord);
		return status;
	}

	// Handle error conditions.
	if (status == AEROSPIKE_ERR_TIMEOUT) {
		cdata->udf_timeout_count++;
	}
	else {
		cdata->udf_error_count++;

		if (cdata->debug) {
			blog_error("UDF error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n",
					cdata->namespace, cdata->set, key->value.integer.value,
					status, err.message);
		}
	}

	as_val_destroy(val);
	if (stage->random) {
		as_val_destroy((as_val*) args);
	}
	throttle(tdata, coord);
	return status;
}


/******************************************************************************
 * Read/Write singular/batch asynchronous operations
 *****************************************************************************/

LOCAL_HELPER int
_write_record_async(as_key* key, as_record* rec, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata)
{
	as_status status;
	as_error err;

	adata->start_time = cf_getus();
	if (rec == NULL) {
		// a delete of the whole record
		status = aerospike_key_remove_async(&cdata->client, &err,
				&tdata->policies.remove, key, _async_write_listener, adata,
				adata->ev_loop, NULL);
	}
	else {
		status = aerospike_key_put_async(&cdata->client, &err,
				&tdata->policies.write, key, rec, _async_write_listener, adata,
				adata->ev_loop, NULL);
	}

	if (status != AEROSPIKE_OK) {
		// if the async call failed for any reason, call the callback directly
		_async_write_listener(&err, adata, adata->ev_loop);
	}

	return status;
}

LOCAL_HELPER int
_batch_write_record_async(as_batch_records* keys, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata)
{
	as_status status;
	as_error err;

	adata->start_time = cf_getus();
	status = aerospike_batch_write_async(&cdata->client, &err,
			&tdata->policies.batch, keys, _async_batch_write_listener, adata,
			adata->ev_loop);

	if (status != AEROSPIKE_OK) {
		// if the async call failed for any reason, call the callback directly
		_async_batch_write_listener(&err, NULL, adata, adata->ev_loop);
	}

	return status;
}

LOCAL_HELPER int
_read_record_async(as_key* key, struct async_data_s* adata, tdata_t* tdata,
		cdata_t* cdata, const stage_t* stage)
{
	as_status status;
	as_error err;

	if (stage->read_bins) {
		adata->start_time = cf_getus();
		status = aerospike_key_select_async(&cdata->client, &err,
				&tdata->policies.read, key, (const char**) stage->read_bins,
				_async_read_listener, adata, adata->ev_loop, NULL);
	}
	else {
		adata->start_time = cf_getus();
		status = aerospike_key_get_async(&cdata->client, &err,
				&tdata->policies.read, key, _async_read_listener, adata,
				adata->ev_loop, NULL);
	}

	if (status != AEROSPIKE_OK) {
		// if the async call failed for any reason, call the callback directly
		_async_read_listener(&err, NULL, adata, adata->ev_loop);
	}

	return status;
}

LOCAL_HELPER int
_batch_read_record_async(as_batch_read_records* keys, struct async_data_s* adata,
		tdata_t* tdata, cdata_t* cdata)
{
	as_status status;
	as_error err;

	adata->start_time = cf_getus();
	status = aerospike_batch_read_async(&cdata->client, &err,
			&tdata->policies.batch, keys, _async_batch_read_listener, adata,
			adata->ev_loop);

	if (status != AEROSPIKE_OK) {
		// if the async call failed for any reason, call the callback directly
		_async_batch_read_listener(&err, NULL, adata, adata->ev_loop);
	}

	return status;
}

LOCAL_HELPER int
_apply_udf_async(as_key* key, struct async_data_s* adata, tdata_t* tdata,
		cdata_t* cdata, const stage_t* stage)
{
	as_status status;
	as_error err;

	as_list* args;
	if (stage->random) {
		as_val* val = obj_spec_gen_value(&stage->udf_fn_args, tdata->random, NULL, 0);
		args = as_list_fromval(val);
		assert(args != NULL);
	}
	else {
		args = tdata->fixed_udf_fn_args;
	}

	adata->start_time = cf_getus();
	status = aerospike_key_apply_async(&cdata->client, &err, &tdata->policies.apply,
			key, stage->udf_package_name, stage->udf_fn_name, args,
			_async_val_listener, adata, adata->ev_loop, NULL);

	if (stage->random) {
		as_val_destroy((as_val*) args);
	}

	if (status != AEROSPIKE_OK) {
		// if the async call failed for any reason, call the callback directly
		_async_read_listener(&err, NULL, adata, adata->ev_loop);
	}

	return status;
}


/******************************************************************************
 * Thread worker helper methods
 *****************************************************************************/

/*
 * calculates the subrange of keys that the given thread should operate on,
 * which is done by evenly dividing the interval into n_threads intervals
 */
LOCAL_HELPER void
_calculate_subrange(uint64_t key_start, uint64_t key_end, uint32_t t_idx,
		uint32_t n_threads, uint64_t* t_start, uint64_t* t_end)
{
	uint64_t n_keys = key_end - key_start;
	*t_start = key_start + ((n_keys * t_idx) / n_threads);
	*t_end   = key_start + ((n_keys * (t_idx + 1)) / n_threads);
}

LOCAL_HELPER void
_gen_key(uint64_t key_val, as_key* key, const cdata_t* cdata)
{
	as_key_init_int64(key, cdata->namespace, cdata->set, key_val);
}

/*
 * generates a record with given key following the obj_spec in cdata
 */
LOCAL_HELPER as_record*
_gen_record(uint64_t key_val, const cdata_t* cdata, tdata_t* tdata,
		const stage_t* stage)
{
	as_record* rec;
	uint64_t record_seed;
	const uint64_t* seed_ptr = NULL;

	if (cdata->seed_set) {
		uint64_t x = cdata->seed ^ (key_val * 0x9E3779B97F4A7C15LU);
		record_seed = splitmix64(&x);
		seed_ptr = &record_seed;
	}

	uint32_t write_all_pct = _pct_to_fp(stage->workload.write_all_pct);
	uint32_t die = _random_fp(tdata->random);

	if (die < write_all_pct) {
		if (stage->random) {
			uint32_t n_objs = obj_spec_n_bins(&stage->obj_spec);
			rec = as_record_new(n_objs);

			obj_spec_populate_bins_named(&stage->obj_spec, rec, tdata->random,
					(const as_bin_name*) stage->bin_names, NULL, 0,
					cdata->compression_ratio, seed_ptr);
			rec->ttl = stage->ttl;
		}
		else {
			rec = &tdata->fixed_full_record;
		}
	}
	else {
		if (stage->random) {
			rec = as_record_new(stage->n_write_bins);

			obj_spec_populate_bins_named(&stage->obj_spec, rec, tdata->random,
					(const as_bin_name*) stage->bin_names, stage->write_bins,
					stage->n_write_bins, cdata->compression_ratio, seed_ptr);
			rec->ttl = stage->ttl;
		}
		else {
			rec = &tdata->fixed_partial_record;
		}
	}
	return rec;
}

/*
 * generates a batch of write records with nil bins, used for deleting bins
 * or entire records. keys are generated randomly between stage->key_start and stage->key_end
 */
LOCAL_HELPER inline as_batch_records*
_gen_batch_deletes_random_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage)
{
	return _gen_batch_deletes(cdata, tdata, stage, true, stage->key_start);
}

/*
 * generates a batch of write records with nil bins, used for deleting bins
 * or entire records. keys used in the batch remove will be sequential from key_start
 */
LOCAL_HELPER inline as_batch_records*
_gen_batch_deletes_sequential_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage, uint64_t start_key)
{
	return _gen_batch_deletes(cdata, tdata, stage, false, start_key);
}

/*
 * generates operations to delete a batch of records/bins following the obj_spec in cdata
 * if randomKeys == false the keys used in the batch writes will be sequential from key_start
 * otherwise keys are generated randomly between stage->key_start and stage->key_end
 * this function should only be called through its wrappers _gen_batch_deletes_random_keys
 * and _gen_batch_deletes_sequential_keys
 */
LOCAL_HELPER as_batch_records*
_gen_batch_deletes(const cdata_t* cdata, tdata_t* tdata,
		const stage_t* stage, bool randomKeys, uint64_t start_key)
{
	uint32_t batch_size = stage->batch_delete_size;
	uint64_t key_val = start_key;
	as_record* rec = _gen_nil_record(tdata, stage);

	as_batch_records* batch = as_batch_records_create(batch_size);

	for (uint32_t i = 0; i < batch_size; i++) {
		as_key* key;

		if (rec == NULL) {
			// a delete of the whole record
			as_batch_remove_record* batch_remove = as_batch_remove_reserve(batch);
			batch_remove->policy = &tdata->policies.batch_remove;
			key = &batch_remove->key;
		}
		else {
			as_batch_write_record* batch_write = as_batch_write_reserve(batch);

			// set the batch write record policy to that of the stage
			// for uniform behavior across the batch
			batch_write->policy = &tdata->policies.batch_write;

			// write the nil bins as a series of bin-ops on the key
			as_operations* op = as_operations_new(rec->bins.size);
			op->ttl = rec->ttl;
			op->gen = rec->gen;
			for (uint32_t bin_idx = 0; bin_idx < rec->bins.size; bin_idx++) {
				as_bin* bin = &rec->bins.entries[bin_idx];
				as_operations_add_write(op, bin->name, bin->valuep);
				as_val_reserve(bin->valuep);
			}
			batch_write->ops = op;
			key = &batch_write->key;
		}

		// set the key value pointer to the address of its own value so that
		// when the key is initialized, its value is stored in key->value
		key->valuep = &key->value;

		if (randomKeys) {
			key_val = stage_gen_random_key(stage, tdata->random);
		}
		_gen_key(key_val, key, cdata);
		++key_val;
	}

	return batch;
}

/*
 * generates operations to write a batch of records following the obj_spec in cdata
 * keys are generated randomly between stage->key_start and stage->key_end
 */
LOCAL_HELPER inline as_batch_records*
_gen_batch_writes_random_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage)
{
	return _gen_batch_writes(cdata, tdata, stage, true, stage->key_start);
}

/*
 * generates operations to write a batch of records following the obj_spec in cdata
 * keys used in the batch writes will be sequential from key_start
 */
LOCAL_HELPER inline as_batch_records*
_gen_batch_writes_sequential_keys(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage, uint64_t start_key)
{
	return _gen_batch_writes(cdata, tdata, stage, false, start_key);
}

/*
 * generates operations to write a batch of records following the obj_spec in cdata
 * if randomKeys == false the keys used in the batch writes will be sequential from key_start
 * otherwise keys are generated randomly between stage->key_start and stage->key_end
 * this function should only be called through its wrappers _gen_batch_writes_random_keys
 * and _gen_batch_writes_sequential_keys
 */
LOCAL_HELPER as_batch_records*
_gen_batch_writes(const cdata_t* cdata, tdata_t* tdata,	
		const stage_t* stage, bool randomKeys, uint64_t start_key)
{
	uint32_t batch_size = stage->batch_write_size;
	uint64_t key_val = start_key;

	as_batch_records* batch = as_batch_records_create(batch_size);

	for (uint32_t i = 0; i < batch_size; i++) {
		if (randomKeys) {
			key_val = stage_gen_random_key(stage, tdata->random);
		}

		as_record* rec = _gen_record(key_val, cdata, tdata, stage);

		as_batch_write_record* batch_write = as_batch_write_reserve(batch);
		// set the batchwrite key value pointer to the address of its own
		// value so that when the key is initialized, its value is stored
		// in batch_write->key.value
		batch_write->key.valuep = &batch_write->key.value;

		// set the batch write record policy to that of the stage
		// for uniform behavior across the batch
		batch_write->policy = &tdata->policies.batch_write;

		_gen_key(key_val, &batch_write->key, cdata);
		if (!randomKeys) {
			++key_val;
		}

		// write the record as a series of bin-ops on the key
		as_operations* op = as_operations_new(rec->bins.size);
		op->ttl = rec->ttl;
		op->gen = rec->gen;
		for (uint32_t bin_idx = 0; bin_idx < rec->bins.size; bin_idx++) {
			as_bin* bin = &rec->bins.entries[bin_idx];
			as_operations_add_write(op, bin->name, bin->valuep);
			as_val_reserve(bin->valuep);
		}

		batch_write->ops = op;

		_destroy_record(rec, stage);
	}

	return batch;
}

/*
 * whether a stage's deletes remove whole records. A DB stage with --write-bins
 * deletes only those bins, by writing them as nil. Every other delete, of RUD
 * or of DB on all bins, is a record delete, which the server counts as a
 * delete (client_delete_success, batch_sub_delete_success), not a write, and
 * which needs no read of the record.
 */
LOCAL_HELPER bool
_deletes_records(const stage_t* stage)
{
	return stage->workload.type != WORKLOAD_TYPE_D ||
		stage->workload.write_all_pct == 100;
}

/*
 * the record a delete writes: NULL for a record delete, else the thread's
 * record of the stage's --write-bins set to nil
 */
LOCAL_HELPER as_record*
_gen_nil_record(tdata_t* tdata, const stage_t* stage)
{
	return _deletes_records(stage) ? NULL : &tdata->fixed_delete_record;
}

/*
 * destroys a batch of records, with the operations of its writes
 */
LOCAL_HELPER void
_destroy_batch_records(as_batch_records* records)
{
	for (uint32_t i = 0; i < records->list.size; i++) {
		as_batch_base_record* r = as_vector_get(&records->list, i);

		if (r->type == AS_BATCH_WRITE) {
			as_operations_destroy(((as_batch_write_record*) r)->ops);
		}
	}
	as_batch_records_destroy(records);
}

LOCAL_HELPER void
_destroy_record(as_record* rec, const stage_t* stage)
{
	// don't destroy the records if the workload isn't randomized
	if (stage->random) {
		as_record_destroy(rec);
	}
}

/*
 * throttler to be called between every transaction
 */
LOCAL_HELPER void
throttle(tdata_t* tdata, thr_coord_t* coord)
{
	struct timespec wake_up;

	if (tdata->dyn_throttle.target_period != 0) {
		clock_gettime(COORD_CLOCK, &wake_up);

		uint64_t pause_for = dyn_throttle_pause_for(&tdata->dyn_throttle,
				timespec_to_us(&wake_up));
		timespec_add_us(&wake_up, pause_for);
		thr_coordinator_sleep(coord, &wake_up);
	}
}


/******************************************************************************
 * Synchronous workload helper methods
 *****************************************************************************/

LOCAL_HELPER void
random_read(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	as_key key;
	uint32_t batch_size = stage->batch_read_size;

	if (batch_size <= 1) {
		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);
		_gen_key(key_val, &key, cdata);

		_read_record_sync(tdata, cdata, coord, stage, &key);
		as_key_destroy(&key);
	}
	else {
		// generate a batch of random keys
		as_batch_read_records* keys = as_batch_read_create(batch_size);
		for (uint32_t i = 0; i < batch_size; i++) {
			uint64_t key_val =
				stage_gen_random_key(stage, tdata->random);
			as_batch_read_record* key = as_batch_read_reserve(keys);
			_gen_key(key_val, &key->key, cdata);
			if (stage->read_bins) {
				key->read_all_bins = false;
				key->bin_names = stage->read_bins;
				key->n_bin_names = stage->n_read_bins;
			}
			else {
				key->read_all_bins = true;
			}
		}

		_batch_read_record_sync(tdata, cdata, coord, keys);
		as_batch_read_destroy(keys);
	}
}

LOCAL_HELPER void
random_write(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	if (stage->batch_write_size <= 1) {
		as_key key;
		as_record* rec;

		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);
		_gen_key(key_val, &key, cdata);

		// create a record
		rec = _gen_record(key_val, cdata, tdata, stage);

		// write this record to the database
		_write_record_sync(tdata, cdata, coord, &key, rec, false);

		_destroy_record(rec, stage);
		as_key_destroy(&key);
	}
	else {
		as_batch_records* batch;

		batch = _gen_batch_writes_random_keys(cdata, tdata, stage);
		_batch_write_record_sync(tdata, cdata, coord, batch, false);

		_destroy_batch_records(batch);
	}
}

LOCAL_HELPER void
random_udf(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	as_key key;

	// generate a random key
	uint64_t key_val = stage_gen_random_key(stage, tdata->random);
	_gen_key(key_val, &key, cdata);

	_apply_udf_sync(tdata, cdata, coord, stage, &key);
	as_key_destroy(&key);
}

LOCAL_HELPER void
random_delete(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{

	if (stage->batch_delete_size <= 1) {
		as_key key;
		as_record* rec;

		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);
		_gen_key(key_val, &key, cdata);

		// create a record
		rec = _gen_nil_record(tdata, stage);

		// write this record to the database
		_write_record_sync(tdata, cdata, coord, &key, rec, true);

		// don't destroy delete records
		as_key_destroy(&key);
	}
	else {
		as_batch_records* batch;

		batch = _gen_batch_deletes_random_keys(cdata, tdata, stage);
		_batch_write_record_sync(tdata, cdata, coord, batch, true);

		_destroy_batch_records(batch);
	}
}


/******************************************************************************
 * Synchronous workload methods
 *****************************************************************************/

/*
 * TODO add work queue that threads can pull batches of keys from, rather than
 * having each thread take a predefined segment of the set of all keys
 */
LOCAL_HELPER void
linear_writes(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	uint32_t t_idx = tdata->t_idx;
	uint64_t start_key, end_key;
	uint64_t key_val;

	as_key key;
	as_record* rec;

	// each worker thread takes a subrange of the total set of keys being
	// inserted, all approximately equal in size
	_calculate_subrange(stage->key_start, stage->key_end, t_idx,
			cdata->transaction_worker_threads, &start_key, &end_key);

	key_val = start_key;
	while (tdata->do_work &&
			key_val < end_key) {

		if (stage->batch_write_size <= 1) {
			// create a record with given key
			_gen_key(key_val, &key, cdata);
			rec = _gen_record(key_val, cdata, tdata, stage);

			// write this record to the database
			_write_record_sync(tdata, cdata, coord, &key, rec, false);

			_destroy_record(rec, stage);
			as_key_destroy(&key);
			key_val++;
		}
		else {
			as_batch_records* batch;

			batch = _gen_batch_writes_sequential_keys(cdata, tdata, stage, key_val);
			_batch_write_record_sync(tdata, cdata, coord, batch, false);
			key_val += stage->batch_write_size;

			_destroy_batch_records(batch);
		}
	}

	// once we've written everything, there's nothing left to do, so tell
	// coord we're done and exit
	thr_coordinator_complete(coord);
}

LOCAL_HELPER void
random_read_write(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	uint32_t read_pct = _pct_to_fp(stage->workload.read_pct);

	// since there is no specific target number of transactions required before
	// the stage is finished, only a timeout, tell the coordinator we are ready
	// to finish as soon as the timer runs out
	thr_coordinator_complete(coord);

	while (tdata->do_work) {
		// roll the die
		uint32_t die = _random_fp(tdata->random);

		if (die < read_pct) {
			random_read(tdata, cdata, coord, stage);
		}
		else {
			random_write(tdata, cdata, coord, stage);
		}
	}
}

LOCAL_HELPER void
random_read_write_udf(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	uint32_t read_pct = _pct_to_fp(stage->workload.read_pct);
	uint32_t write_pct = _pct_to_fp(stage->workload.write_pct);

	// store the cumulative probability in write_pct
	write_pct = read_pct + write_pct;

	// since there is no specific target number of transactions required before
	// the stage is finished, only a timeout, tell the coordinator we are ready
	// to finish as soon as the timer runs out
	thr_coordinator_complete(coord);

	while (tdata->do_work) {
		// roll the die
		uint32_t die = _random_fp(tdata->random);

		if (die < read_pct) {
			random_read(tdata, cdata, coord, stage);
		}
		else if (die < write_pct) {
			random_write(tdata, cdata, coord, stage);
		}
		else {
			random_udf(tdata, cdata, coord, stage);
		}
	}
}

LOCAL_HELPER void
linear_deletes(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	uint32_t t_idx = tdata->t_idx;
	uint64_t start_key, end_key;
	uint64_t key_val;

	as_key key;
	as_record* rec;

	// each worker thread takes a subrange of the total set of keys being
	// inserted, all approximately equal in size
	_calculate_subrange(stage->key_start, stage->key_end, t_idx,
			cdata->transaction_worker_threads, &start_key, &end_key);

	key_val = start_key;
	while (tdata->do_work &&
			key_val < end_key) {

		if (stage->batch_delete_size <= 1) {
			// create a record with given key
			_gen_key(key_val, &key, cdata);
			rec = _gen_nil_record(tdata, stage);

			// delete this record from the database
			_write_record_sync(tdata, cdata, coord, &key, rec, true);

			// don't destroy delete records
			as_key_destroy(&key);

			key_val++;
		}
		else {
			as_batch_records* batch;

			batch = _gen_batch_deletes_sequential_keys(cdata, tdata, stage, key_val);
			_batch_write_record_sync(tdata, cdata, coord, batch, true);
			key_val += stage->batch_delete_size;

			_destroy_batch_records(batch);
		}
	}

	// once we've written everything, there's nothing left to do, so tell
	// coord we're done and exit
	thr_coordinator_complete(coord);
}

LOCAL_HELPER void random_read_write_delete(tdata_t* tdata, cdata_t* cdata,
		thr_coord_t* coord, const stage_t* stage)
{
	uint32_t read_pct = _pct_to_fp(stage->workload.read_pct);
	uint32_t write_pct = _pct_to_fp(stage->workload.write_pct);

	// store the cumulative probability in write_pct
	write_pct = read_pct + write_pct;

	// since there is no specific target number of transactions required before
	// the stage is finished, only a timeout, tell the coordinator we are ready
	// to finish as soon as the timer runs out
	thr_coordinator_complete(coord);

	while (tdata->do_work) {
		// roll the die
		uint32_t die = _random_fp(tdata->random);

		if (die < read_pct) {
			random_read(tdata, cdata, coord, stage);
		}
		else if (die < write_pct) {
			random_write(tdata, cdata, coord, stage);
		}
		else {
			random_delete(tdata, cdata, coord, stage);
		}
	}
}

/******************************************************************************
 * Asynchronous workload helper methods
 *****************************************************************************/

LOCAL_HELPER void
random_read_async(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, struct async_data_s* adata)
{
	uint32_t batch_size = stage->batch_read_size;

	adata->op = read_op;

	if (batch_size <= 1) {
		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);

		_gen_key(key_val, &adata->key, cdata);
		_read_record_async(&adata->key, adata, tdata, cdata, stage);
	}
	else {
		// generate a batch of random keys
		as_batch_read_records* keys = as_batch_read_create(batch_size);
		for (uint32_t i = 0; i < batch_size; i++) {
			uint64_t key_val =
				stage_gen_random_key(stage, tdata->random);
			as_batch_read_record* key = as_batch_read_reserve(keys);
			_gen_key(key_val, &key->key, cdata);
			if (stage->read_bins) {
				key->read_all_bins = false;
				key->bin_names = stage->read_bins;
				key->n_bin_names = stage->n_read_bins;
			}
			else {
				key->read_all_bins = true;
			}
		}

		_batch_read_record_async(keys, adata, tdata, cdata);
	}
}

LOCAL_HELPER void
random_write_async(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, struct async_data_s* adata)
{
	adata->op = write_op;

	if (stage->batch_write_size <= 1) {
		as_record* rec;

		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);

		_gen_key(key_val, &adata->key, cdata);
		rec = _gen_record(key_val, cdata, tdata, stage);

		_write_record_async(&adata->key, rec, adata, tdata, cdata);

		_destroy_record(rec, stage);
	}
	else {
		as_batch_records* batch;

		batch = _gen_batch_writes_random_keys(cdata, tdata, stage);
		_batch_write_record_async(batch, adata, tdata, cdata);
	}
}

LOCAL_HELPER void
random_udf_async(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, struct async_data_s* adata)
{
	// generate a random key
	uint64_t key_val = stage_gen_random_key(stage, tdata->random);
	_gen_key(key_val, &adata->key, cdata);
	adata->op = udf_op;

	_apply_udf_async(&adata->key, adata, tdata, cdata, stage);
}

LOCAL_HELPER void
random_delete_async(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, struct async_data_s* adata)
{
	// counted as a write, as linear deletes are. Set before the branch so that
	// the batch branch doesn't inherit the op this adata last ran.
	adata->op = delete_op;

	if (stage->batch_delete_size <= 1) {
		as_record* rec;

		// generate a random key
		uint64_t key_val = stage_gen_random_key(stage, tdata->random);

		_gen_key(key_val, &adata->key, cdata);
		rec = _gen_nil_record(tdata, stage);

		// don't destroy delete records: the nil record is the thread's own,
		// and every delete of the stage reuses it
		_write_record_async(&adata->key, rec, adata, tdata, cdata);
	}
	else {
		as_batch_records* batch;

		batch = _gen_batch_deletes_random_keys(cdata, tdata, stage);
		_batch_write_record_async(batch, adata, tdata, cdata);
	}
}


/******************************************************************************
 * Asynchronous workload methods
 *****************************************************************************/

LOCAL_HELPER void
_async_count_failure(cdata_t* cdata, int op, bool timeout)
{
	if (op == read_op) {
		if (timeout) {
			cdata->read_timeout_count++;
		}
		else {
			cdata->read_error_count++;
		}
	}
	else if (op == udf_op) {
		if (timeout) {
			cdata->udf_timeout_count++;
		}
		else {
			cdata->udf_error_count++;
		}
	}
	else if (timeout) {
		cdata->write_timeout_count++;
	}
	else {
		cdata->write_error_count++;
	}
}

LOCAL_HELPER void
_async_log_error(const struct async_data_s* adata, const as_error* err,
		async_kind_t kind)
{
	// the same labels as the sync paths log
	static const char* const labels[] = {
		[read_op] = "Read",
		[write_op] = "Write",
		[delete_op] = "Delete",
		[udf_op] = "UDF"
	};
	static const char* const kinds[] = {
		[read_op] = "read",
		[write_op] = "write",
		[delete_op] = "delete",
		[udf_op] = "UDF"
	};
	const cdata_t* cdata = adata->cdata;

	switch (kind) {
		case ASYNC_BATCH:
			// a batch has no one key, and adata->key isn't set for it
			blog_error("Batch %s error: ns=%s set=%s code=%d message=%s\n",
					kinds[adata->op], cdata->namespace, cdata->set, err->code,
					err->message);
			break;

		case ASYNC_CDT:
			blog_error("CDT %s error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n", kinds[adata->op], cdata->namespace,
					cdata->set, adata->key.value.integer.value, err->code,
					err->message);
			break;

		case ASYNC_SINGLE:
			blog_error("%s error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n", labels[adata->op], cdata->namespace,
					cdata->set, adata->key.value.integer.value, err->code,
					err->message);
			break;
	}
}

LOCAL_HELPER void
_async_listener(as_error* err, void* udata, as_event_loop* event_loop,
		async_kind_t kind)
{
	struct async_data_s* adata = (struct async_data_s*) udata;

	cdata_t* cdata = adata->cdata;

	if (!err) {
		uint64_t end = cf_getus();
		if (adata->op == read_op) {
			_record_read(cdata, end - adata->start_time);
		}
		else if (adata->op == udf_op) {
			_record_udf(cdata, end - adata->start_time);
		}
		else {
			_record_write(cdata, end - adata->start_time);
		}

		// keep this slot's next command on the event loop that served it
		adata->ev_loop = event_loop;
	}
	else if ((adata->op == read_op || adata->op == delete_op) &&
			err->code == AEROSPIKE_ERR_RECORD_NOT_FOUND) {
		// as on the sync paths, reading or deleting a missing record is a
		// miss, not an error, and the next command stays on this event loop,
		// as after a hit
		if (adata->op == read_op) {
			cdata->read_miss_count++;
		}
		else {
			cdata->write_miss_count++;
		}
		adata->ev_loop = event_loop;
	}
	else {
		bool timeout = err->code == AEROSPIKE_ERR_TIMEOUT;

		_async_count_failure(cdata, adata->op, timeout);

		if (!timeout && cdata->debug) {
			_async_log_error(adata, err, kind);
		}

		if (err->code == AEROSPIKE_ERR_NO_MORE_CONNECTIONS) {
			// this event loop is full, try another
			adata->ev_loop = NULL;
		}
	}

	// an unthrottled stage issues this slot's next command now, on this
	// event loop, unless the stage is over, or this completion is a failure
	// before sending, called from within an issue: then the slot goes back on
	// the queue, for the dispatcher
	struct async_run_s* run = adata->run;

	if (run->from_completions && tl_issue_depth == 0 && event_loop != NULL &&
			run->tdata->do_work) {
		struct async_pending_s* pending = &run->pending[event_loop->index];

		pending->slots[pending->n++] = adata;
		if (pending->scheduled) {
			return;
		}
		pending->scheduled = true;
		if (as_event_execute(event_loop, _async_issue_pending, run)) {
			return;
		}
		// the loop's task queue refused it: the dispatcher issues this one
		pending->scheduled = false;
		pending->n--;
	}

	// put this adata object back on the queue
	queue_push(adata->adata_q, adata);
}

LOCAL_HELPER void
_async_read_listener(as_error* err, as_record* rec, void* udata,
		as_event_loop* event_loop)
{
	_async_listener(err, udata, event_loop, ASYNC_SINGLE);
}

LOCAL_HELPER void
_async_write_listener(as_error* err, void* udata, as_event_loop* event_loop)
{
	_async_listener(err, udata, event_loop, ASYNC_SINGLE);
}

LOCAL_HELPER void
_async_batch_read_listener(as_error* err, as_batch_read_records* records,
		void* udata, as_event_loop* event_loop)
{
	_async_listener(err, udata, event_loop, ASYNC_BATCH);
	if (records != NULL) {
		as_batch_read_destroy(records);
	}
}

LOCAL_HELPER void
_async_batch_write_listener(as_error* err, as_batch_records* records,
		void* udata, as_event_loop* event_loop)
{
	_async_listener(err, udata, event_loop, ASYNC_BATCH);

	if (records != NULL) {
		_destroy_batch_records(records);
	}
}

LOCAL_HELPER void
_async_val_listener(as_error* err, as_val* val, void* udata,
		as_event_loop* event_loop)
{
	// the client destroys val after this returns
	_async_listener(err, udata, event_loop, ASYNC_SINGLE);
}

LOCAL_HELPER void
_async_cdt_listener(as_error* err, as_record* rec, void* udata,
		as_event_loop* event_loop)
{
	_async_listener(err, udata, event_loop, ASYNC_CDT);
}

LOCAL_HELPER struct async_data_s*
queue_pop_wait(queue_t* adata_q)
{
	struct async_data_s* adata;

	while (1) {
		adata = queue_pop(adata_q);
		if (adata == NULL) {
			#ifdef __aarch64__
			__asm__ __volatile__("yield");
			#else
			_mm_pause();
			#endif

			continue;
		}
		break;
	}
	return adata;
}



/******************************************************************************
 * CDT workload methods
 *****************************************************************************/

struct cdt_incr_ctx_s {
	as_operations* ops;
	const char* name;
	as_map_policy* policy;
};

LOCAL_HELPER bool
_cdt_incr_cb(const as_val* key, const as_val* value, void* udata)
{
	struct cdt_incr_ctx_s* ctx = (struct cdt_incr_ctx_s*) udata;
	as_val_reserve(key);
	as_val_reserve(value);
	as_operations_map_increment(ctx->ops, ctx->name, NULL, ctx->policy,
			(as_val*) key, (as_val*) value);
	return true;
}

LOCAL_HELPER uint32_t
_cdt_map_len(const struct bin_spec_s* bin_spec)
{
	if (bin_spec->type & BIN_SPEC_TYPE_CONST) {
		return as_map_size((as_map*) &bin_spec->const_map.val);
	}
	return bin_spec->map.length;
}

LOCAL_HELPER uint16_t
_cdt_count_write_ops(const stage_t* stage)
{
	const workload_t* w = &stage->workload;
	uint32_t n_bins = obj_spec_n_bins(&stage->obj_spec);
	uint32_t trim = w->cdt_cap != 0 ? 1 : 0;
	uint32_t n = 0;

	for (uint32_t i = 0; i < n_bins; i++) {
		const struct bin_spec_s* bin_spec = obj_spec_bin_spec(&stage->obj_spec, i);
		switch (bin_spec->type & BIN_SPEC_TYPE_MASK) {
			case BIN_SPEC_TYPE_LIST:
				n += 1 + trim;
				break;
			case BIN_SPEC_TYPE_MAP:
				n += (w->cdt_mode == CDT_MODE_INCR ? _cdt_map_len(bin_spec) : 1) +
					trim;
				break;
			default:
				n += 1;
				break;
		}
	}
	return (uint16_t) n;
}

LOCAL_HELPER void
_build_cdt_write_ops(tdata_t* tdata, const cdata_t* cdata, const stage_t* stage,
		as_operations* ops)
{
	const workload_t* w = &stage->workload;
	uint32_t n_bins = obj_spec_n_bins(&stage->obj_spec);
	int64_t cap = (int64_t) w->cdt_cap;

	for (uint32_t i = 0; i < n_bins; i++) {
		const struct bin_spec_s* bin_spec = tdata->cdt_bin_specs[i];
		const char* name = stage->bin_names[i];
		as_val* val = obj_spec_bin_spec_gen_val(bin_spec, tdata->random,
				cdata->compression_ratio);

		switch (bin_spec->type & BIN_SPEC_TYPE_MASK) {
			case BIN_SPEC_TYPE_LIST:
				as_operations_list_append_items(ops, name, NULL,
						&tdata->cdt_list_policy, (as_list*) val);
				if (cap != 0) {
					as_operations_list_remove_by_index_range(ops, name, NULL,
							-cap, (uint64_t) cap, (as_list_return_type)
							(AS_LIST_RETURN_NONE | AS_LIST_RETURN_INVERTED));
				}
				break;

			case BIN_SPEC_TYPE_MAP:
				if (w->cdt_mode == CDT_MODE_INCR) {
					struct cdt_incr_ctx_s ctx = { ops, name, &tdata->cdt_map_policy };
					as_map_foreach((as_map*) val, _cdt_incr_cb, &ctx);
					as_val_destroy(val);
					if (cap != 0) {
						as_operations_map_remove_by_rank_range(ops, name, NULL,
								-cap, (uint64_t) cap, (as_map_return_type)
								(AS_MAP_RETURN_NONE | AS_MAP_RETURN_INVERTED));
					}
				}
				else {
					as_operations_map_put_items(ops, name, NULL,
							&tdata->cdt_map_policy, (as_map*) val);
					if (cap != 0) {
						as_operations_map_remove_by_index_range(ops, name, NULL,
								-cap, (uint64_t) cap, (as_map_return_type)
								(AS_MAP_RETURN_NONE | AS_MAP_RETURN_INVERTED));
					}
				}
				break;

			default:
				as_operations_add_write(ops, name, (as_bin_value*) val);
				break;
		}
	}
	ops->ttl = (uint32_t) stage->ttl;
}

LOCAL_HELPER void
_build_cdt_read_ops(tdata_t* tdata, const stage_t* stage, as_operations* ops)
{
	const workload_t* w = &stage->workload;
	uint32_t n_bins = obj_spec_n_bins(&stage->obj_spec);
	int64_t k = (int64_t) w->cdt_read_k;

	for (uint32_t i = 0; i < n_bins; i++) {
		const struct bin_spec_s* bin_spec = tdata->cdt_bin_specs[i];
		const char* name = stage->bin_names[i];

		switch (bin_spec->type & BIN_SPEC_TYPE_MASK) {
			case BIN_SPEC_TYPE_LIST:
				as_operations_list_get_by_index_range(ops, name, NULL, -k,
						(uint64_t) k, AS_LIST_RETURN_VALUE);
				break;

			case BIN_SPEC_TYPE_MAP: {
				as_val* key = NULL;
				if (w->cdt_mode == CDT_MODE_KEY &&
						(bin_spec->type & BIN_SPEC_TYPE_CONST) == 0 &&
						bin_spec->map.n_entries != 0) {
					uint32_t r = as_random_next_uint32(tdata->random);
					uint32_t entry = (uint32_t) (((uint64_t) r *
								bin_spec->map.n_entries) >> 32);
					key = obj_spec_bin_spec_gen_val(
							&bin_spec->map.kv_pairs[entry].key, tdata->random, 1.f);
				}

				if (key != NULL) {
					as_operations_map_get_by_key(ops, name, NULL, key,
							AS_MAP_RETURN_VALUE);
				}
				else if (w->cdt_mode == CDT_MODE_INCR) {
					as_operations_map_get_by_rank_range(ops, name, NULL, -k,
							(uint64_t) k, AS_MAP_RETURN_KEY_VALUE);
				}
				else {
					as_operations_map_get_by_index_range(ops, name, NULL, -k,
							(uint64_t) k, AS_MAP_RETURN_KEY_VALUE);
				}
				break;
			}

			default:
				as_operations_add_read(ops, name);
				break;
		}
	}
}

LOCAL_HELPER int
_cdt_op_sync(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord, as_key* key,
		const as_operations* ops, bool is_write)
{
	as_record* rec = NULL;
	as_error err;

	uint64_t start = cf_getus();
	as_status status = aerospike_key_operate(&cdata->client, &err,
			&tdata->policies.operate, key, ops, is_write ? NULL : &rec);
	uint64_t end = cf_getus();

	if (status == AEROSPIKE_OK) {
		if (is_write) {
			_record_write(cdata, end - start);
		}
		else {
			_record_read(cdata, end - start);
		}
	}
	else if (!is_write && status == AEROSPIKE_ERR_RECORD_NOT_FOUND) {
		cdata->read_miss_count++;
	}
	else if (status == AEROSPIKE_ERR_TIMEOUT) {
		if (is_write) {
			cdata->write_timeout_count++;
		}
		else {
			cdata->read_timeout_count++;
		}
	}
	else {
		if (is_write) {
			cdata->write_error_count++;
		}
		else {
			cdata->read_error_count++;
		}

		if (cdata->debug) {
			blog_error("CDT %s error: ns=%s set=%s key=%" PRId64 " code=%d "
					"message=%s\n", is_write ? "write" : "read", cdata->namespace,
					cdata->set, key->value.integer.value, status, err.message);
		}
	}

	as_record_destroy(rec);
	throttle(tdata, coord);
	return status;
}

LOCAL_HELPER int
_cdt_op_async(as_key* key, const as_operations* ops,
		struct async_data_s* adata, tdata_t* tdata, cdata_t* cdata)
{
	as_status status;
	as_error err;

	adata->start_time = cf_getus();
	status = aerospike_key_operate_async(&cdata->client, &err,
			&tdata->policies.operate, key, ops, _async_cdt_listener, adata,
			adata->ev_loop, NULL);

	if (status != AEROSPIKE_OK) {
		_async_cdt_listener(&err, NULL, adata, adata->ev_loop);
	}

	return status;
}

LOCAL_HELPER void
random_cdt_op(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage, bool is_write)
{
	as_key key;
	uint64_t key_val = stage_gen_random_key(stage, tdata->random);
	_gen_key(key_val, &key, cdata);

	const as_operations* prebuilt = is_write ? tdata->cdt_write_ops :
		tdata->cdt_read_ops;

	if (prebuilt != NULL) {
		_cdt_op_sync(tdata, cdata, coord, &key, prebuilt, is_write);
	}
	else {
		as_operations ops;
		if (is_write) {
			as_operations_inita(&ops, tdata->cdt_n_write_ops);
			_build_cdt_write_ops(tdata, cdata, stage, &ops);
		}
		else {
			as_operations_inita(&ops, tdata->cdt_n_read_ops);
			_build_cdt_read_ops(tdata, stage, &ops);
		}
		_cdt_op_sync(tdata, cdata, coord, &key, &ops, is_write);
		as_operations_destroy(&ops);
	}

	as_key_destroy(&key);
}

LOCAL_HELPER void
random_cdt(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		const stage_t* stage)
{
	uint32_t read_pct = _pct_to_fp(stage->workload.read_pct);

	thr_coordinator_complete(coord);

	while (tdata->do_work) {
		uint32_t die = _random_fp(tdata->random);
		random_cdt_op(tdata, cdata, coord, stage, die >= read_pct);
	}
}

LOCAL_HELPER void
_random_cdt_op_async(tdata_t* tdata, cdata_t* cdata, const stage_t* stage,
		struct async_data_s* adata, bool is_write)
{
	uint64_t key_val = stage_gen_random_key(stage, tdata->random);
	_gen_key(key_val, &adata->key, cdata);
	adata->op = is_write ? write_op : read_op;

	const as_operations* prebuilt = is_write ? tdata->cdt_write_ops :
		tdata->cdt_read_ops;

	if (prebuilt != NULL) {
		_cdt_op_async(&adata->key, prebuilt, adata, tdata, cdata);
	}
	else {
		as_operations ops;
		if (is_write) {
			as_operations_inita(&ops, tdata->cdt_n_write_ops);
			_build_cdt_write_ops(tdata, cdata, stage, &ops);
		}
		else {
			as_operations_inita(&ops, tdata->cdt_n_read_ops);
			_build_cdt_read_ops(tdata, stage, &ops);
		}
		_cdt_op_async(&adata->key, &ops, adata, tdata, cdata);
		as_operations_destroy(&ops);
	}
}


/*
 * issues one command of the stage on adata, with tdata's records and random
 * generator: the dispatcher's own, or an event loop's copy. Returns false,
 * having issued nothing, once a linear stage has no keys left.
 */
LOCAL_HELPER bool
_async_issue(struct async_run_s* run, tdata_t* tdata,
		struct async_data_s* adata)
{
	cdata_t* cdata = run->cdata;
	const stage_t* stage = run->stage;

	adata->start_time = cf_getus();

	switch (stage->workload.type) {
		case WORKLOAD_TYPE_I:
		case WORKLOAD_TYPE_D: {
			bool deletes = stage->workload.type == WORKLOAD_TYPE_D;
			uint32_t batch_size = deletes ? stage->batch_delete_size :
				stage->batch_write_size;
			uint64_t step = batch_size <= 1 ? 1 : batch_size;
			uint64_t key_val = atomic_fetch_add(&run->next_key, step);

			if (key_val >= stage->key_end) {
				return false;
			}

			adata->op = deletes ? delete_op : write_op;

			if (batch_size <= 1) {
				_gen_key(key_val, &adata->key, cdata);
				if (deletes) {
					// don't destroy delete records
					_write_record_async(&adata->key, _gen_nil_record(tdata, stage),
							adata, tdata, cdata);
				}
				else {
					as_record* rec = _gen_record(key_val, cdata, tdata, stage);
					_write_record_async(&adata->key, rec, adata, tdata, cdata);
					_destroy_record(rec, stage);
				}
			}
			else {
				as_batch_records* batch = deletes ?
					_gen_batch_deletes_sequential_keys(cdata, tdata, stage,
							key_val) :
					_gen_batch_writes_sequential_keys(cdata, tdata, stage,
							key_val);
				_batch_write_record_async(batch, adata, tdata, cdata);
			}
			return true;
		}

		case WORKLOAD_TYPE_RU:
		case WORKLOAD_TYPE_RR:
		case WORKLOAD_TYPE_RUF:
		case WORKLOAD_TYPE_RUD: {
			// roll the die
			uint32_t die = _random_fp(tdata->random);

			if (die < run->read_pct) {
				random_read_async(tdata, cdata, NULL, stage, adata);
			}
			else if (die < run->write_pct) {
				random_write_async(tdata, cdata, NULL, stage, adata);
			}
			else if (stage->workload.type == WORKLOAD_TYPE_RUF) {
				random_udf_async(tdata, cdata, NULL, stage, adata);
			}
			else {
				random_delete_async(tdata, cdata, NULL, stage, adata);
			}
			return true;
		}

		case WORKLOAD_TYPE_CDT: {
			uint32_t die = _random_fp(tdata->random);
			_random_cdt_op_async(tdata, cdata, stage, adata,
					die >= run->read_pct);
			return true;
		}
	}
	return false;
}

/*
 * _async_issue(), marked on this thread as an issue, so that a failure before
 * sending, whose listener runs within it, returns the slot to the queue
 * rather than issuing again from inside the issue
 */
LOCAL_HELPER bool
_async_issue_guarded(struct async_run_s* run, tdata_t* tdata,
		struct async_data_s* adata)
{
	tl_issue_depth++;
	bool issued = _async_issue(run, tdata, adata);
	tl_issue_depth--;
	return issued;
}

/*
 * the task an event loop runs to issue the slots its completions freed, with
 * that loop's copy of tdata. A slot of a stage that is over, or of a linear
 * stage with no keys left, goes back on the queue.
 */
LOCAL_HELPER void
_async_issue_pending(as_event_loop* event_loop, void* udata)
{
	struct async_run_s* run = udata;
	struct async_pending_s* pending = &run->pending[event_loop->index];
	tdata_t* tdata = &run->loop_tdatas[event_loop->index];
	uint32_t n = pending->n;

	// an issue completes no command within itself but one that fails before
	// sending, whose slot goes on the queue, so none is added meanwhile
	pending->n = 0;
	pending->scheduled = false;

	for (uint32_t i = 0; i < n; i++) {
		struct async_data_s* adata = pending->slots[i];

		if (!run->tdata->do_work || !_async_issue_guarded(run, tdata, adata)) {
			queue_push(adata->adata_q, adata);
		}
	}
}

/*
 * a throttled stage: the dispatcher issues every command, and sleeps between
 * them
 */
LOCAL_HELPER void
_async_dispatch_throttled(struct async_run_s* run, thr_coord_t* coord)
{
	tdata_t* tdata = run->tdata;
	struct timespec wake_time;

	while (tdata->do_work) {
		struct async_data_s* adata = queue_pop_wait(run->adata_q);

		clock_gettime(COORD_CLOCK, &wake_time);
		uint64_t start_time = timespec_to_us(&wake_time);

		if (!_async_issue(run, tdata, adata)) {
			queue_push(run->adata_q, adata);
			break;
		}

		uint64_t pause_for =
			dyn_throttle_pause_for(&tdata->dyn_throttle, start_time);
		timespec_add_us(&wake_time, pause_for);
		thr_coordinator_sleep(coord, &wake_time);
	}
}

/*
 * an unthrottled stage: the dispatcher issues the first command of each slot,
 * and completions issue the rest. A slot comes back to the queue only when
 * its command failed before sending, which the dispatcher issues again, or
 * when the stage is over. So the dispatcher looks at the queue once a
 * millisecond, rather than spinning on it.
 */
LOCAL_HELPER void
_async_dispatch_from_completions(struct async_run_s* run)
{
	tdata_t* tdata = run->tdata;
	struct async_data_s* adata;
	const struct timespec tick = { 0, 1000000 };

	while (tdata->do_work) {
		while (tdata->do_work && (adata = queue_pop(run->adata_q)) != NULL) {
			if (!_async_issue_guarded(run, tdata, adata)) {
				// a linear stage with no keys left
				queue_push(run->adata_q, adata);
				return;
			}
		}
		nanosleep(&tick, NULL);
	}
}

/*
 * pops a slot that the stage's end returns, waiting politely: the commands in
 * flight complete within their timeouts
 */
LOCAL_HELPER struct async_data_s*
_async_pop_returned(queue_t* adata_q)
{
	const struct timespec tick = { 0, 50000 };
	struct async_data_s* adata;

	while ((adata = queue_pop(adata_q)) == NULL) {
		nanosleep(&tick, NULL);
	}
	return adata;
}

LOCAL_HELPER void
_init_loop_tdatas(struct async_run_s* run, uint32_t n_slots)
{
	tdata_t* tdata = run->tdata;
	cdata_t* cdata = run->cdata;

	run->n_loops = as_event_loop_size;
	run->loop_tdatas = (tdata_t*) cf_malloc(run->n_loops * sizeof(tdata_t));
	run->pending = (struct async_pending_s*) cf_calloc(run->n_loops,
			sizeof(struct async_pending_s));

	for (uint32_t i = 0; i < run->n_loops; i++) {
		tdata_t* t = &run->loop_tdatas[i];

		// shares the stage's records, policies and CDT operations, which
		// commands only read, but has its own random generator
		*t = *tdata;
		if (cdata->seed_set) {
			seed_as_random(&t->random_state, ~cdata->seed,
					cdata->transaction_worker_threads + i);
		}
		else {
			as_random_init(&t->random_state);
		}
		t->random = &t->random_state;

		run->pending[i].slots = (struct async_data_s**) cf_malloc(n_slots *
				sizeof(struct async_data_s*));
	}
}

LOCAL_HELPER void
_free_loop_tdatas(struct async_run_s* run)
{
	for (uint32_t i = 0; i < run->n_loops; i++) {
		cf_free(run->pending[i].slots);
	}
	cf_free(run->pending);
	cf_free(run->loop_tdatas);
}

LOCAL_HELPER void
_init_cdt_stage(const cdata_t* cdata, tdata_t* tdata, const stage_t* stage)
{
	const workload_t* w = &stage->workload;
	uint32_t n_bins = obj_spec_n_bins(&stage->obj_spec);

	tdata->cdt_bin_specs = (const struct bin_spec_s**) cf_malloc(n_bins *
			sizeof(struct bin_spec_s*));
	for (uint32_t i = 0; i < n_bins; i++) {
		tdata->cdt_bin_specs[i] = obj_spec_bin_spec(&stage->obj_spec, i);
	}

	as_list_policy_set(&tdata->cdt_list_policy, AS_LIST_UNORDERED,
			AS_LIST_WRITE_DEFAULT);
	as_map_policy_set(&tdata->cdt_map_policy,
			w->cdt_mode == CDT_MODE_INCR ? AS_MAP_KEY_VALUE_ORDERED :
			AS_MAP_KEY_ORDERED, AS_MAP_UPDATE);

	tdata->cdt_n_write_ops = _cdt_count_write_ops(stage);
	tdata->cdt_n_read_ops = (uint16_t) n_bins;
	tdata->cdt_read_ops = NULL;
	tdata->cdt_write_ops = NULL;

	if (workload_contains_reads(w) && w->cdt_mode != CDT_MODE_KEY) {
		tdata->cdt_read_ops = as_operations_new(tdata->cdt_n_read_ops);
		_build_cdt_read_ops(tdata, stage, tdata->cdt_read_ops);
	}
	if (workload_contains_writes(w) && !stage->random) {
		tdata->cdt_write_ops = as_operations_new(tdata->cdt_n_write_ops);
		_build_cdt_write_ops(tdata, cdata, stage, tdata->cdt_write_ops);
	}
}

LOCAL_HELPER void
_terminate_cdt_stage(tdata_t* tdata)
{
	if (tdata->cdt_read_ops != NULL) {
		as_operations_destroy(tdata->cdt_read_ops);
		tdata->cdt_read_ops = NULL;
	}
	if (tdata->cdt_write_ops != NULL) {
		as_operations_destroy(tdata->cdt_write_ops);
		tdata->cdt_write_ops = NULL;
	}
	cf_free(tdata->cdt_bin_specs);
	tdata->cdt_bin_specs = NULL;
}


/******************************************************************************
 * Main worker thread loop
 *****************************************************************************/

LOCAL_HELPER void
do_sync_workload(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		stage_t* stage)
{
	switch (stage->workload.type) {
		case WORKLOAD_TYPE_I:
			linear_writes(tdata, cdata, coord, stage);
			break;
		case WORKLOAD_TYPE_RU:
		case WORKLOAD_TYPE_RR:
			random_read_write(tdata, cdata, coord, stage);
			break;
		case WORKLOAD_TYPE_RUF:
			random_read_write_udf(tdata, cdata, coord, stage);
			break;
		case WORKLOAD_TYPE_D:
			linear_deletes(tdata, cdata, coord, stage);
			break;
		case WORKLOAD_TYPE_RUD:
			random_read_write_delete(tdata, cdata, coord, stage);
			break;
		case WORKLOAD_TYPE_CDT:
			random_cdt(tdata, cdata, coord, stage);
			break;
	}
}

LOCAL_HELPER void
do_async_workload(tdata_t* tdata, cdata_t* cdata, thr_coord_t* coord,
		stage_t* stage)
{
	struct async_data_s* adatas;
	uint32_t t_idx = tdata->t_idx;
	uint64_t n_adatas;
	queue_t adata_q;

	// thread 0 is designated to handle async calls, the rest can immediately
	// terminate
	if (t_idx != 0) {
		thr_coordinator_complete(coord);
		return;
	}

	struct async_run_s run = {
		.tdata = tdata,
		.cdata = cdata,
		.stage = stage,
		.adata_q = &adata_q,
		.from_completions = stage->tps == 0,
		.loop_tdatas = NULL,
		.n_loops = 0,
		.pending = NULL,
		.read_pct = _pct_to_fp(stage->workload.read_pct)
	};
	atomic_init(&run.next_key, stage->key_start);

	// the write share is cumulative after the read share. RU and RR write
	// every command that doesn't read.
	if (stage->workload.type == WORKLOAD_TYPE_RU ||
			stage->workload.type == WORKLOAD_TYPE_RR) {
		run.write_pct = UINT32_MAX;
	}
	else {
		run.write_pct = run.read_pct + _pct_to_fp(stage->workload.write_pct);
	}

	n_adatas = cdata->async_max_commands;
	if (run.from_completions) {
		_init_loop_tdatas(&run, (uint32_t) n_adatas);
	}

	adatas =
		(struct async_data_s*) cf_malloc(n_adatas * sizeof(struct async_data_s));

	queue_init(&adata_q, n_adatas);
	for (uint32_t i = 0; i < n_adatas; i++) {
		struct async_data_s* adata = &adatas[i];

		adata->cdata = cdata;
		adata->stage = stage;
		adata->run = &run;
		adata->adata_q = &adata_q;
		adata->ev_loop = NULL;

		queue_push(&adata_q, adata);
	}

	// a random stage has no target number of commands, so it is always ready
	// to be reaped, and tells coord so now. A linear stage tells it once its
	// commands have completed, below.
	bool linear = stage->workload.type == WORKLOAD_TYPE_I ||
		stage->workload.type == WORKLOAD_TYPE_D;
	if (!linear) {
		thr_coordinator_complete(coord);
	}

	if (run.from_completions) {
		_async_dispatch_from_completions(&run);
	}
	else {
		_async_dispatch_throttled(&run, coord);
	}

	// wait for all the async calls to finish
	for (uint32_t i = 0; i < n_adatas; i++) {
		_async_pop_returned(&adata_q);
	}
	queue_free(&adata_q);
	if (run.from_completions) {
		_free_loop_tdatas(&run);
	}

	// a linear stage is done only after every command it issued has completed.
	// The stage's last stats line prints as soon as coord learns the stage is
	// done, so a command still in flight then would go uncounted.
	if (stage->workload.type == WORKLOAD_TYPE_I ||
			stage->workload.type == WORKLOAD_TYPE_D) {
		thr_coordinator_complete(coord);
	}

	// free the async_data structs
	cf_free(adatas);
}

LOCAL_HELPER void
_set_stage_policies(tdata_t* tdata, stage_t* stage)
{
	if (stage->workload.type == WORKLOAD_TYPE_RR) {
		tdata->policies.write.exists = AS_POLICY_EXISTS_CREATE_OR_REPLACE;
		tdata->policies.operate.exists = AS_POLICY_EXISTS_CREATE_OR_REPLACE;
		tdata->policies.batch_write.exists = AS_POLICY_EXISTS_CREATE_OR_REPLACE;
	}
	else {
		tdata->policies.write.exists = AS_POLICY_EXISTS_IGNORE;
		tdata->policies.operate.exists = AS_POLICY_EXISTS_IGNORE;
		tdata->policies.batch_write.exists = AS_POLICY_EXISTS_IGNORE;
	}

	tdata->policies.apply.ttl = stage->ttl;
}

LOCAL_HELPER void
init_stage(const cdata_t* cdata, tdata_t* tdata, stage_t* stage)
{
	_set_stage_policies(tdata, stage);

	if (stage->tps == 0) {
		// tps = 0 means no throttling
		dyn_throttle_init(&tdata->dyn_throttle, 0);
	}
	else {
		// dyn_throttle uses a target delay between consecutive events, so
		// calculate the target delay given the requested transactions per
		// second and the number of concurrent transactions (i.e. num threads)
		uint32_t n_threads = stage->async ? 1 :
			cdata->transaction_worker_threads;
		dyn_throttle_init(&tdata->dyn_throttle,
				(1000000.f * n_threads) / stage->tps);
	}

	if (stage->workload.type == WORKLOAD_TYPE_CDT) {
		_init_cdt_stage(cdata, tdata, stage);
	}
	else if (!stage->random) {

		if (workload_contains_writes(&stage->workload)) {
			if (stage->workload.write_all_pct != 0) {
				uint32_t n_bins = obj_spec_n_bins(&stage->obj_spec);
				as_record_init(&tdata->fixed_full_record, n_bins);
				obj_spec_populate_bins_named(&stage->obj_spec,
						&tdata->fixed_full_record, tdata->random,
						(const as_bin_name*) stage->bin_names, NULL, 0,
						cdata->compression_ratio, NULL);

				tdata->fixed_full_record.ttl = stage->ttl;
			}
			if (stage->workload.write_all_pct != 100) {
				uint32_t n_bins = stage->n_write_bins;

				as_record_init(&tdata->fixed_partial_record, n_bins);
				obj_spec_populate_bins_named(&stage->obj_spec,
						&tdata->fixed_partial_record, tdata->random,
						(const as_bin_name*) stage->bin_names, stage->write_bins,
						n_bins, cdata->compression_ratio, NULL);

				tdata->fixed_partial_record.ttl = stage->ttl;
			}
		}

		if (workload_contains_udfs(&stage->workload)) {
			as_val* val = obj_spec_gen_value(&stage->udf_fn_args,
					tdata->random, NULL, 0);
			tdata->fixed_udf_fn_args = as_list_fromval(val);
		}
	}

	if (workload_contains_deletes(&stage->workload) &&
			!_deletes_records(stage)) {
		// a DB stage with --write-bins sets write_all_pct to 0 and write_bins
		assert(stage->write_bins != NULL);
		as_record_init(&tdata->fixed_delete_record, stage->n_write_bins);

		FOR_EACH_WRITE_BIN(stage->write_bins, stage->n_write_bins,
				&stage->obj_spec, iter, idx, __bin_spec) {

			as_record_set_nil(&tdata->fixed_delete_record,
					stage->bin_names[idx]);
		}
		END_FOR_EACH_WRITE_BIN(stage->write_bins, stage->n_write_bins,
				iter, idx);
	}
}

LOCAL_HELPER void
terminate_stage(const cdata_t* cdata, tdata_t* tdata, stage_t* stage)
{
	dyn_throttle_free(&tdata->dyn_throttle);

	if (stage->workload.type == WORKLOAD_TYPE_CDT) {
		_terminate_cdt_stage(tdata);
	}
	else if (!stage->random) {
		// the same conditions as init_stage's, which leaves the records of a
		// stage without writes uninitialized
		if (workload_contains_writes(&stage->workload)) {
			if (stage->workload.write_all_pct != 0) {
				as_record_destroy(&tdata->fixed_full_record);
			}
			if (stage->workload.write_all_pct != 100) {
				as_record_destroy(&tdata->fixed_partial_record);
			}
		}

		if (workload_contains_udfs(&stage->workload)) {
			as_val_destroy((as_val*) tdata->fixed_udf_fn_args);
		}
	}

	if (workload_contains_deletes(&stage->workload) &&
			!_deletes_records(stage)) {
		as_record_destroy(&tdata->fixed_delete_record);
	}
}

