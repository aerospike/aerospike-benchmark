# Copyright 2021 Aerospike
# SPDX-License-Identifier: Apache-2.0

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
# records write latency, so the write histograms must exist with --latency or
# --output-file.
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


# TOOLS-4773: a delete of a record that doesn't exist is a write miss, not an
# error, sync or async, and -d doesn't log it. Nothing was written, so every
# delete misses.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_deletes_of_missing_records_are_misses(mode):
	rc, out = lib.run_benchmark_output(["--workload", "RUD,0,0", "--duration",
			"2", "--start-key", "0", "--keys", "100", "--throughput", "200",
			"-d"] + mode)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	assert(writes.misses > 0), out
	assert(writes.errors == 0), out
	assert(writes.hits == 0), out
	assert("Write error" not in out and "Delete error" not in out), out

# A linear delete over keys half of which exist misses the ones that don't,
# here the first half.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_linear_delete_misses_missing_records(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "50", "--keys", "50"])
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "100", "-z", "1", "-d"] + mode, do_reset=False)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	# rates, not counts: each line but the last can be off by one
	slack = lib.stats_lines(lib.WRITE_STATS, out) - 1
	assert(abs(writes.hits - 50) <= slack), out
	assert(abs(writes.misses - 50) <= slack), out
	assert(writes.errors == 0), out
	assert("Write error" not in out and "Delete error" not in out), out
	assert(len(lib.scan_records()) == 0)

# TOOLS-4774: a linear delete stage's statistics lines count every delete it
# made, sync or async. An async stage ends only after every command it issued
# has completed. A batch counts once.
#
# TOOLS-2054: so does one on several event loops, whose completions take keys
# from one shared counter.
@pytest.mark.parametrize("mode, commands", [
		([], 1000),
		(["--async"], 1000),
		(["--async", "--batch-delete-size", "10"], 100),
		(["--async", "--event-loops", "4", "--async-max-commands", "200"], 1000),
		(["--async", "--event-loops", "4", "--async-max-commands", "200", "--batch-delete-size", "10"], 100)],
		ids=["sync", "async", "async_batch", "async_4_loops",
			"async_4_loops_batch"])
def test_linear_delete_reports_every_delete(mode, commands):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "1000", "-z", "1"] + mode, do_reset=False)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	# rates, not counts: each line but the last can be off by one
	slack = lib.stats_lines(lib.WRITE_STATS, out) - 1
	assert(abs(writes.hits - commands) <= slack), out
	assert(writes.misses == 0 and writes.errors == 0), out
	assert(len(lib.scan_records()) == 0)


# Every delete of a random stage must keep working after the stage's first,
# with the thread's records reused. --random makes the stage random.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_random_deletes_keep_deleting(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	rc, out = lib.run_benchmark_output(["--workload", "RUD,0,0", "--random",
			"--start-key", "0", "--keys", "1000", "--duration", "2", "-d"] + mode,
			do_reset=False)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	assert(writes.hits > 1), out
	assert(writes.errors == 0), out
	assert("Delete error" not in out and "code=4" not in out), out
	assert(len(lib.scan_records()) < 999)


# TOOLS-2054: a throttled async linear delete stage keeps the dispatcher, which
# stops when the shared key counter runs out, and deletes every key.
def test_linear_delete_async_throttled():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "200"])
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "200", "-z", "1", "--async", "--throughput", "200"],
			do_reset=False)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	slack = lib.stats_lines(lib.WRITE_STATS, out) - 1
	assert(abs(writes.hits - 200) <= slack), out
	assert(writes.misses == 0 and writes.errors == 0), out
	assert(len(lib.scan_records()) == 0)


DELETE_STATS = ("client_delete_success", "client_delete_not_found",
		"client_write_success", "batch_sub_delete_success",
		"batch_sub_delete_not_found", "batch_sub_write_success")

