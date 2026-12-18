
import re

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
# written alone or in a batch, sync or async. The batch cases guard the batch
# write policy carrying --send-key.
@pytest.mark.parametrize("mode", [[], ["--batch-write-size", "10"],
		["--async"], ["--batch-write-size", "10", "--async"]],
		ids=["single", "batch", "single_async", "batch_async"])
def test_send_key_stores_user_keys(mode):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100",
			"--send-key", "--threads", "1"] + mode)

	recs = lib.scan_records()
	assert(len(recs) == 100)
	assert(sorted(key[2] for key, meta, bins in recs) == list(range(100)))


# TOOLS-4613: sync, each of the 16 default threads writes its own share of the
# keys in whole batches, so only the last thread's last batch can write past
# --keys. The warning comes only when it does, and says how many it writes.
WRITE_OVERRUN = re.compile(r" WARN .*?(?:(\d+) )?more than --keys records "
		r"will be written")

@pytest.mark.parametrize("args, extra", [
		(["--keys", "1000"], 0),
		(["--keys", "20", "--batch-write-size", "2"], 0),
		(["--keys", "20", "--batch-write-size", "10"], 8),
		(["--keys", "20", "--batch-write-size", "10", "--async"], 0),
		(["--keys", "25", "--batch-write-size", "10", "--async"], 5)],
		ids=["single", "batch_whole_shares", "batch_overrun", "async_batch",
		"async_batch_overrun"])
def test_linear_write_overrun_warning(args, extra):
	rc, out = lib.run_benchmark_output(["--workload", "I", "--start-key", "0"] +
			args)

	assert(rc == 0), out
	# one warning per line, with the count, or none at all
	assert([int(n) if n else None for n in WRITE_OVERRUN.findall(out)] ==
			([extra] if extra else [])), out
	assert(len(lib.scan_records()) == int(args[1]) + extra)

# TOOLS-4774: a linear insert stage's statistics lines count every write it
# made, sync or async. An async stage ends only after every command it issued
# has completed. A batch counts once.
@pytest.mark.parametrize("mode, commands", [
		([], 1000),
		(["--async"], 1000),
		(["--async", "--batch-write-size", "10"], 100)],
		ids=["sync", "async", "async_batch"])
def test_linear_write_reports_every_write(mode, commands):
	rc, out = lib.run_benchmark_output(["--workload", "I", "--start-key", "0",
			"--keys", "1000", "-z", "1"] + mode)

	assert(rc == 0), out
	writes = lib.write_totals(out)
	# rates, not counts: each line but the last can be off by one
	slack = lib.stats_lines(lib.WRITE_STATS, out) - 1
	assert(abs(writes.hits - commands) <= slack), out
	assert(writes.misses == 0 and writes.errors == 0), out
	lib.check_for_range(0, 1000)
