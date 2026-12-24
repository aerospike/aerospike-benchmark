# Copyright 2021 Aerospike
# SPDX-License-Identifier: Apache-2.0

import subprocess

import pytest

import lib
from conftest import CONNECT_FAILED, closed_port

def test_no_connect():
	# test's running the benchmark when the cluster is unreachable
	lib.run_benchmark(["--duration", "0", "--workload", "RU"], ip="127.0.0.1", port=1000,
			expect_success=False)

def test_bad_port():
	# test's running the benchmark when the cluster is unreachable
	lib.run_benchmark(["--duration", "0", "--workload", "RU"], port=1000,
			expect_success=False)

def test_connect():
	# the only reason this would fail is if the tool can't connect to the
	# cluster
	lib.run_benchmark(["--duration", "0", "--workload", "RU"])


# A failed connect cleans up the client, and for --async its event loops, and
# exits 1. A crash in that cleanup would exit otherwise, after the message.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_failed_connect_exits_1(mode):
	proc = subprocess.run(["test_target/asbench", "-h", "127.0.0.1",
			"-p", closed_port(), "--duration", "0", "--workload", "RU"] + mode,
			cwd=lib.absolute_path("../../.."), stdout=subprocess.PIPE,
			stderr=subprocess.STDOUT, text=True, timeout=30)
	assert(proc.returncode == 1), proc.stdout
	assert(CONNECT_FAILED in proc.stdout), proc.stdout


# A refused workload exits 1 with its message. The stages that failed to parse
# are freed once: a crash on a second free would exit by a signal instead.
@pytest.mark.parametrize("args, message", [
		(["--workload", "RUD,100,0"], "read percent and write percent"),
		(["--workload", "XYZ"], "Unknown workload"),
		(["--workload", "C,80"], "need at least one list or map bin"),
		(["--workload", "RU,80", "--write-bins", "9"], ""),
		(["--workload", "I", "--start-key", "5", "--keys", "0"], "")],
		ids=["percents", "unknown", "cdt_bins", "write_bins", "keys"])
def test_refused_workload_exits_1(args, message):
	proc = subprocess.run(["test_target/asbench", "-h", "127.0.0.1",
			"-p", closed_port()] + args,
			cwd=lib.absolute_path("../../.."), stdout=subprocess.PIPE,
			stderr=subprocess.STDOUT, text=True, timeout=30)
	assert(proc.returncode == 1), proc.stdout
	assert(message in proc.stdout), proc.stdout


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_invalid_host_exits_3(mode):
	proc = subprocess.run(["test_target/asbench", "-h", "127.0.0.1:3000x",
			"--duration", "0", "--workload", "RU"] + mode,
			cwd=lib.absolute_path("../../.."), stdout=subprocess.PIPE,
			stderr=subprocess.STDOUT, text=True, timeout=30)
	assert(proc.returncode == 3), proc.stdout
	assert("Invalid host(s)" in proc.stdout), proc.stdout
	assert(CONNECT_FAILED not in proc.stdout), proc.stdout


# TOOLS-2532: the stage printout shows the workload as given, and the shares of
# reads and writes of all bins only for a stage that has reads or writes. A
# share left unset printed as -1%.
@pytest.mark.parametrize("args, lines", [
		(["-w", "RU,100"], ["workload: RU,100%", "reads-of-all-bins: 100%"]),
		(["-w", "RR,100"], ["workload: RR,100%", "reads-of-all-bins: 100%"]),
		(["-w", "RU,0"], ["workload: RU,0%", "writes-of-all-bins: 100%"]),
		(["-w", "RU,80,60,30"], ["workload: RU,80%", "reads-of-all-bins: 60%",
			"writes-of-all-bins: 30%"]),
		(["-w", "RU,80", "--write-bins", "1"], ["workload: RU,80%",
			"reads-of-all-bins: 100%", "writes-of-all-bins: 0%"]),
		(["-w", "RUD,20,40,50,30"], ["workload: RUD,20%,40%",
			"reads-of-all-bins: 50%", "writes-of-all-bins: 30%"]),
		(["-w", "I"], ["workload: I", "writes-of-all-bins: 100%"])],
		ids=["ru_reads", "rr_reads", "ru_writes", "ru_shares", "ru_write_bins",
			"rud", "insert"])
def test_stage_printout_workload(args, lines):
	proc = subprocess.run(["test_target/asbench", "-h", "127.0.0.1",
			"-p", closed_port()] + args,
			cwd=lib.absolute_path("../../.."), stdout=subprocess.PIPE,
			stderr=subprocess.STDOUT, text=True, timeout=30)
	printed = [line.strip() for line in proc.stdout.splitlines()
			if line.startswith(("  workload:", "  reads-of-all-bins:",
				"  writes-of-all-bins:"))]
	assert(printed == lines), proc.stdout
	assert("-1%" not in proc.stdout), proc.stdout
