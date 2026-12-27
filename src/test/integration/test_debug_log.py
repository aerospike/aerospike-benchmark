# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import re

import pytest

import lib

# TOOLS-4612: with -d, asbench logs each failed command. Every command against
# a namespace the cluster doesn't have fails, so each one gets a log line.
# Those fail in the client, so the timed runs are throttled to keep the logs
# short.

NAMESPACE = "nosuchns"
# --latency so that the hdr: lines, printed in pieces, run while errors are
# logged
TIMED = ["--duration", "1", "--throughput", "200", "--latency"]
# past 32 bits, so a key printed with %d shows only its low half
START = 2**32
KEYS = ["--start-key", str(START), "--keys", "10"]
LINE = re.compile(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3} ERROR ")
KEYED = re.compile(r"(Write|Read|Delete|UDF|CDT write|CDT read) error: ns=" +
		NAMESPACE + r" set=" + lib.SET +
		r" key=(-?\d+) code=-?\d+ message=[^\n]*")
BATCH = re.compile(r"Batch (write|read|delete) error: ns=" + NAMESPACE +
		r" set=" + lib.SET + r" code=-?\d+ message=[^\n]*")


def head(text):
	return text if len(text) < 4000 else text[:4000] + "\n..."


def error_logs(args):
	"""
	Runs asbench with -d against the missing namespace and returns its error
	log lines, after checking that each one is a whole line of its own.
	"""
	rc, out = lib.run_benchmark_output(["-n", NAMESPACE, "-d", "-z", "1"] + args)
	assert rc == 0, head(out)

	logs = []
	for line in out.splitlines():
		starts = [m.start() for m in LINE.finditer(line)]
		if not starts:
			continue
		# a log line without a newline runs into whatever is printed next
		assert starts == [0], "log lines run together: " + head(line)
		logs.append(line[LINE.match(line).end():])

	assert logs, head(out)
	for msg in logs:
		assert "bin=" not in msg, msg
	return logs


def keyed(logs, label):
	keys = []
	for msg in logs:
		m = KEYED.fullmatch(msg)
		assert m is not None, msg
		assert m.group(1) == label, msg
		keys.append(int(m.group(2)))
	return keys


def batch(logs, label):
	for msg in logs:
		m = BATCH.fullmatch(msg)
		assert m is not None, msg
		assert m.group(1) == label, msg


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_write_errors_log_each_key(mode):
	logs = error_logs(["--workload", "I"] + KEYS + mode)
	keys = keyed(logs, "Write")
	assert sorted(keys) == list(range(START, START + 10)), logs


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_read_errors_log_their_keys(mode):
	logs = error_logs(["--workload", "RU,100"] + KEYS + TIMED + mode)
	keys = keyed(logs, "Read")
	assert set(keys) <= set(range(START, START + 10)), head(str(logs))
	assert len(set(keys)) > 1, head(str(logs))


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_udf_errors_log_their_keys(mode):
	logs = error_logs(["--workload", "RUF,0,0", "-upn", "test_module", "-ufn",
			"hello_world"] + KEYS + TIMED + mode)
	keys = keyed(logs, "UDF")
	assert set(keys) <= set(range(START, START + 10)), head(str(logs))


# a delete gets the same label sync and async
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_delete_errors_say_delete(mode):
	logs = error_logs(["--workload", "RUD,0,0"] + KEYS + TIMED + mode)
	keys = keyed(logs, "Delete")
	assert set(keys) <= set(range(START, START + 10)), head(str(logs))


# a CDT command gets the same label sync and async
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_cdt_errors_say_cdt(mode):
	logs = error_logs(["--workload", "C,0", "-o", "[3*I1]"] + KEYS + TIMED +
			mode)
	keys = keyed(logs, "CDT write")
	assert set(keys) <= set(range(START, START + 10)), head(str(logs))


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_batch_write_errors(mode):
	batch(error_logs(["--workload", "I", "--start-key", "0", "--keys", "20",
			"--batch-write-size", "5"] + mode), "write")


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_batch_read_errors(mode):
	batch(error_logs(["--workload", "RU,100", "--start-key", "0", "--keys",
			"20", "--batch-read-size", "5"] + TIMED + mode), "read")


# guards: a batch delete labeled with whatever op its command slot ran last
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_batch_delete_errors(mode):
	batch(error_logs(["--workload", "RUD,0,0", "--start-key", "0", "--keys",
			"20", "--batch-delete-size", "5"] + TIMED + mode), "delete")
