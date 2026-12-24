# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import subprocess
import time

import pytest

import lib

# A hung asbench fails its test instead of holding the CI runner: the run
# helpers stop it after their timeout, whether or not they expect success.
LONG_RUN = ["--duration", "600", "--workload", "RU", "--start-key", "0",
		"--keys", "100"]


@pytest.mark.parametrize("run", [
		lambda: lib.run_benchmark(LONG_RUN, timeout=3),
		lambda: lib.run_benchmark(LONG_RUN, expect_success=False, timeout=3),
		lambda: lib.run_benchmark_output(LONG_RUN, timeout=3)],
		ids=["run_benchmark", "expect_failure", "run_benchmark_output"])
def test_run_helpers_time_out(run):
	lib.start()
	start = time.monotonic()
	with pytest.raises(subprocess.TimeoutExpired):
		run()
	assert(time.monotonic() - start < 15)
