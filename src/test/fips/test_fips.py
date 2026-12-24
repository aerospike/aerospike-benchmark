# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

import contextlib
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import types
import uuid

import docker
import pytest

# enterprise.py, shared with the integration tests, is in src/test
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

import enterprise

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../.."))
# the el9 package is built and tested on the image the release builds it on:
# 9.6 ships OpenSSL 3.2.2, the oldest the package is tested against
RHEL_IMAGE = "redhat/ubi9"
RHEL_TAG = "9.6"
# the multi-arch index of RHEL_TAG; see enterprise.py on updating it
RHEL_DIGEST = "sha256:dec374e05cc13ebbc0975c9f521f3db6942d27f8ccdf06b180160490eef8bdbc"
PACKAGE_VERSION = "0.0.0-fips"
OWNER_LABEL = "asbench-fips-owner"
FIPS_ENV = {"OPENSSL_FORCE_FIPS_MODE": "1"}
NAMESPACE = "test"
TLS_NAME = "fips-server"
TLS_PORT = 4333
PKI_USER = "fips-pki"
PASSWORD_USER = "fips-user"
PASSWORD = "fips-pw-5Rt8"
KEY_PASSWORD = "fips-key-pw-9Kq2xT7v"
KEYS = 100
NON_FIPS_CIPHER = "ECDHE-RSA-CHACHA20-POLY1305"

SERVER_CONF = """security {{
}}

service {{
	cluster-name asbench-fips
	feature-key-file env-b64:FEATURES
	run-as-daemon false
	proto-fd-max 1024
}}

logging {{
	console {{
		context any info
	}}
}}

network {{
	tls {tls_name} {{
		cert-file /opt/work/server.pem
		key-file /opt/work/server-key.pem
		ca-file /opt/work/ca.pem
		protocols TLSv1.2,+TLSv1.3
	}}

	service {{
		address any
		port {port}
		access-address 127.0.0.1
		tls-port {tls_port}
		tls-name {tls_name}
		tls-authenticate-client any
	}}

	heartbeat {{
		mode mesh
		address any
		port 3002
		interval 100
		timeout 3
		connect-timeout-ms 100
	}}

	fabric {{
		port 3001
		address any
	}}
}}

namespace {namespace} {{
	replication-factor 1
	default-ttl 0
	storage-engine memory {{
		data-size 512M
	}}
}}
"""


def free_port():
	with socket.socket() as s:
		s.bind(("127.0.0.1", 0))
		return s.getsockname()[1]


def write(path, content):
	with open(path, "w") as f:
		f.write(content)
	os.chmod(path, 0o644)


def openssl(*args):
	subprocess.run(["openssl"] + list(args), check=True, capture_output=True,
			timeout=60)


def make_cert(dir, file, name, ca, usage):
	key = os.path.join(dir, file + "-key.pem")
	csr = os.path.join(dir, file + ".csr")
	cert = os.path.join(dir, file + ".pem")
	ext = os.path.join(dir, file + ".ext")
	write(ext, "basicConstraints=CA:FALSE\n"
			"extendedKeyUsage=" + usage + "\n"
			"subjectAltName=DNS:" + name + "\n")
	openssl("req", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", csr,
		"-subj", "/CN=" + name)
	openssl("x509", "-req", "-in", csr, "-CA", ca[0], "-CAkey", ca[1],
		"-CAcreateserial", "-out", cert, "-days", "2", "-extfile", ext)
	os.chmod(key, 0o644)


def make_certs(dir):
	ca = (os.path.join(dir, "ca.pem"), os.path.join(dir, "ca-key.pem"))
	openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca[1],
		"-out", ca[0], "-days", "2", "-subj", "/CN=asbench fips test ca")
	make_cert(dir, "server", TLS_NAME, ca, "serverAuth")
	make_cert(dir, PKI_USER, PKI_USER, ca, "clientAuth")

	# the PKI user's key encrypted two ways: PKCS#8 with PBKDF2 and AES-256,
	# and the traditional PEM format, whose key derivation uses MD5
	key = os.path.join(dir, PKI_USER + "-key.pem")
	for name, args in (("pkcs8", ["pkcs8", "-topk8", "-v2", "aes-256-cbc"]),
			("traditional", ["rsa", "-aes256", "-traditional"])):
		out = os.path.join(dir, "%s-key-%s.pem" % (PKI_USER, name))
		openssl(*(args + ["-in", key, "-out", out, "-passout",
			"pass:" + KEY_PASSWORD]))
		os.chmod(out, 0o644)


def pid_alive(pid):
	try:
		os.kill(pid, 0)
	except ProcessLookupError:
		return False
	except PermissionError:
		pass
	return True


