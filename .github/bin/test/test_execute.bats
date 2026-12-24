#!/usr/bin/env bats
# Copyright 2025 Aerospike
# SPDX-License-Identifier: Apache-2.0
#
# Post-install smoke tests, run against an INSTALLED asbench.
#
# The version test compares what the installed binary reports against the
# repo's VERSION file, both the Version and the Build line. A package labelled
# with one version but carrying a binary stamped with another (a build that
# loses VERSION and falls back to `git describe`, or a stale rc binary in a
# later rc's package) fails here, in this repo's own CI, instead of downstream
# in the aerospike-tools bundle.
#
# Set EXPECTED_VERSION to verify a package built from a revision other than
# the checkout the tests run from; it still has to agree with the VERSION
# file on MAJOR.MINOR.PATCH. Set EXPECTED_PACKAGE to deb or rpm to fail, not
# skip, the OpenSSL checks when asbench wasn't installed from that package.

setup() {
  REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../../.." && pwd)"
  VERSION_FILE="$REPO_ROOT/VERSION"
  load "$BATS_TEST_DIRNAME/version_lib.sh"
  load "$BATS_TEST_DIRNAME/openssl_lib.sh"
}

# Skips where asbench wasn't installed from a package, as on macOS and in the
# Docker shim. With EXPECTED_PACKAGE set, as on the Linux legs, fails instead.
require_package() {
  local rc=0
  installed_from_package || rc=$?
  [ "$rc" -ne 2 ] || return 1
  [ "$rc" -eq 0 ] || skip "asbench was not installed from a deb or rpm"
}

@test "can run asbench" {
  run asbench --help
  [ "$status" -eq 0 ]
}

@test "asbench reports version" {
  run asbench --version
  [ "$status" -eq 0 ]
}

@test "asbench reports the version from the VERSION file" {
  local expected
  expected="$(expected_version "$VERSION_FILE")"

  run asbench --version
  [ "$status" -eq 0 ]
  echo "expected (from $expected):"
  expected_version_lines "$expected"
  echo "reported:"
  echo "$output"
  assert_version_output "$output" "$expected"
}

@test "asbench loads OpenSSL from a host package" {
  require_package

  run loaded_openssl
  echo "$output"
  [ "$status" -eq 0 ]
  grep -q '^libssl\.so' <<< "$output"
  grep -q '^libcrypto\.so' <<< "$output"

  local lib path owner
  while read -r lib path; do
    owner="$(owning_package "$path")"
    echo "$lib -> $path (${owner:-no package})"
    [ -n "$owner" ]
    [ "$owner" != aerospike-asbench ]
  done <<< "$output"
}

@test "the asbench package declares the OpenSSL it loads" {
  require_package

  local declared loaded
  declared="$(declared_dependencies)"
  loaded="$(loaded_openssl)"
  echo "declared: $(tr '\n' ' ' <<< "$declared")"
  [ -n "$loaded" ]

  local lib path owner
  while read -r lib path; do
    owner="$(owning_package "$path")"
    echo "$lib comes from ${owner:-no package}"
    [ -n "$owner" ]
    grep -qxF "$owner" <<< "$declared"
  done <<< "$loaded"
}
