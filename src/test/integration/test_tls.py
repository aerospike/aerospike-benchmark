"""
asbench over TLS 1.3 and TLS 1.2 (TOOLS-4724, R19 in the TLS 1.3 product
specification), against Enterprise nodes that accept only one of the two.
"""
import os
import shutil
import string
import subprocess
import tempfile
import time
import types
import uuid

import aerospike
import pytest

import lib
from conftest import CONNECT_FAILED, make_ca, make_cert, write

ROOT = lib.absolute_path("../../..")
ASBENCH = os.path.join(ROOT, "test_target", "asbench")
# the first release whose nodes accept TLS 1.3 (SERVER-2417)
SERVER_IMAGE = "aerospike/aerospike-server-enterprise"
SERVER_TAG = "8.2.1.0"
SERVER_READY_TIMEOUT = 60
TLS_NAME = "asbench-tls"
KEYS = 100


def feature_key():
	key = "".join(os.environ.get("FEATKEY", "").split())

	if not key:
		if os.environ.get("CI"):
			pytest.fail("FEATKEY must be set in CI: export FEATKEY=$(base64 < "
					"features.conf)")
		pytest.skip("FEATKEY is not set: export FEATKEY=$(base64 < "
				"features.conf) to run the TLS tests")

	return key


def connect(port, container):
	"""
	A harness client on the node's clear-text port, once the node is up.
	"""
	deadline = time.time() + SERVER_READY_TIMEOUT

	while True:
		try:
			client = aerospike.client({"hosts": [("127.0.0.1", port)]}).connect()
			client.info_all("namespaces")
			return client
		except Exception:
			lib._check_container_running(container)
			if time.time() > deadline:
				raise RuntimeError("TLS test node on port %d is not ready:\n%s" %
						(port, container.logs().decode(errors="replace")))
		time.sleep(0.5)


@pytest.fixture(scope="module")
def certs():
	dir = tempfile.mkdtemp(prefix="asbench-tls-certs-")
	# removed however setup ends: it holds the unencrypted CA key
	try:
		os.chmod(dir, 0o755)
		ca = make_ca(dir, "ca")
		# server.pem and server-key.pem, which the node's config names
		make_cert(dir, "server", ca, "DNS:" + TLS_NAME)
		yield types.SimpleNamespace(dir=dir, ca=ca[0])
	finally:
		shutil.rmtree(dir, ignore_errors=True)


def node(certs, protocols):
	"""
	A single Enterprise node whose TLS service port accepts only protocols,
	with a clear-text port for the harness client.
	"""
	key = feature_key()
	port = lib._pick_base_port()
	tls_port = port + 1
	name = "asbench-tls-%d" % port
	work = lib.mount_dir(name)
	container = None
	client = None

	try:
		for file in ["server.pem", "server-key.pem"]:
			shutil.copy(os.path.join(certs.dir, file), work)
			os.chmod(os.path.join(work, file), 0o644)

		with open(lib.absolute_path("aerospike_tls.conf")) as f:
			write(os.path.join(work, "aerospike.conf"),
					string.Template(f.read()).substitute(service_port=port,
						tls_port=tls_port, tls_name=TLS_NAME, protocols=protocols,
						dir=lib.CONTAINER_DIR, namespace=lib.NAMESPACE))

		lib._remove_stale_containers()

		try:
			lib.DOCKER_CLIENT.images.get("%s:%s" % (SERVER_IMAGE, SERVER_TAG))
		except Exception:
			lib.DOCKER_CLIENT.images.pull(SERVER_IMAGE, tag=SERVER_TAG)

		container = lib.DOCKER_CLIENT.containers.run(
				"%s:%s" % (SERVER_IMAGE, SERVER_TAG),
				command="/usr/bin/asd --foreground --config-file "
					"%s/aerospike.conf" % lib.CONTAINER_DIR,
				name=name,
				ports={"%d/tcp" % port: ("127.0.0.1", port),
					"%d/tcp" % tls_port: ("127.0.0.1", tls_port)},
				volumes={work: {"bind": lib.CONTAINER_DIR, "mode": "ro"}},
				environment={"FEATURES": key},
				labels={lib.CONTAINER_LABEL: name,
					lib.CONTAINER_OWNER_LABEL: str(os.getpid())},
				detach=True)

		client = connect(port, container)
		yield types.SimpleNamespace(tls_port=tls_port, client=client,
				ca=certs.ca)
	finally:
		if client is not None:
			client.close()
		if container is not None:
			try:
				container.remove(force=True)
			except Exception as e:
				print("Failed to remove TLS test node:", e)
		shutil.rmtree(work, ignore_errors=True)


@pytest.fixture(scope="module")
def tls13(certs):
	yield from node(certs, "TLSv1.3")


@pytest.fixture(scope="module")
def tls12(certs):
	yield from node(certs, "TLSv1.2")


