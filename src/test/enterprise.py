# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0

"""
Enterprise server nodes for the tests that need one: the TLS tests and the
secured Secret Agent tests in integration/, and the FIPS tests in fips/. They
share the feature key check, the image, and a single node in a container.
"""
import contextlib
import os
import time

import aerospike
import pytest

# Test images are pulled by digest: the node gets the feature key, and a tag
# can be moved to another image, a digest can't. Each digest is the multi-arch
# index of the tag named next to it. To move to another tag, take the index
# digest from Docker Hub, as "Digest" on the tag's page or from
#   curl -fsSL https://hub.docker.com/v2/repositories/<image>/tags/<tag> | jq -r .digest
# and update the tag and the digest together.
SERVER_IMAGE = "aerospike/aerospike-server-enterprise"
# the first release whose nodes accept TLS 1.3 (SERVER-2417)
SERVER_TAG = "8.2.1.0"
SERVER_DIGEST = "sha256:62ff78b0d89f1a479ddec88361d053c4947ca735566ec98fbd9b682aa4c5eb9d"
READY_TIMEOUT = 60


def feature_key(purpose):
	"""
	The feature key from FEATKEY, base64 encoded. Without it the tests are
	skipped, or fail when CI is set.
	"""
	key = "".join(os.environ.get("FEATKEY", "").split())

	if not key:
		if os.environ.get("CI"):
			pytest.fail("FEATKEY must be set in CI: export FEATKEY=$(base64 < "
					"features.conf)")
		pytest.skip("FEATKEY is not set: export FEATKEY=$(base64 < "
				"features.conf) to run the %s" % purpose)

	return key


def ref(image, digest):
	"""
	The reference that pulls image by digest.
	"""
	return "%s@%s" % (image, digest)


def pull(docker_client, image=SERVER_IMAGE, digest=SERVER_DIGEST):
	"""
	Pulls image by digest, unless it's already here.
	"""
	try:
		docker_client.images.get(ref(image, digest))
	except Exception:
		docker_client.images.pull(ref(image, digest))


def cluster_stable(client):
	keys = set()
	for err, resp in client.info_all("cluster-stable:size=1").values():
		value = (resp or "").split("\t", 1)[-1].strip()
		keys.add(None if err or not value or value.upper().startswith("ERROR")
				else value)
	return len(keys) == 1 and None not in keys


@contextlib.contextmanager
def node(docker_client, name, work, conf_dir, ports, key, labels,
		network=None):
	"""
	Runs a single Enterprise node from work/aerospike.conf, with work mounted
	read-only at conf_dir and each of ports published on 127.0.0.1, and
	removes it however the block ends.
	"""
	pull(docker_client)
	container = docker_client.containers.run(
			ref(SERVER_IMAGE, SERVER_DIGEST),
			command="/usr/bin/asd --foreground --config-file "
				"%s/aerospike.conf" % conf_dir,
			name=name,
			ports={"%d/tcp" % port: ("127.0.0.1", port) for port in ports},
			volumes={work: {"bind": conf_dir, "mode": "ro"}},
			environment={"FEATURES": key},
			labels=labels,
			network=network,
			detach=True)

	try:
		yield container
	finally:
		try:
			container.remove(force=True)
		except Exception as e:
			print("Failed to remove Enterprise node %s: %s" % (name, e))


def connect(port, container, user=None, password=None, ready=cluster_stable):
	"""
	A client on the node's clear-text port once ready(client) is true, which
	by default waits for a stable cluster. Fails if the node stops or isn't
	ready within READY_TIMEOUT.
	"""
	config = {"hosts": [("127.0.0.1", port)]}
	if user is not None:
		config.update(user=user, password=password)
	deadline = time.time() + READY_TIMEOUT
	client = None

	while True:
		try:
			client = client or aerospike.client(config).connect()
			if ready(client):
				return client
		except Exception:
			container.reload()
			if container.status != "running":
				raise RuntimeError("Enterprise node on port %d stopped:\n%s" %
						(port, container.logs().decode(errors="replace")))

		# checked on every pass, also when the client connects but the node
		# never becomes ready
		if time.time() > deadline:
			if client is not None:
				client.close()
			raise RuntimeError("Enterprise node on port %d not ready:\n%s" %
					(port, container.logs().decode(errors="replace")))
		time.sleep(0.5)