def assert_batched(delta, kind, total):
	"""
	The commands of a batch stage add up to total, in the server's batch_sub_
	and client_ statistics of one kind (delete or write), and most are batch
	sub-commands. The C client sends a node's one-key share of a batch as a
	single-record command, which the server counts in client_. On the 2-node
	test cluster a 10-key batch splits 9 to 1 often enough to see.
	"""
	batch, single = delta["batch_sub_" + kind + "_success"], \
		delta["client_" + kind + "_success"]
	assert(batch + single == total), delta
	assert(batch >= total * 9 // 10), delta

# TOOLS-2223: a delete of the whole record is a record delete, which the server
# counts as a delete, not a write, single or batch, sync or async.
@pytest.mark.parametrize("mode, batch", [
		([], False),
		(["--async"], False),
		(["--batch-delete-size", "10"], True),
		(["--async", "--batch-delete-size", "10"], True)],
		ids=["sync", "async", "batch", "async_batch"])
def test_linear_delete_is_record_delete(mode, batch):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	before = lib.namespace_stats(*DELETE_STATS)
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "100", "-z", "1"] + mode, do_reset=False)
	delta = lib.stats_delta(before, lib.namespace_stats(*DELETE_STATS))

	assert(rc == 0), out
	if batch:
		assert_batched(delta, "delete", 100)
	else:
		assert(delta["client_delete_success"] == 100), delta
		assert(delta["batch_sub_delete_success"] == 0), delta
	assert(delta["client_write_success"] == 0), delta
	assert(delta["batch_sub_write_success"] == 0), delta
	assert(len(lib.scan_records()) == 0)

# A record delete of a missing record is a miss, as the server sees it too.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_record_delete_of_missing_records(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "50", "--keys", "50"])
	before = lib.namespace_stats(*DELETE_STATS)
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "100", "-z", "1"] + mode, do_reset=False)
	delta = lib.stats_delta(before, lib.namespace_stats(*DELETE_STATS))

	assert(rc == 0), out
	assert(delta["client_delete_success"] == 50), delta
	assert(delta["client_delete_not_found"] == 50), delta
	assert(lib.write_totals(out).errors == 0), out

# RUD's deletes are record deletes too.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_random_deletes_are_record_deletes(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "1000"])
	before = lib.namespace_stats(*DELETE_STATS)
	rc, out = lib.run_benchmark_output(["--workload", "RUD,0,0", "--start-key",
			"0", "--keys", "1000", "--duration", "1", "--throughput", "500"]
			+ mode, do_reset=False)
	delta = lib.stats_delta(before, lib.namespace_stats(*DELETE_STATS))

	assert(rc == 0), out
	assert(delta["client_delete_success"] > 0), delta
	assert(delta["client_write_success"] == 0), delta

# A DB stage with --write-bins deletes only those bins, which is a write. One
# thread, so that batches don't overrun the threads' key ranges.
@pytest.mark.parametrize("mode", [[], ["--batch-delete-size", "10"]],
		ids=["single", "batch"])
def test_bin_delete_is_write(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100",
			"-o", "I1,I2"])
	before = lib.namespace_stats(*DELETE_STATS)
	rc, out = lib.run_benchmark_output(["--workload", "DB", "--start-key", "0",
			"--keys", "100", "-z", "1", "-o", "I1,I2", "--write-bins", "1"] + mode,
			do_reset=False)
	delta = lib.stats_delta(before, lib.namespace_stats(*DELETE_STATS))

	assert(rc == 0), out
	if mode:
		assert_batched(delta, "write", 100)
	else:
		assert(delta["client_write_success"] == 100), delta
		assert(delta["batch_sub_write_success"] == 0), delta
	assert(delta["client_delete_success"] == 0), delta
	assert(delta["batch_sub_delete_success"] == 0), delta

	def only_second_bin(meta, key, bins):
		assert(list(bins) == ["testbin_2"]), bins

	lib.check_for_range(0, 100, only_second_bin)