def remove_leftovers(client):
	for container in client.containers.list(all=True,
			filters={"label": OWNER_LABEL}):
		owner = int(container.labels[OWNER_LABEL])
		if owner == os.getpid() or not pid_alive(owner):
			container.remove(force=True)
	for network in client.networks.list(filters={"label": OWNER_LABEL}):
		owner = int(network.attrs["Labels"][OWNER_LABEL])
		if owner == os.getpid() or not pid_alive(owner):
			network.remove()


def quietly(cleanup, what):
	"""
	Runs a cleanup step, and prints rather than raises if it fails.
	"""
	try:
		cleanup()
	except Exception as e:
		print("FIPS test cleanup of the %s failed: %s" % (what, e))


@contextlib.contextmanager
def rhel_container(docker_client, name, labels, network, volumes):
	"""
	A clean RHEL 9 container that sleeps, with volumes mounted, and a run()
	that runs a command in it with a time limit. Removed however the block
	ends.
	"""
	container = docker_client.containers.run(
			enterprise.ref(RHEL_IMAGE, RHEL_DIGEST),
			command="sleep infinity",
			name="asbench-fips-%s-%d" % (name, os.getpid()),
			labels=labels,
			network=network,
			volumes=volumes,
			detach=True)

	def run(cmd, fips=False, timeout=120):
		# exec_run has no time limit of its own, and returns the output only
		# when the command exits
		result = container.exec_run(
				["timeout", "-k", "10", str(timeout), "bash", "-c", cmd],
				environment=FIPS_ENV if fips else {})
		out = result.output.decode(errors="replace")
		if result.exit_code in (124, 137):
			pytest.fail("timed out after %d s: %s\n%s" % (timeout, cmd, out))
		return result.exit_code, out

	try:
		yield run
	finally:
		try:
			container.remove(force=True)
		except Exception as e:
			print("Failed to remove FIPS test container %s: %s" % (name, e))


def build_package(stack, docker_client, labels, network, packages):
	"""
	Builds the el9 package and the FIPS probe into packages, the same steps as
	the release's el9 build.
	"""
	volumes = {ROOT: {"bind": "/asbench-src", "mode": "ro"},
		packages: {"bind": "/packages", "mode": "rw"}}
	if os.path.isfile(os.path.join(ROOT, ".git")):
		# a git worktree: its .git file points into the main repository's git
		# directory, which the build's git describe needs
		common = subprocess.run(["git", "-C", ROOT, "rev-parse",
			"--path-format=absolute", "--git-common-dir"], check=True,
			capture_output=True, text=True, timeout=60).stdout.strip()
		volumes[common] = {"bind": common, "mode": "ro"}

	build = stack.enter_context(rhel_container(docker_client, "build", labels,
			network, volumes))
	# a script of its own, so that set -e stops it at the first failure: bash
	# ignores -e in a command list joined with || or &&
	rc, out = build("cat > /tmp/build.sh <<'EOF'\n"
			"set -euo pipefail\n"
			"cp -a /asbench-src /build\n"
			"cd /build\n"
			"source .github/bin/install_deps.sh\n"
			"install_deps_el9\n"
			# install_libuv leaves the shell in /
			"cd /build\n"
			# the copy isn't owned by root, which git otherwise refuses
			"git config --global --add safe.directory '*'\n"
			"export ENV_DISTRO=el9 BUILD_DISTRO=el9 BUILD_VERSION=" +
				PACKAGE_VERSION + "\n"
			"source .github/bin/build_package.sh\n"
			"build_packages\n"
			"cp /tmp/output/el9/*.rpm /packages/\n"
			"gcc -o /packages/fips_probe /build/src/test/fips/fips_probe.c "
				"-lcrypto\n"
			"chmod a+r /packages/*\n"
			"EOF\n"
			# bounded inside, so that the tail still runs on a timeout
			"timeout 900 bash /tmp/build.sh >/tmp/build.log 2>&1; rc=$?\n"
			"[ $rc -eq 0 ] || tail -60 /tmp/build.log\n"
			"exit $rc", timeout=960)
	assert(rc == 0), "building the el9 package failed:\n%s" % out


