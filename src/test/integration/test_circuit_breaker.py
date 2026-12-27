# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import pytest

import lib

# --max-error-rate and --error-rate-window set the C client's circuit breaker.
# From C client 7.1.0 the client resets a max_error_rate/error_rate_window
# ratio outside 1..100 to 100/1 and logs this warning. asbench refuses such a
# ratio, so the warning never appears.
WARNING = "Invalid circuit breaker"
RUN = ["--duration", "0", "--workload", "RU"]


def circuit_breaker(out):
	"""
	The max error rate and error rate window asbench printed before it ran.
	"""
	rate = window = None
	for line in out.splitlines():
		if line.startswith("max error rate:"):
			rate = int(line.split(":")[1])
		elif line.startswith("error rate window:"):
			window = int(line.split(":")[1])
	return rate, window


def test_default_run_has_no_warning():
	rc, out = lib.run_benchmark_output(RUN)
	assert rc == 0, out
	assert WARNING not in out
	assert circuit_breaker(out) == (100, 1)


@pytest.mark.parametrize("rate, window", [(1, 1), (100, 1), (5, 5), (500, 5)])
def test_valid_ratio_runs_as_printed(rate, window):
	rc, out = lib.run_benchmark_output(RUN + ["--max-error-rate", str(rate),
		"--error-rate-window", str(window)])
	assert rc == 0, out
	assert WARNING not in out
	assert circuit_breaker(out) == (rate, window)


REFUSED = [
	(["--max-error-rate", "0"], "--max-error-rate: 0 is not between 1 and "
		"100 (1 to 100 times --error-rate-window 1)"),
	(["--max-error-rate", "101"], "--max-error-rate: 101 is not between 1 and "
		"100 (1 to 100 times --error-rate-window 1)"),
	(["--max-error-rate", "4", "--error-rate-window", "5"], "--max-error-rate: "
		"4 is not between 5 and 500 (1 to 100 times --error-rate-window 5)"),
	(["--error-rate-window", "101"], "--max-error-rate: 100 is not between "
		"101 and 10100 (1 to 100 times --error-rate-window 101)"),
	(["--error-rate-window", "0"], "--error-rate-window: invalid value \"0\", "
		"expected an integer from 1 to 2147483647"),
	(["--max-error-rate", "x"], "--max-error-rate: invalid value \"x\", "
		"expected an integer from 1 to 2147483647"),
]


@pytest.mark.parametrize("args, message", REFUSED,
		ids=[" ".join(args) for args, _ in REFUSED])
def test_invalid_ratio_refused_before_connecting(args, message):
	rc, out = lib.run_benchmark_output(RUN + args)
	assert rc != 0, out
	assert message + "\n" in out
	assert WARNING not in out
	# refused before printing the configuration and connecting
	assert circuit_breaker(out) == (None, None)
