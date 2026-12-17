
import pytest

import lib

def test_linear_write_keys():
	lib.run_benchmark(["--workload", "I", "--keys", "100"])
	lib.check_for_range(1, 101)

def test_linear_write_keys_async():
	lib.run_benchmark(["--workload", "I", "--keys", "100", "--async"])
	lib.check_for_range(1, 101)

def test_linear_write_start_key():
	lib.run_benchmark(["--workload", "I", "--start-key", "1000", "--keys", "1000"])
	lib.check_for_range(1000, 2000)

def test_linear_write_start_key_async():
	lib.run_benchmark(["--workload", "I", "--start-key", "1000", "--keys", "1000", "--async"])
	lib.check_for_range(1000, 2000)


# TOOLS-4610: with --send-key, every record stores its user key, whether it's
# written alone or in a batch, sync or async. Batch writes stored none.
@pytest.mark.parametrize("mode", [[], ["--batch-write-size", "10"],
		["--async"], ["--batch-write-size", "10", "--async"]],
		ids=["single", "batch", "single_async", "batch_async"])
def test_send_key_stores_user_keys(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100",
			"--send-key", "--threads", "1"] + mode)

	recs = lib.scan_records()
	assert(len(recs) == 100)
	assert(sorted(key[2] for key, meta, bins in recs) == list(range(100)))
