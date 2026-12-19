/*******************************************************************************
 * Copyright 2008-2018 by Aerospike.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 ******************************************************************************/
#pragma once

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include "aerospike/as_record.h"
#include "aerospike/as_log.h"
#include "aerospike/as_random.h"
#include "aerospike/as_vector.h"
#include <citrusleaf/alloc.h>

#include <hdr_histogram/hdr_histogram.h>


#ifdef _TEST

// when testing, make all functions global symbols
#define LOCAL_HELPER

#else

// normally local helper functions should be local symbols
#define LOCAL_HELPER static

#endif /* _TEST */


#define _STR(x) #x
#define STR(x) _STR(x)

#define STATIC_ASSERT(expr) \
	extern void static_assert_ ## __LINE__(int STATIC_ASSERTION_FAILED[(expr)?1:-1])

typedef uint64_t ptr_int_t;

#define as_assert(expr) \
	do { \
		if (UNLIKELY(!(expr))) { \
			fprintf(stderr, __FILE__ ":" STR(__LINE__) " assertion failed: " \
					"%s\n", STR(expr)); \
			abort(); \
		} \
	} while(0)


#ifndef MIN
#define MIN(a, b) ((a) > (b) ? (b) : (a))
#endif

#ifndef MAX
#define MAX(a, b) ((a) < (b) ? (b) : (a))
#endif

#define LIKELY(expr) __builtin_expect((expr), 1)
#define UNLIKELY(expr) __builtin_expect((expr), 0)

/*
 * safe printing to a fixed-size buffer; on truncation the cursor stops on the
 * terminating NUL so later writes never overrun the buffer
 */
#define sprint(out_str, str_size, ...) \
	do { \
		if ((str_size) > 0) { \
			size_t __w = snprintf(*(out_str), str_size, __VA_ARGS__); \
			if (__w < (str_size)) { \
				*(out_str) += __w; \
				(str_size) -= __w; \
			} \
			else { \
				*(out_str) += (str_size) - 1; \
				(str_size) = 1; \
			} \
		} \
	} while (0)

/*
 * returns a if a is positive or 0 if a is negative
 */
static inline uint64_t ramp(uint64_t a)
{
	return (~(((int64_t) a) >> 63)) & a;
}


static inline uint64_t timespec_to_us(const struct timespec* ts)
{
	return (ts->tv_sec * 1000000LU) + (ts->tv_nsec / 1000);
}

static inline void timespec_add_us(struct timespec* ts, uint64_t us)
{
	uint64_t nsec = ts->tv_nsec;
	nsec += us * 1000;
	ts->tv_sec += nsec / 1000000000LU;
	ts->tv_nsec = nsec % 1000000000LU;
}


/*
 * returns the length of the given number were it to be printed in decimal
 */
int dec_display_len(size_t number);


void blog_detailv(as_log_level level, const char* fmt, va_list ap);
void blog_detail(as_log_level level, const char* fmt, ...);

#define blog_info(_fmt, ...) { blog_detail(AS_LOG_LEVEL_INFO, _fmt, ##__VA_ARGS__); }
#define blog_warn(_fmt, ...) { blog_detail(AS_LOG_LEVEL_WARN, _fmt, ##__VA_ARGS__); }
#define blog_error(_fmt, ...) { blog_detail(AS_LOG_LEVEL_ERROR, _fmt, ##__VA_ARGS__); }

static inline const char*
boolstring(bool val)
{
	if (val) {
		return "true";
	}
	else {
		return "false";
	}
}


#ifdef __APPLE__

char* strchrnul(const char* s, int c_in);

void* memrchr(const void* s, int c, size_t n);

#endif /* __linux__ */


#define UTC_STR_LEN 72
const char* utc_time_str(time_t t);

static inline uint64_t
splitmix64(uint64_t* state)
{
	uint64_t z = (*state += 0x9E3779B97F4A7C15LU);
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9LU;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBLU;
	return z ^ (z >> 31);
}

static inline void
seed_as_random(as_random* random, uint64_t seed, uint64_t salt)
{
	uint64_t x = seed ^ (salt * 0xD1B54A32D192ED03LU);
	random->seed0 = splitmix64(&x);
	random->seed1 = splitmix64(&x);
	if (UNLIKELY((random->seed0 | random->seed1) == 0)) {
		random->seed1 = 1;
	}
	random->initialized = true;
}

/*
 * generate a random number within the range [0, max)
 */
uint32_t gen_rand_range(as_random*, uint32_t max);

/*
 * same as gen_rand_range, but for 64-bit numbers
 */
uint64_t gen_rand_range_64(as_random*, uint64_t max);

/*
 * given the length of the bin base name in characters and the number of bins,
 * determines whether any key will be too large to fit in an as_bin_name buffer
 */
bool bin_name_too_large(size_t name_len, uint32_t n_bins);