def install_package(stack, docker_client, labels, network, packages, work):
	"""
	A clean client container with the el9 package installed, and the version
	of openssl-libs it came with. Its OpenSSL is the image's, as a user's host
	would be, and installing the package must not change it.
	"""
	run = stack.enter_context(rhel_container(docker_client, "client", labels,
			network, {packages: {"bind": "/packages", "mode": "ro"},
				work: {"bind": "/certs", "mode": "ro"}}))
	rc, image_openssl = run("rpm -q openssl-libs")
	assert(rc == 0), image_openssl
	rc, out = run("timeout 300 dnf -y install --setopt=install_weak_deps=False "
			"/packages/aerospike-asbench-*.rpm >/tmp/install.log 2>&1 || "
			"{ tail -40 /tmp/install.log; exit 1; }", timeout=360)
	assert(rc == 0), "installing the el9 package failed:\n%s" % out
	return run, image_openssl.strip()


def add_users(stack, server, port):
	"""
	Creates the PKI and password users, and returns a client logged in as the
	password user, to read back what the tests write.
	"""
	admin = enterprise.connect(port, server, "admin", "admin")
	try:
		admin.admin_create_user(PKI_USER, "unused-" + PASSWORD, ["read-write"])
		admin.admin_create_user(PASSWORD_USER, PASSWORD, ["read-write"])
	finally:
		admin.close()

	reader = enterprise.connect(port, server, PASSWORD_USER, PASSWORD)
	stack.callback(reader.close)
	return reader


@pytest.fixture(scope="module")
def cluster():
	"""
	The el9 asbench package, built as the release builds it and installed in a
	clean RHEL 9 container that keeps its own OpenSSL, and a TLS Enterprise node
	that requires client certificates.
	"""
	key = enterprise.feature_key("FIPS tests")
	docker_client = docker.from_env()
	remove_leftovers(docker_client)
	labels = {OWNER_LABEL: str(os.getpid())}

	# closes everything in reverse, and keeps going when a step fails
	with contextlib.ExitStack() as stack:
		work = tempfile.mkdtemp(prefix="asbench-fips-")
		stack.callback(shutil.rmtree, work, ignore_errors=True)
		packages = tempfile.mkdtemp(prefix="asbench-fips-pkg-")
		stack.callback(shutil.rmtree, packages, ignore_errors=True)
		os.chmod(work, 0o755)
		os.chmod(packages, 0o777)

		make_certs(work)
		port = free_port()
		write(os.path.join(work, "aerospike.conf"), SERVER_CONF.format(
			port=port, tls_port=TLS_PORT, tls_name=TLS_NAME, namespace=NAMESPACE))

		network = docker_client.networks.create("asbench-fips-%d" % os.getpid(),
				labels=labels)
		stack.callback(quietly, network.remove, "network")
		enterprise.pull(docker_client, RHEL_IMAGE, RHEL_DIGEST)

		# the node starts while the package builds
		server = stack.enter_context(enterprise.node(docker_client,
				"asbench-fips-server-%d" % os.getpid(), work, "/opt/work", [port],
				key, labels, network=network.name))
		build_package(stack, docker_client, labels, network.name, packages)
		reader = add_users(stack, server, port)

		server.reload()
		server_ip = server.attrs["NetworkSettings"]["Networks"][network.name][
			"IPAddress"]
		run, image_openssl = install_package(stack, docker_client, labels,
				network.name, packages, work)

		def tls(key="%s-key.pem" % PKI_USER):
			return ("-h %s:%s:%d --tls-enable --tls-cafile /certs/ca.pem "
					"--tls-certfile /certs/%s.pem --tls-keyfile /certs/%s" %
					(server_ip, TLS_NAME, TLS_PORT, PKI_USER, key))

		def asbench(args, fips=True, key=None):
			set_name = "fips_" + uuid.uuid4().hex[:8]
			rc, out = run("asbench %s -n %s -s %s -k %d -w I -z 1 %s </dev/null"
					% (tls(key) if key else tls(), NAMESPACE, set_name, KEYS, args),
					fips=fips)
			return rc, out, set_name

		def records(set_name):
			return len(reader.query(NAMESPACE, set_name).results())

		yield types.SimpleNamespace(run=run, asbench=asbench, records=records,
				image_openssl=image_openssl)


def test_forced_fips_mode_is_enforced(cluster):
	"""
	Guards the other tests: with OPENSSL_FORCE_FIPS_MODE, the container's
	OpenSSL uses its FIPS provider, which serves SHA-256 and refuses MD5.
	"""
	rc, out = cluster.run("/packages/fips_probe", fips=True)
	assert(rc == 0), out
	assert(out.strip() == "fips=1 fips_provider=yes sha256=yes md5=no"), out

	rc, out = cluster.run("/packages/fips_probe")
	assert(rc == 0), out
	assert("fips=0" in out and "md5=yes" in out), out


