/*
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin St, Fifth Floor, Boston,
 * MA 02110-1301, USA.
 */

#include <check.h>
#include <getopt.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <aerospike/as_config.h>

#include "benchmark.h"
#include "benchmark_tests.h"

#define TEST_SUITE_NAME "Circuit breaker"

// --max-error-rate and --error-rate-window set the C client's circuit
// breaker. The client resets a max_error_rate/error_rate_window ratio outside
// 1..100 to 100/1 with a warning, so asbench refuses one before connecting.

extern int set_args(int argc, char * const* argv, args_t* args);
extern void _load_defaults(args_t* args);
extern void _free_args(args_t* args);


static char out_buf[1024];
static int saved_stderr;
static FILE* captured;


static void
capture_start(void)
{
	fflush(stderr);
	saved_stderr = dup(STDERR_FILENO);
	captured = tmpfile();
	ck_assert_ptr_ne(captured, NULL);
	dup2(fileno(captured), STDERR_FILENO);
}

static void
capture_end(void)
{
	fflush(stderr);
	dup2(saved_stderr, STDERR_FILENO);
	close(saved_stderr);

	rewind(captured);
	size_t n = fread(out_buf, 1, sizeof(out_buf) - 1, captured);
	out_buf[n] = '\0';
	fclose(captured);
}

/*
 * Parses asbench's command line with --max-error-rate rate and
 * --error-rate-window window, leaving out each one that is NULL.
 */
static int
parse(args_t* args, const char* rate, const char* window)
{
	char* argv[5] = { "asbench" };
	int argc = 1;

	if (rate != NULL) {
		argv[argc++] = "--max-error-rate";
		argv[argc++] = (char*) rate;
	}

	if (window != NULL) {
		argv[argc++] = "--error-rate-window";
		argv[argc++] = (char*) window;
	}

	optind = 0;
	_load_defaults(args);
	capture_start();
	int rv = set_args(argc, argv, args);
	capture_end();
	return rv;
}

/*
 * Whether the C client keeps this circuit breaker, rather than resetting it.
 */
static bool
client_keeps(int rate, int window)
{
	as_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.max_error_rate = (uint32_t) rate;
	cfg.error_rate_window = (uint32_t) window;
	as_config_massage_error_rate(&cfg);
	return cfg.max_error_rate == (uint32_t) rate &&
		cfg.error_rate_window == (uint32_t) window;
}


// NULL in a case table means the option is left out
static const char*
arg_or_unset(const char* arg)
{
	return arg != NULL ? arg : "(unset)";
}

START_TEST(defaults_are_the_clients)
{
	args_t args;
	as_config cfg;

	ck_assert_int_eq(parse(&args, NULL, NULL), 0);
	ck_assert_str_eq(out_buf, "");

	as_config_init(&cfg);
	ck_assert_int_eq(args.max_error_rate, cfg.max_error_rate);
	ck_assert_int_eq(args.error_rate_window, cfg.error_rate_window);
	ck_assert_int_eq(args.max_error_rate, 100);
	ck_assert_int_eq(args.error_rate_window, 1);
	ck_assert(client_keeps(args.max_error_rate, args.error_rate_window));
	_free_args(&args);
}
END_TEST

START_TEST(ratio_from_1_to_100_accepted)
{
	const char* cases[][2] = {
		{ "1", "1" },
		{ "100", "1" },
		{ "50", NULL },
		{ NULL, "100" },
		{ "5", "5" },
		{ "500", "5" },
		{ "250", "10" },
		{ "2147483647", "2147483647" },
		{ "2147483647", "21474837" },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		args_t args;
		int rv = parse(&args, cases[i][0], cases[i][1]);

		ck_assert_msg(rv == 0, "%s/%s: set_args returned %d: %s",
				arg_or_unset(cases[i][0]), arg_or_unset(cases[i][1]), rv,
				out_buf);
		ck_assert_str_eq(out_buf, "");
		ck_assert_msg(client_keeps(args.max_error_rate,
					args.error_rate_window), "client resets %d/%d",
				args.max_error_rate, args.error_rate_window);
		_free_args(&args);
	}
}
END_TEST

