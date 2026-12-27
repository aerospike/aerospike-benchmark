// Copyright 2021 Aerospike
// SPDX-License-Identifier: Apache-2.0

#include <inttypes.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#include <check.h>

#include <coordinator.h>

#include "main.h"


#define TEST_SUITE_NAME "thread coordinator"

#ifdef __APPLE__

typedef void (*sighandler_t)(int);

#endif /* __APPLE__ */

/*
 * forward declare all local functions from coordinator (which aren't visible
 * from the header file)
 */
extern int _has_not_happened(const struct timespec* time);
extern int _sleep_for(uint64_t n_secs);
extern void _halt_threads(thr_coord_t* coord,
		tdata_t** tdatas, uint32_t n_threads);
extern void _terminate_threads(thr_coord_t* coord,
		tdata_t** tdatas, uint32_t n_threads);
extern void _release_threads(thr_coord_t* coord,
		tdata_t** tdatas, uint32_t n_threads);
extern void _finish_req_duration(thr_coord_t* coord);
extern void clear_cdata_counts(cdata_t* cdata);
extern uint64_t _keys_past_range(uint64_t n_keys, uint32_t batch_size,
		uint32_t n_threads, bool async);

// from transaction.c, which divides a linear stage's keys between its threads
extern void _calculate_subrange(uint64_t key_start, uint64_t key_end,
		uint32_t t_idx, uint32_t n_threads, uint64_t* t_start, uint64_t* t_end);


/*
 * fixtures to use to silence stderr
 */
static void 
silence_stderr_setup(void) 
{
	// redirect stdout and stderr to /dev/null
	freopen("/dev/null", "w", stdout);
	freopen("/dev/null", "w", stderr);
}

static void
silence_stderr_teardown(void)
{
}


#define SLEEP_FOR_TEST(n_secs) \
	do { \
		struct timespec before, after; \
		clock_gettime(CLOCK_MONOTONIC, &before); \
		ck_assert_int_eq(_sleep_for((n_secs)), 0); \
		clock_gettime(CLOCK_MONOTONIC, &after); \
		ck_assert_int_gt((after.tv_sec - before.tv_sec) * 1000000000LU + (after.tv_nsec - before.tv_nsec), (n_secs) * 1000000000LU); \
	} while (0)


static void
sigusr1_handle(int signum)
{
	// do nothing
	(void) signum;
}


START_TEST(test_sleep_for_simple)
{
	SLEEP_FOR_TEST(1);
}
END_TEST


START_TEST(test_sleep_for_longer)
{
	SLEEP_FOR_TEST(10);
}
END_TEST


/*
 * with signal interrupts, the sleep should still last the specified duration
 */
START_TEST(test_sleep_for_signal_interrupts)
{
	pid_t pid;
	if ((pid = fork()) == 0) {
		// set the fork status of libtest to true so the assertions will call
		// exit(1) instead of jumping to the exit handler on failure
		set_fork_status(CK_FORK);

		sighandler_t prev_sig_handle = signal(SIGUSR1, sigusr1_handle);
		ck_assert_ptr_ne(prev_sig_handle, SIG_ERR);

		SLEEP_FOR_TEST(2);

		// return with exit code 0
		exit(0);
	}
	else {
		// raise some signals
		for (int i = 0; i < 1000; i++) {
			usleep(500);
			kill(pid, SIGUSR1);
		}

		int status;
		ck_assert_int_eq(waitpid(pid, &status, 0), pid);
		ck_assert_msg(WIFEXITED(status) && (WEXITSTATUS(status) == 0),
				"The sleep did not last the specified duration");
	}
}
END_TEST


/*
 * TOOLS-4613: the warning for keys written or deleted past --keys counts the
 * keys that the workers' loops in transaction.c overrun by
 */