def test_the_package_installs_in_fips_mode(cluster):
	"""
	The fixture installs it without FIPS mode, where rpm can check MD5 file
	digests. In FIPS mode it can't, and the install stops.
	"""
	rc, out = cluster.run("rpm -U --replacepkgs /packages/aerospike-asbench-*.rpm",
			fips=True)
	assert(rc == 0), out


def test_the_package_keeps_the_hosts_openssl(cluster):
	"""
	The package declares openssl-libs without installing or upgrading it, so
	asbench runs on the OpenSSL the image came with (3.2.2 on UBI 9.6).
	"""
	rc, out = cluster.run("rpm -q openssl-libs")
	assert(rc == 0), out
	assert(out.strip() == cluster.image_openssl), out

	rc, out = cluster.run("rpm -q --requires aerospike-asbench")
	assert(rc == 0), out
	assert("openssl-libs" in out.split()), out


def test_asbench_loads_the_hosts_openssl(cluster):
	rc, out = cluster.run("ldd /opt/aerospike/bin/asbench")
	assert(rc == 0), out
	assert("libssl.so.3 => /lib64/libssl.so.3" in out or
			"libssl.so.3 => /usr/lib64/libssl.so.3" in out), out
	assert("libcrypto.so.3 => /lib64/libcrypto.so.3" in out or
			"libcrypto.so.3 => /usr/lib64/libcrypto.so.3" in out), out
	# the event library is linked in, as in every package
	assert("libuv" not in out), out

	rc, out = cluster.run("rpm -qf --qf '%{NAME}\\n' "
			"$(readlink -f /lib64/libssl.so.3) $(readlink -f /lib64/libcrypto.so.3)")
	assert(rc == 0), out
	assert(out.split() == ["openssl-libs", "openssl-libs"]), out


@pytest.mark.parametrize("mode", ["", "--async"], ids=["sync", "async"])
def test_pki_login_writes_over_tls(cluster, mode):
	"""
	In FIPS mode, a PKI login writes over TLS 1.3, which the server allows and
	asbench offers by default.
	"""
	rc, out, set_name = cluster.asbench("--auth PKI --tls-log-session-info " +
			mode)

	assert(rc == 0), out
	assert(cluster.records(set_name) == KEYS), out
	assert("TLS version: TLSv1.3" in out), out
	assert("TLS version: TLSv1.2" not in out), out


def test_password_login_to_a_server_not_in_fips_mode(cluster):
	"""
	FIPS mode on asbench's side doesn't stop a password login to a server that
	isn't in FIPS mode, as this one isn't. A server in FIPS mode refuses
	password logins, so there only PKI and LDAP logins work.
	"""
	rc, out, set_name = cluster.asbench("-U %s -P %s" % (PASSWORD_USER, PASSWORD))

	assert(rc == 0), out
	assert(cluster.records(set_name) == KEYS), out


def test_pkcs8_encrypted_key_logs_in(cluster):
	rc, out, set_name = cluster.asbench("--auth PKI --tls-keyfile-password=" +
			KEY_PASSWORD, key="%s-key-pkcs8.pem" % PKI_USER)

	assert(rc == 0), out
	assert(cluster.records(set_name) == KEYS), out


def test_traditional_encrypted_key_is_refused(cluster):
	"""
	The traditional PEM format derives its key with MD5, which FIPS mode
	refuses: such a key must be converted to PKCS#8. It works without FIPS mode.
	"""
	rc, out, set_name = cluster.asbench("--auth PKI --tls-keyfile-password=" +
			KEY_PASSWORD, key="%s-key-traditional.pem" % PKI_USER)

	assert(rc != 0), out
	assert("unsupported" in out), out
	assert(cluster.records(set_name) == 0), out

	rc, out, set_name = cluster.asbench("--auth PKI --tls-keyfile-password=" +
			KEY_PASSWORD, key="%s-key-traditional.pem" % PKI_USER, fips=False)

	assert(rc == 0), out
	assert(cluster.records(set_name) == KEYS), out


def test_tls_refuses_a_cipher_fips_does_not_approve(cluster):
	rc, out, set_name = cluster.asbench("--auth PKI --tls-protocols TLSv1.2 "
			"--tls-cipher-suite " + NON_FIPS_CIPHER)

	assert(rc != 0), out
	assert("no compatible cipher found" in out), out
	assert(cluster.records(set_name) == 0), out


def test_the_same_cipher_writes_without_fips_mode(cluster):
	"""
	Guards the refusal above: the server itself accepts the cipher.
	"""
	rc, out, set_name = cluster.asbench("--auth PKI --tls-protocols TLSv1.2 "
			"--tls-cipher-suite " + NON_FIPS_CIPHER, fips=False)

	assert(rc == 0), out
	assert(cluster.records(set_name) == KEYS), out
