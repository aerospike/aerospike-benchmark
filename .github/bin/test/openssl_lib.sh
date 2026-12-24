#!/usr/bin/env bash
# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0
#
# Shared by test_execute.bats and test_execute.sh: how asbench was installed,
# which OpenSSL it loads, and what its package declares.

# deb or rpm, or nothing when asbench wasn't installed from either
installed_with() {
  if command -v dpkg-query >/dev/null && dpkg-query -W aerospike-asbench >/dev/null 2>&1; then
    echo deb
  elif command -v rpm >/dev/null && rpm -q aerospike-asbench >/dev/null 2>&1; then
    echo rpm
  fi
}

# One "<library> <path>" line for each of libssl and libcrypto asbench loads
loaded_openssl() {
  ldd "$(readlink -f "$(command -v asbench)")" | awk '$1 ~ /^lib(ssl|crypto)\.so/ { print $1, $3 }'
}

# The package that owns a file, or nothing
owning_package() {
  local file
  file="$(readlink -f "$1")"
  case "$(installed_with)" in
    deb) dpkg-query -S "$file" 2>/dev/null | cut -d: -f1 || true ;;
    rpm) rpm -qf --qf '%{NAME}\n' "$file" 2>/dev/null || true ;;
  esac
}

# The package names asbench's package depends on, one per line
declared_dependencies() {
  case "$(installed_with)" in
    deb) dpkg-query -W -f='${Depends}' aerospike-asbench | tr ',|' '\n' | sed -E 's/\(.*\)//; s/^ +//; s/ +$//' ;;
    rpm) rpm -q --requires aerospike-asbench | awk '{ print $1 }' ;;
  esac
}

# Succeeds when asbench was installed from a package. Fails when it wasn't but
# EXPECTED_PACKAGE (deb or rpm) says it should have been, so that a missed
# detection doesn't pass as a skip.
installed_from_package() {
  local kind
  kind="$(installed_with)"
  if [ -n "${EXPECTED_PACKAGE:-}" ] && [ "$kind" != "$EXPECTED_PACKAGE" ]; then
    echo "expected asbench installed from a ${EXPECTED_PACKAGE}, found: ${kind:-none}" >&2
    return 2
  fi
  [ -n "$kind" ]
}