def write_records(node, args=()):
	"""
	Inserts KEYS records into a new set over TLS with only the CA set, and
	returns asbench's exit code and output, and how many records the node has.
	--tls-log-session-info only makes the client log each session.
	"""
	set_name = "tls_" + uuid.uuid4().hex[:8]
	proc = subprocess.run([ASBENCH, "-h", "127.0.0.1:%s:%d" % (TLS_NAME,
		node.tls_port), "--tls-enable", "--tls-cafile", node.ca,
		"--tls-log-session-info", "-n", lib.NAMESPACE, "-s", set_name, "-k",
		str(KEYS), "-w", "I", "-z", "1"] + list(args), cwd=ROOT,
		stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
		stderr=subprocess.STDOUT, encoding="utf-8", errors="replace", timeout=60)
	records = len(node.client.query(lib.NAMESPACE, set_name).results())
	return proc.returncode, proc.stdout, records


# async TLS is separate code in the C client, so both modes run. The node
# accepts only one version, so rc and records prove the async connections; the
# "TLS version" lines come from the sync tend connections.
@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_default_options_use_tls13(tls13, mode):
	"""
	R19: against a node that accepts only TLS 1.3, asbench's default TLS
	options connect over TLS 1.3 and the load completes, sync and async.
	"""
	rc, out, records = write_records(tls13, mode)

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.3" in out), out
	assert("TLS version: TLSv1.2" not in out), out


@pytest.mark.parametrize("mode", [[], ["--async"]], ids=["sync", "async"])
def test_default_options_fall_back_to_tls12(tls12, mode):
	"""
	Against a node without TLS 1.3, the default options connect over TLS 1.2.
	"""
	rc, out, records = write_records(tls12, mode)

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.2" in out), out
	assert("TLS version: TLSv1.3" not in out), out


def test_tls13_only_works_on_a_tls13_node(tls13):
	rc, out, records = write_records(tls13, ["--tls-protocols", "TLSv1.3"])

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.3" in out), out


def test_tls13_only_fails_on_a_tls12_node(tls12):
	rc, out, records = write_records(tls12, ["--tls-protocols", "TLSv1.3"])

	assert(rc == 1), out
	assert(CONNECT_FAILED in out), out
	assert(records == 0), out


def test_tls12_only_fails_on_a_tls13_node(tls13):
	rc, out, records = write_records(tls13, ["--tls-protocols", "TLSv1.2"])

	assert(rc == 1), out
	assert(CONNECT_FAILED in out), out
	assert(records == 0), out


@pytest.mark.parametrize("protocols", ["TLSv1.2,+TLSv1.3", "TLSv1.2 +TLSv1.3"])
def test_both_versions_work_on_either_node(tls13, tls12, protocols):
	for node, version in [(tls13, "TLSv1.3"), (tls12, "TLSv1.2")]:
		rc, out, records = write_records(node, ["--tls-protocols", protocols])

		assert(rc == 0), out
		assert(records == KEYS), out
		assert("TLS version: " + version in out), out


@pytest.mark.parametrize("protocols,message", [
	# a second version without + replaces the first
	("TLSv1.2,TLSv1.3", "Check if a +/- prefix is missing"),
	# - removes from what came before, which is nothing
	("-TLSv1.2", "select no protocol version"),
])
def test_protocols_mistakes_are_refused(tls13, protocols, message):
	rc, out, records = write_records(tls13, ["--tls-protocols", protocols])

	assert(rc != 0), out
	assert(message in out), out
	assert(records == 0), out


def test_tls13_cipher_suite_is_used(tls13):
	"""
	A TLS 1.3 name in --tls-cipher-suite picks the TLS 1.3 suite.
	"""
	rc, out, records = write_records(tls13, ["--tls-protocols", "TLSv1.3",
			"--tls-cipher-suite", "TLS_AES_128_GCM_SHA256"])

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.3" in out), out
	assert("TLS cipher: TLS_AES_128_GCM_SHA256" in out), out


def test_tls13_cipher_suite_needs_tls13_only(tls13):
	"""
	While TLS 1.2 is allowed, as by default, the list must name a TLS 1.2
	cipher.
	"""
	rc, out, records = write_records(tls13,
			["--tls-cipher-suite", "TLS_AES_128_GCM_SHA256"])

	assert(rc != 0), out
	assert("names no cipher for TLS 1.2 or older" in out), out
	assert(records == 0), out


def test_tls12_cipher_suite_leaves_tls13_its_defaults(tls13, tls12):
	"""
	A --tls-cipher-suite with only TLS 1.2 names restricts TLS 1.2, and TLS 1.3
	keeps its default suites.
	"""
	cipher = "ECDHE-RSA-AES256-GCM-SHA384"
	rc, out, records = write_records(tls13, ["--tls-cipher-suite", cipher])

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.3" in out), out

	rc, out, records = write_records(tls12, ["--tls-cipher-suite", cipher])

	assert(rc == 0), out
	assert(records == KEYS), out
	assert("TLS version: TLSv1.2" in out), out
	assert("TLS cipher: " + cipher in out), out