START_TEST(test_keys_past_range_examples)
{
	// batches of 1 never overrun, whatever the thread count
	ck_assert_uint_eq(_keys_past_range(1000, 1, 16, false), 0);
	ck_assert_uint_eq(_keys_past_range(1000, 1, 1, true), 0);
	// 16 threads share 20 keys, the last thread has keys 18 and 19, and a
	// batch of 10 writes 18 to 27
	ck_assert_uint_eq(_keys_past_range(20, 10, 16, false), 8);
	// the same keys in batches of 2: every share is 1 or 2 keys, and the last
	// is 2, so nothing runs past, and there's no warning
	ck_assert_uint_eq(_keys_past_range(20, 2, 16, false), 0);
	// 1000 keys in 16 shares of 62 or 63, the last 63, which batches of 7
	// fill exactly, so there's no warning
	ck_assert_uint_eq(_keys_past_range(1000, 7, 16, false), 0);
	ck_assert_uint_eq(_keys_past_range(1000, 8, 16, false), 1);
	// async, one thread works through all the keys
	ck_assert_uint_eq(_keys_past_range(20, 10, 16, true), 0);
	ck_assert_uint_eq(_keys_past_range(25, 10, 16, true), 5);
	ck_assert_uint_eq(_keys_past_range(0, 10, 16, false), 0);
}
END_TEST


/*
 * A model of the linear write and delete loops in transaction.c, over the real
 * _calculate_subrange(): the keys past key_end they touch. Each thread works
 * through its share in steps of the batch size while it is short of its
 * share's end. test_linear.py and test_delete.py check the real loops against
 * a server.
 */
static uint64_t
_run_keys_past_range(uint64_t key_start, uint64_t n_keys, uint32_t batch_size,
		uint32_t n_threads, bool async)
{
	uint64_t key_end = key_start + n_keys;
	uint64_t step = batch_size <= 1 ? 1 : batch_size;
	uint32_t threads = async ? 1 : n_threads;
	uint64_t past = key_end;

	for (uint32_t t = 0; t < threads; t++) {
		uint64_t start = key_start;
		uint64_t end = key_end;

		if (!async) {
			_calculate_subrange(key_start, key_end, t, threads, &start, &end);
		}

		for (uint64_t key = start; key < end; key += step) {
			if (key + step > past) {
				past = key + step;
			}
		}
	}
	return past - key_end;
}

START_TEST(test_keys_past_range_matches_workers)
{
	for (uint64_t key_start = 0; key_start <= 1000; key_start += 1000) {
		for (uint64_t n_keys = 0; n_keys <= 200; n_keys++) {
			for (uint32_t batch = 1; batch <= 12; batch++) {
				for (uint32_t threads = 1; threads <= 20; threads++) {
					for (int async = 0; async <= 1; async++) {
						uint64_t want = _run_keys_past_range(key_start, n_keys,
								batch, threads, async);
						uint64_t got = _keys_past_range(n_keys, batch, threads,
								async);
						ck_assert_msg(got == want, "keys=%" PRIu64 " batch=%u "
								"threads=%u async=%d: %" PRIu64 " past the range, "
								"expected %" PRIu64, n_keys, batch, threads, async,
								got, want);
					}
				}
			}
		}
	}
}
END_TEST


Suite* coordinator_suite(void)
{
	Suite* s;
	TCase* tc_core;

	s = suite_create("Thread Coordinator");

	tc_core = tcase_create("Core");
	tcase_set_timeout(tc_core, 100);
	tcase_add_checked_fixture(tc_core, silence_stderr_setup,
			silence_stderr_teardown);
	tcase_add_test(tc_core, test_sleep_for_simple);
	tcase_add_test(tc_core, test_sleep_for_longer);
	tcase_add_test(tc_core, test_sleep_for_signal_interrupts);
	tcase_add_test(tc_core, test_keys_past_range_examples);
	tcase_add_test(tc_core, test_keys_past_range_matches_workers);
	suite_add_tcase(s, tc_core);

	return s;
}