/*
 * given the base name of bins (bin_name) and the bin number (starting from 1),
 * populate name buf with the name of that bin
 *
 * bin name format:
 * 	1: <bin_name>
 * 	2: <bin_name>_2
 * 	3: <bin_name>_3
 * 	...
 */
void gen_bin_name(as_bin_name name_buf, const char* bin_name, uint32_t bin_num);

/*
 * the longest TLS key file password the C client passes to OpenSSL
 * (PEM_BUFSIZE)
 */
#define TLS_KEYFILE_PASSWORD_MAX_LEN 1024

/*
 * the whitespace password_trim removes, ASCII only since isspace() depends on
 * the locale
 */
#define PASSWORD_WHITESPACE " \t\n\v\f\r"

/*
 * the largest Secret Agent CA file read, well above any CA bundle
 */
#define SA_CA_FILE_MAX_SIZE (1024 * 1024)

/*
 * where to find the Aerospike Secret Agent for secrets: passwords. cafile_opt
 * names the option cafile came from, for messages
 */
typedef struct sa_args_s {
	char* host;
	char* port;
	int timeout_ms;
	char* cafile;
	const char* cafile_opt;
} sa_args_t;

/*
 * resolves the value given to a password option (named by option, which is
 * only used in error messages) into the password itself
 *
 * env:<NAME>       the value of the <NAME> environment variable
 * env-b64:<NAME>   the base64-decoded value of the <NAME> environment variable
 * b64:<VALUE>      the base64-decoded <VALUE>
 * file:<PATH>      the contents of <PATH>, minus one trailing line ending, or
 *                  if first_line is true, everything before the first \r or \n
 *                  (how --tls-keyfile-password has always read its file)
 * secrets:<PATH>   the secret at secrets:<PATH>, fetched from the Secret Agent
 *                  described by sa, which may be NULL only when no value uses
 *                  secrets:
 * anything else    the value itself
 *
 * the value is used as given. A --tls-keyfile-password value, whether given on
 * the command line, typed or piped, has surrounding whitespace trimmed by the
 * caller first; a --password value from the command line is never trimmed.
 * What a source reads loses only the line endings described above.
 *
 * a missing variable name or path, an unset or empty variable, an unreadable
 * file, invalid base64, a failed Secret Agent request, a NUL byte or an empty
 * result is an error, and so is a password longer than max_len bytes. A file:
 * source reads at most max_len + 3 bytes. A secrets: source checks sa's CA
 * file, if any, before contacting the agent. Error messages never contain the
 * password.
 *
 * returns true on success, false on failure. On success, *ptr must be freed
 * with password_free by the caller at some point. Every buffer the password
 * passed through on the way is wiped before it is freed, by asbench or, for a
 * secrets: source, by the Secret Agent client (TOOLS-4799), except OpenSSL's
 * decrypted copy of the agent's reply with OpenSSL 1.1.1 (EL 8).
 */
bool read_password(const sa_args_t* sa, const char* option, const char* value,
		size_t max_len, bool first_line, char** ptr);

bool password_has_source(const char* value);

/*
 * overwrites size bytes at buf with zeros, in a way the compiler can't leave
 * out as a dead store
 */
void password_wipe(void* buf, size_t size);

/*
 * wipes the password pw, then frees it. NULL is allowed
 */
void password_free(char* pw);

bool password_len_ok(const char* option, const char* pw, size_t max_len);

/*
 * removes surrounding PASSWORD_WHITESPACE from s in place, returning a pointer
 * to its first kept byte
 */
char* password_trim(char* s);

/*
 * reads one line of a password piped on stdin into buf, which must hold
 * max_len + 4 bytes, one byte at a time and at most max_len + 3 bytes, so the
 * rest of stdin stays unread. A line that fills that bound is complete only if
 * the input or the line ends right after it; otherwise it was cut off and is
 * returned as read, so the caller's max_len check rejects it. Any other line
 * is returned trimmed. EOF with nothing read returns "". A NUL byte is an
 * error, reported for option, and returns NULL
 */
char* read_piped_password(const char* option, char* buf, size_t max_len);

/*
 * reads a password typed at a terminal on stdin like read_piped_password,
 * after writing prompt to stderr, with echo turned off. A line that is not cut
 * off is trimmed only if trim is set, and otherwise loses just its trailing
 * newline. A signal that arrives meanwhile restores the terminal first and is
 * then raised again, returning NULL if it does not end the process
 */
char* read_typed_password(const char* option, const char* prompt, char* buf,
		size_t max_len, bool trim);

/*
 * parses a literal string, which must be surrounded by double quotes,
 * returning the parsed string (or NULL on error). If endptr is not null, then
 * it will point to the character past the last character parsed
 */
char* parse_string_literal(const char* restrict str,
		const char** restrict endptr);

void print_hdr_percentiles(struct hdr_histogram* h, const char* name,
		uint64_t elapsed_s, as_vector* percentiles, FILE *out_file);

