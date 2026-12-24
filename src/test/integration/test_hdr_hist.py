# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import re

import pytest

import lib

# TOOLS-4828: --hdr-hist records latencies with or without --latency.

UDF_MODULE = """
function hello_world(rec)
	return "Hello World!"
end
"""
# each kind of transaction, and the statistic that counts it on the server
STATS = {"read": "client_read_success", "write": "client_write_success",
		"udf": "client_udf_complete"}
TOTAL = re.compile(r"Total count\s*=\s*(\d+)\]")


def only_file(directory, pattern):
	files = list(directory.glob(pattern))
	assert len(files) == 1, files
	return files[0].read_text()


@pytest.mark.parametrize("latency", [[], ["--latency"]],
		ids=["alone", "with-latency"])
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_hdr_hist_counts_every_transaction(tmp_path, mode, latency):
	lib.run_benchmark(["--workload", "I", "--start-key", "0", "--keys", "100"])
	lib.upload_udf("hdr_hist_module.lua", UDF_MODULE)

	before = lib.namespace_stats(*STATS.values())
	rc, out = lib.run_benchmark_output(["--workload", "RUF,40,30", "-upn",
			"hdr_hist_module", "-ufn", "hello_world", "--start-key", "0",
			"--keys", "100", "--duration", "2", "--throughput", "300",
			"--hdr-hist", str(tmp_path)] + mode + latency, do_reset=False)
	delta = lib.stats_delta(before, lib.namespace_stats(*STATS.values()))

	assert rc == 0, out
	for kind, stat in STATS.items():
		assert delta[stat] > 0, delta

		summary = only_file(tmp_path, kind + "_*.txt")
		totals = TOTAL.findall(summary)
		assert totals == [str(delta[stat])], (kind, delta, summary)

		# the line after the column names: start, end, max, histogram
		log = only_file(tmp_path, kind + "_*.hdrhist").splitlines()
		assert float(log[-1].split(",")[2]) > 0, log

	# the periodic lines are --latency's alone
	assert ("hdr: " in out) == bool(latency), out
