
import os
import re
import tempfile

import pytest

import lib

def test_linear_delete():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	lib.check_for_range(0, 100)
	# then delete it all
	lib.run_benchmark(["--workload", "DB", "--start-key", "0", "--keys", "100"])
	lib.check_for_range(0, 0)

def test_linear_delete_async():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	lib.check_for_range(0, 100)
	# then delete it all
	lib.run_benchmark(["--workload", "DB", "--start-key", "0", "--keys", "100", "--async"])
	lib.check_for_range(0, 0)

def test_linear_delete_subset():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	lib.check_for_range(0, 1000)
	# then delete a subset of the database
	lib.run_benchmark(["--workload", "DB", "--start-key", "300", "--keys", "500"], do_reset=False)
	lib.check_recs_exist_in_range(0, 300)
	lib.check_recs_exist_in_range(800, 1000)
	assert(len(lib.scan_records()) == 500)

def test_linear_delete_subset_async():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	lib.check_for_range(0, 1000)
	# then delete a subset of the database
	lib.run_benchmark(["--workload", "DB", "--start-key", "300", "--keys", "500", "--async"], do_reset=False)
	lib.check_recs_exist_in_range(0, 300)
	lib.check_recs_exist_in_range(800, 1000)
	assert(len(lib.scan_records()) == 500)

def test_linear_delete_batch():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--batch-size", "5", "--threads", "2"])
	lib.check_for_range(0, 100)
	# then delete it all
	lib.run_benchmark(["--workload", "DB", "--start-key", "0", "--keys", "100", "--batch-size", "5"])
	lib.check_for_range(0, 0)

def test_linear_delete_async_batch():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--batch-size", "10", "--async"])
	lib.check_for_range(0, 100)
	# then delete it all
	lib.run_benchmark(["--workload", "DB", "--start-key", "0", "--keys", "100", "--batch-delete-size", "10", "--async"])
	lib.check_for_range(0, 0)

def test_linear_delete_subset_batch():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000", "--batch-size", "5", "--async"])
	lib.check_for_range(0, 1000)
	# then delete a subset of the database
	lib.run_benchmark(["--workload", "DB", "--start-key", "300", "--keys", "500", "--batch-delete-size", "5", "--threads", "2"], do_reset=False)
	lib.check_recs_exist_in_range(0, 300)
	lib.check_recs_exist_in_range(800, 1000)
	assert(len(lib.scan_records()) == 500)

def test_linear_delete_subset_async_batch():
	# first fill up the database
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	lib.check_for_range(0, 1000)
	# then delete a subset of the database
	lib.run_benchmark(["--workload", "DB", "--start-key", "300", "--keys", "500", "--batch-delete-size", "50", "--async"], do_reset=False)
	lib.check_recs_exist_in_range(0, 300)
	lib.check_recs_exist_in_range(800, 1000)
	assert(len(lib.scan_records()) == 500)



# TOOLS-4720: a RUD workload with no write share still deletes, and a delete
# records write latency. The write histograms didn't exist, so asbench crashed
# with --latency or --output-file (exit 139).
@pytest.mark.parametrize("latency", ["--latency", "--output-file"])
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_random_deletes_without_writes(latency, mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	lib.check_for_range(0, 1000)

	with tempfile.TemporaryDirectory() as tmp:
		args = [latency] if latency == "--latency" else \
				[latency, os.path.join(tmp, "latency.txt")]
		rc, out = lib.run_benchmark_output(["--workload", "RUD,10,0",
				"--start-key", "0", "--keys", "1000", "--duration", "2"] + args +
				mode, do_reset=False)

	assert(rc == 0), out
	# the deletes are counted as writes
	assert("write(tps=" in out), out
	assert(len(lib.scan_records()) < 1000), out


# TOOLS-4613: as for inserts, only the last thread's last batch of deletes can
# go past --keys, and the warning comes only when it does.
DELETE_OVERRUN = re.compile(r" WARN .*?(?:(\d+) )?more than --keys records "
		r"will be deleted")

@pytest.mark.parametrize("args, extra", [
		(["--keys", "50"], 0),
		(["--keys", "20", "--batch-delete-size", "2"], 0),
		(["--keys", "20", "--batch-delete-size", "10"], 8),
		(["--keys", "25", "--batch-delete-size", "10", "--async"], 5)],
		ids=["single", "batch_whole_shares", "batch_overrun",
		"async_batch_overrun"])
def test_linear_delete_overrun_warning(args, extra):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0"] +
			args, do_reset=False)

	assert(rc == 0), out
	# one warning per line, with the count, or none at all
	assert([int(n) if n else None for n in DELETE_OVERRUN.findall(out)] ==
			([extra] if extra else [])), out
	assert(len(lib.scan_records()) == 100 - int(args[1]) - extra)
