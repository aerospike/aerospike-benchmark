# Copyright 2021 Aerospike
# SPDX-License-Identifier: Apache-2.0

import pytest

import lib
import aerospike

def test_random_read():
	lib.run_benchmark(["--duration", "1", "--workload", "RU", "--start-key", "0", "--keys", "100"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_async():
	lib.run_benchmark(["--duration", "3", "--workload", "RU", "--start-key", "0", "--keys", "100", "--async"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_batch():
	lib.run_benchmark(["--duration", "3", "--workload", "RU", "--start-key", "0", "--keys", "100", "--batch-size", "5"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_batch_async():
	lib.run_benchmark(["--duration", "3", "--workload", "RU", "--start-key", "0", "--keys", "100", "--batch-size", "5", "--async"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_only():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])

	recs = [lib.get_record(key) for key in range(0, 100)]

	lib.run_benchmark(["--duration", "1", "--workload", "RU,100", "--start-key", "0", "--keys", "100"], do_reset=False)

	# this should exactly match recs
	recs2 = [lib.get_record(key) for key in range(0, 100)]

	for rec1, rec2 in zip(recs, recs2):
		(dig1, meta1, bins1) = rec1
		(dig2, meta2, bins2) = rec2

		assert(len(rec1) == len(rec2))
		for bin_name in bins1:
			assert(bins1[bin_name] == bins2[bin_name])

def test_random_read_only_async():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--async"])

	recs = [lib.get_record(key) for key in range(0, 100)]

	lib.run_benchmark(["--duration", "1", "--workload", "RU,100", "--start-key", "0", "--keys", "100", "--async"], do_reset=False)

	# this should exactly match recs
	recs2 = [lib.get_record(key) for key in range(0, 100)]

	for rec1, rec2 in zip(recs, recs2):
		(dig1, meta1, bins1) = rec1
		(dig2, meta2, bins2) = rec2

		assert(len(rec1) == len(rec2))
		for bin_name in bins1:
			assert(bins1[bin_name] == bins2[bin_name])

def test_random_read_replace_empty():
	lib.run_benchmark(["--duration", "1", "--workload", "RR", "--start-key", "0", "--keys", "100"])

	n_recs = len(lib.scan_records())
	# RR replace will create records that don't exist
	assert(n_recs == 100)

def test_random_read_replace_empty_async():
	lib.run_benchmark(["--duration", "3", "--workload", "RR", "--start-key", "0", "--keys", "100", "--async"])

	n_recs = len(lib.scan_records())
	# RR replace will create records that don't exist
	assert(n_recs == 100)

def test_random_read_replace():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	lib.run_benchmark(["--duration", "1", "--workload", "RR", "--start-key", "0", "--keys", "100"], do_reset=False)

	n_recs = len(lib.scan_records())
	assert(n_recs == 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_replace_async():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--async"])
	lib.run_benchmark(["--duration", "1", "--workload", "RR", "--start-key", "0", "--keys", "100", "--async"], do_reset=False)

	n_recs = len(lib.scan_records())
	assert(n_recs == 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_replace_batch():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	lib.run_benchmark(["--duration", "1", "--workload", "RR", "--start-key", "0", "--keys", "100", "--batch-size", "16"], do_reset=False)

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs == 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_replace_batch_async():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--async"])
	lib.run_benchmark(["--duration", "1", "--workload", "RR", "--start-key", "0", "--keys", "100", "--batch-size", "16", "--async"], do_reset=False)

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs == 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		if lib.get_record(key) is not None:
			cnt += 1
	assert(cnt == n_recs)

def test_random_read_update_read_only():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])

	recs = [lib.get_record(key) for key in range(0, 100)]

	lib.run_benchmark(["--duration", "1", "--workload", "RR,100", "--start-key", "0", "--keys", "100"], do_reset=False)

	# this should exactly match recs
	recs2 = [lib.get_record(key) for key in range(0, 100)]

	for rec1, rec2 in zip(recs, recs2):
		(dig1, meta1, bins1) = rec1
		(dig2, meta2, bins2) = rec2

		assert(len(rec1) == len(rec2))
		for bin_name in bins1:
			assert(bins1[bin_name] == bins2[bin_name])

def test_random_read_update_read_only_async():
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100", "--async"])

	recs = [lib.get_record(key) for key in range(0, 100)]

	lib.run_benchmark(["--duration", "1", "--workload", "RR,100", "--start-key", "0", "--keys", "100", "--async"], do_reset=False)

	# this should exactly match recs
	recs2 = [lib.get_record(key) for key in range(0, 100)]

	for rec1, rec2 in zip(recs, recs2):
		(dig1, meta1, bins1) = rec1
		(dig2, meta2, bins2) = rec2

		assert(len(rec1) == len(rec2))
		for bin_name in bins1:
			assert(bins1[bin_name] == bins2[bin_name])

def test_random_read_update_delete_batch():
	lib.run_benchmark(["--duration", "3", "--workload", "RUD", "--start-key", "0", "--keys", "100", "--batch-size", "5", "--threads", "10"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		try:
			if lib.get_record(key) is not None:
				cnt += 1
		except aerospike.exception.RecordNotFound:
			continue
	assert(cnt < 100)
	assert(cnt == n_recs)

def test_random_read_update_delete_batch_async():
	lib.run_benchmark(["--duration", "3", "--workload", "RUD", "--start-key", "0", "--keys", "100", "--batch-size", "5", "--async", "--threads", "5"])

	n_recs = len(lib.scan_records())
	# we must have created at least one record, and no more than 100
	assert(n_recs > 0 and n_recs <= 100)

	# now check that no records exist with keys outside the range 0-100
	# count the number of records with keys between 0 and 100
	cnt = 0
	for key in range(0, 100):
		try:
			if lib.get_record(key) is not None:
				cnt += 1
		# somw records may have been deletes in the RUD workload
		except aerospike.exception.RecordNotFound:
			continue
	assert(cnt < 100)
	assert(cnt == n_recs)

# TOOLS-4609: a read of a record that isn't there is a miss, sync or async,
# and -d doesn't print it as a read error. Nothing was written, so every read
# misses.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_reads_of_missing_records_are_misses(mode):
	rc, out = lib.run_benchmark_output(["--duration", "2", "--workload", "RU,100",
			"--start-key", "0", "--keys", "100", "-d"] + mode)

	assert(rc == 0), out
	reads = lib.read_totals(out)
	assert(reads.misses > 0), out
	assert(reads.errors == 0), out
	assert(reads.hits == 0), out
	assert("Read error" not in out), out