START_TEST(ratio_outside_1_to_100_refused)
{
	const char* cases[][3] = {
		// Guards --max-error-rate 0, which scripts written for "no limit" still pass.
		{ "0", NULL, "--max-error-rate: 0 is not between 1 and 100 "
			"(1 to 100 times --error-rate-window 1)\n" },
		{ "101", NULL, "--max-error-rate: 101 is not between 1 and 100 "
			"(1 to 100 times --error-rate-window 1)\n" },
		{ "4", "5", "--max-error-rate: 4 is not between 5 and 500 "
			"(1 to 100 times --error-rate-window 5)\n" },
		{ "501", "5", "--max-error-rate: 501 is not between 5 and 500 "
			"(1 to 100 times --error-rate-window 5)\n" },
		// A window alone is checked against the default max error rate.
		{ NULL, "101", "--max-error-rate: 100 is not between 101 and 10100 "
			"(1 to 100 times --error-rate-window 101)\n" },
		// window * 100 doesn't fit in an int.
		{ "21474836", "2147483647", "--max-error-rate: 21474836 is not "
			"between 2147483647 and 214748364700 (1 to 100 times "
			"--error-rate-window 2147483647)\n" },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		args_t args;
		int rv = parse(&args, cases[i][0], cases[i][1]);

		ck_assert_msg(rv != 0, "%s/%s: set_args accepted it",
				arg_or_unset(cases[i][0]), arg_or_unset(cases[i][1]));
		ck_assert_str_eq(out_buf, cases[i][2]);
		ck_assert_msg(!client_keeps(args.max_error_rate,
					args.error_rate_window), "client keeps %d/%d",
				args.max_error_rate, args.error_rate_window);
		_free_args(&args);
	}
}
END_TEST

START_TEST(bad_values_refused)
{
#define EXPECTED ", expected an integer from 1 to 2147483647\n"
	const char* cases[][3] = {
		{ "abc", NULL, "--max-error-rate: invalid value \"abc\"" EXPECTED },
		{ "", NULL, "--max-error-rate: invalid value \"\"" EXPECTED },
		{ "-1", NULL, "--max-error-rate: invalid value \"-1\"" EXPECTED },
		{ "10x", NULL, "--max-error-rate: invalid value \"10x\"" EXPECTED },
		{ " 10", NULL, "--max-error-rate: invalid value \" 10\"" EXPECTED },
		{ "2147483648", NULL, "--max-error-rate: invalid value \"2147483648\""
			EXPECTED },
		{ NULL, "0", "--error-rate-window: invalid value \"0\"" EXPECTED },
		{ NULL, "-1", "--error-rate-window: invalid value \"-1\"" EXPECTED },
		{ NULL, "abc", "--error-rate-window: invalid value \"abc\"" EXPECTED },
		{ NULL, "1.5", "--error-rate-window: invalid value \"1.5\"" EXPECTED },
		{ NULL, "2147483648", "--error-rate-window: invalid value "
			"\"2147483648\"" EXPECTED },
	};
#undef EXPECTED

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		args_t args;
		int rv = parse(&args, cases[i][0], cases[i][1]);

		ck_assert_msg(rv != 0, "%s/%s: set_args accepted it",
				arg_or_unset(cases[i][0]), arg_or_unset(cases[i][1]));
		ck_assert_str_eq(out_buf, cases[i][2]);
		_free_args(&args);
	}
}
END_TEST


Suite*
circuit_breaker_suite(void)
{
	Suite* s;
	TCase* tc_core;

	s = suite_create(TEST_SUITE_NAME);

	tc_core = tcase_create("Core");
	tcase_add_test(tc_core, defaults_are_the_clients);
	tcase_add_test(tc_core, ratio_from_1_to_100_accepted);
	tcase_add_test(tc_core, ratio_outside_1_to_100_refused);
	tcase_add_test(tc_core, bad_values_refused);
	suite_add_tcase(s, tc_core);

	return s;
}
