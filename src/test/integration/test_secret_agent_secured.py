# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import os
import re
import sys
import shutil
import string
import subprocess
import types
import uuid

import pytest

import enterprise
import lib
from conftest import (AGENT_DIR, CONNECT_FAILED, PARSED_LOOKING_SECRET, SECRET,
		assert_no_secret, b64, closed_port, write)

ROOT = lib.absolute_path("../../..")
ASBENCH = os.path.join(ROOT, "test_target", "asbench")
REFERENCE = "secrets:asbench:wrong"

USERS = {
	"sa": SECRET,
	"sa_max_len": "m" * 63,
	"sa_reference": REFERENCE,
	"sa_env_looking": PARSED_LOOKING_SECRET,
	"sa_missing_key": "secrets:asbench:absent",
	"sa_missing_resource": "secrets:absent:pw",
}

READ_STATS = re.compile(r"\bread\(tps=\d+ \(hit=(\d+) miss=(\d+)\) "
		r"timeouts=(\d+) errors=(\d+)\)")


@pytest.fixture(scope="module")
def server():
	"""
	A single Enterprise node with security enabled. The harness client is
	logged in as admin, which may also read, and the users in USERS exist.
	"""
	key = enterprise.feature_key("secured server tests")
	port = lib._pick_base_port()
	name = "asbench-sa-sec-%d" % port
	work = lib.mount_dir(name)

	try:
		with open(lib.absolute_path("aerospike_secured.conf")) as f:
			write(os.path.join(work, "aerospike.conf"),
					string.Template(f.read()).substitute(service_port=port,
						namespace=lib.NAMESPACE))

		lib._remove_stale_containers()

		with enterprise.node(lib.DOCKER_CLIENT, name, work, lib.CONTAINER_DIR,
				[port], key, {lib.CONTAINER_LABEL: name,
					lib.CONTAINER_OWNER_LABEL: str(os.getpid())}) as container:
			client = enterprise.connect(port, container, "admin", "admin")
			client.admin_grant_roles("admin", ["read"])
			client.close()
			client = enterprise.connect(port, container, "admin", "admin")

			try:
				for user, password in USERS.items():
					client.admin_create_user(user, password, ["read-write"])

				yield types.SimpleNamespace(port=port, client=client)
			finally:
				client.close()
	finally:
		shutil.rmtree(work, ignore_errors=True)


def run(server, user, args):
	proc = subprocess.run([ASBENCH, "-h", "127.0.0.1:%d" % server.port, "-n",
		lib.NAMESPACE, "-z", "1", "-k", "100", "-U", user] + args, cwd=ROOT,
		stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
		stderr=subprocess.STDOUT, encoding="utf-8", errors="replace", timeout=60)
	return proc.returncode, proc.stdout


def new_set():
	return "sa_" + uuid.uuid4().hex[:8]


def records(server, set_name):
	return len(server.client.query(lib.NAMESPACE, set_name).results())


def login_and_write(server, user, args):
	set_name = new_set()
	rc, out = run(server, user, ["-s", set_name, "-w", "I"] + args)

	assert(rc == 0), out
	assert(records(server, set_name) == 100), out
	assert_no_secret(out)
	assert(USERS[user] not in out), out
	assert(b64(USERS[user]) not in out), out
	return set_name


def assert_rejected(server, rc, out):
	assert(rc == 1), out
	assert("Failed to connect to seed 127.0.0.1 %d. AEROSPIKE_INVALID_CREDENTIAL "
			"AEROSPIKE_INVALID_CREDENTIAL from 127.0.0.1:%d\n" %
			(server.port, server.port) in out), out
	assert(CONNECT_FAILED in out), out
	assert("--password:" not in out), out
	assert("secret-agent:" not in out), out
	assert_no_secret(out)
	assert("wrong" not in out), out


@pytest.mark.parametrize("password", [
	["-P", "secrets:asbench:pw"],
	["-Psecrets:asbench:pw"],
	["--password=secrets:asbench:pw"],
], ids=["separate", "attached", "long"])
def test_fetched_password_logs_in_and_writes(server, agent, password):
	login_and_write(server, "sa", password + ["--sa-port", agent.port])


def test_reads_under_the_same_login(server, agent):
	password = ["-P", "secrets:asbench:pw", "--sa-port", agent.port]
	set_name = login_and_write(server, "sa", password)
	rc, out = run(server, "sa", ["-s", set_name, "-w", "RU,100", "-t", "2"] +
			password)
	reads = READ_STATS.findall(out)

	assert(rc == 0), out
	assert(reads), out
	assert(sum(int(r[0]) for r in reads) > 0), out
	assert(all(r[1:] == ("0", "0", "0") for r in reads)), out


def test_wrong_fetched_password_is_rejected(server, agent):
	rc, out = run(server, "sa", ["-w", "I", "-P", "secrets:asbench:wrong",
		"--sa-port", agent.port])

	assert_rejected(server, rc, out)


def test_reference_is_not_sent(server, agent):
	"""
	sa_reference's password is the reference itself, so only sending the
	reference instead of the fetched value would log in.
	"""
	login_and_write(server, "sa_reference", ["-P", "b64:" + b64(REFERENCE)])

	rc, out = run(server, "sa_reference", ["-w", "I", "-P", REFERENCE,
		"--sa-port", agent.port])

	assert_rejected(server, rc, out)


@pytest.mark.parametrize("user,reachable,reason,detail", [
	("sa_reference", False, "connection or protocol error",
		"secret-agent: ERR: connect failed, errno: "),
	("sa_missing_key", True, "bad request", "secret-agent: ERR: response: "
		"absent not present in file %s/secrets.json\n" % AGENT_DIR),
	("sa_missing_resource", True, "bad request", "secret-agent: ERR: "
		"response: resource not found in config: absent\n"),
], ids=["agent_unreachable", "missing_key", "missing_resource"])
def test_failed_fetch_never_sends_reference(server, agent, user, reachable,
		reason, detail):
	"""
	Each user's password is the reference itself, so falling back to sending
	the reference after a failed fetch would log in.
	"""
	reference = USERS[user]
	login_and_write(server, user, ["-P", "b64:" + b64(reference)])

	set_name = new_set()
	rc, out = run(server, user, ["-s", set_name, "-w", "I", "-P", reference,
		"--sa-port", agent.port if reachable else closed_port()])

	assert(rc == 1), out
	assert("--password: secret agent request for %s failed: %s\n" %
			(reference, reason) in out), out
	assert(detail in out), out
	assert("AEROSPIKE_INVALID_CREDENTIAL" not in out), out
	assert(CONNECT_FAILED not in out), out
	assert(records(server, set_name) == 0), out


def test_fetched_value_is_not_resolved_again(server, agent, monkeypatch):
	monkeypatch.delenv(PARSED_LOOKING_SECRET[len("env:"):], raising=False)

	login_and_write(server, "sa_env_looking", ["-P",
		"secrets:asbench:env_looking", "--sa-port", agent.port])


@pytest.mark.parametrize("address,ca_opt", [
	("localhost:{tls_port}", "--sa-ca-file"),
	("127.0.0.1:{tls_ip_port}", "--sa-ca-file"),
	("localhost:{tls_port}", "--sa-cafile"),
], ids=["hostname", "ip", "legacy_sa_cafile"])
def test_tls_agent(server, agent, address, ca_opt):
	login_and_write(server, "sa", ["-P", "secrets:asbench:pw", "--sa-address",
		address.format(**vars(agent)), ca_opt, agent.ca])


def test_63_byte_password(server, agent):
	login_and_write(server, "sa_max_len", ["-P", "secrets:asbench:max_len",
		"--sa-port", agent.port])


# While asbench runs, no copy of the login password is left in its memory: not
# in its own buffers, the client's config or the stdio buffer of the file it
# was read from. (The cluster keeps the password's bcrypt hash, which isn't
# the password.)
@pytest.mark.skipif(not sys.platform.startswith("linux"),
		reason="reads /proc/<pid>/mem")
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_login_password_not_left_in_memory(server, tmp_path, mode):
	pw_file = tmp_path / "pw"
	pw_file.write_text(SECRET + "\n")

	found, rc, out = lib.scan_while_running([ASBENCH, "-h", "127.0.0.1:%d" %
		server.port, "-n", lib.NAMESPACE, "-s", new_set(), "-z", "1", "-k",
		"100", "-U", "sa", "-P", "file:%s" % pw_file, "-w", "RU",
		"--duration", "5"] + mode, SECRET)

	assert(rc == 0), out
	assert(lib.write_totals(out).hits > 0), out
	assert(found == []), found
