#!/usr/bin/env bash
# Copyright 2025 Aerospike
# SPDX-License-Identifier: Apache-2.0

set -xeuo pipefail

function assert_dynamic_deps() {
	local allowed="libc.so.6 libm.so.6 libpthread.so.0 libdl.so.2 librt.so.1
		libgcc_s.so.1 libz.so.1 ld-linux-x86-64.so.2 ld-linux-aarch64.so.1"
	if [ "$ENV_DISTRO" = "el8" ]; then
		allowed+=" libssl.so.1.1 libcrypto.so.1.1"
	else
		allowed+=" libssl.so.3 libcrypto.so.3"
	fi

	local lib fail=0
	local needed
	needed=$(readelf -d target/asbench | awk '/\(NEEDED\)/ { gsub(/[][]/, "", $NF); print $NF }')
	echo "asbench DT_NEEDED:" $needed
	for lib in $needed; do
		# a here-string, not a pipe: see assert_hardening
		if ! grep -qxF "$lib" <<<"$(printf '%s\n' $allowed)"; then
			echo "asbench has unexpected dynamic dependency $lib; link it statically or add it to the allowlist and the package depends" >&2
			fail=1
		fi
	done
	return $fail
}

function assert_system_openssl() {
	local lib fail=0
	local needed
	needed=$(readelf -d target/asbench | awk '/\(NEEDED\)/ { gsub(/[][]/, "", $NF); print $NF }')
	for lib in libssl libcrypto; do
		if ! grep -q "^$lib\.so" <<< "$needed"; then
			echo "asbench does not link $lib dynamically; it must load the host's OpenSSL" >&2
			fail=1
		fi
	done

	# awk rather than grep: grep exits 1 when nothing matches, which pipefail
	# turns into a silent stop on el8, where asbench links OpenSSL 1.1
	local above_floor
	above_floor=$(objdump -T target/asbench |
		awk 'match($0, /OPENSSL_3\.[0-9]+/) { v = substr($0, RSTART, RLENGTH); split(v, p, "."); if (p[2] > 0) print v }' |
		sort -u | tr '\n' ' ')
	if [ -n "$above_floor" ]; then
		echo "asbench needs OpenSSL symbols above 3.0 ($above_floor), but its packages accept any OpenSSL 3. Build against OpenSSL 3.0, or declare the minimum in pkg/Makefile and raise the floor here" >&2
		fail=1
	fi

	if [ "$fail" -eq 0 ]; then
		echo "assert_system_openssl: asbench loads the host's OpenSSL"
	fi
	return $fail
}

# assert_stack_protection <name> <file...>: fails, with the name, unless one of
# the object files or archives references stack protection
function assert_stack_protection() {
	if ! grep -q __stack_chk_fail <<<"$(nm -u "${@:2}")"; then
		echo "$1 has no stack protection" >&2
		return 1
	fi
}

# assert_fortified <name> <file...>: the same for the checked libc calls that
# _FORTIFY_SOURCE makes
function assert_fortified() {
	if ! grep -qE '__[a-z0-9_]+_chk\b' <<<"$(nm -u "${@:2}")"; then
		echo "$1 has no fortified libc calls (_FORTIFY_SOURCE)" >&2
		return 1
	fi
}

# Fails unless:
# - asbench is position independent;
# - it resolves and write-protects its relocations at startup (full RELRO);
# - its stack can't be executed;
# - asbench's own objects have stack protection and fortified libc calls;
# - so do the C client's own objects, and each library it links from source.
# Ubuntu's compiler adds most of these by default. EL's, Amazon Linux's and
# Debian's don't, so the Makefile and install_deps.sh set them.
#
# A library passes when any of its members has both, since the compiler adds
# them only where they're needed. Each library is built with one set of flags,
# except libaerospike.a, which also holds the C client's common module, mod-lua
# and Lua. So the Makefile lists their own archives too, and the client's own
# objects, which have no archive to themselves, are checked where they're built.
function assert_hardening() {
	local bin="target/asbench"
	local header segments dynamic libs lib fail=0

	header=$(readelf -hW "$bin")
	segments=$(readelf -lW "$bin")
	dynamic=$(readelf -dW "$bin")

	# here-strings, not pipes: under pipefail, grep -q exiting on the first
	# match can kill the writer with SIGPIPE and fail the check
	if ! grep -qE 'Type: +DYN' <<<"$header"; then
		echo "asbench isn't a position-independent executable" >&2
		fail=1
	fi
	if ! grep -q GNU_RELRO <<<"$segments" || ! grep -qE 'BIND_NOW|Flags:.* NOW' <<<"$dynamic"; then
		echo "asbench isn't linked with full RELRO" >&2
		fail=1
	fi
	if ! grep -qE 'GNU_STACK +.* RW +' <<<"$segments"; then
		echo "asbench's stack is executable" >&2
		fail=1
	fi
	# asbench's own objects: the libraries it links bring their own references
	# to these symbols, whatever asbench's own flags are
	assert_stack_protection "asbench's own code" target/obj/*.o || fail=1
	assert_fortified "asbench's own code" target/obj/*.o || fail=1
	assert_stack_protection "the C client's own code" \
		modules/c-client/target/*/obj/aerospike/*.o || fail=1
	assert_fortified "the C client's own code" \
		modules/c-client/target/*/obj/aerospike/*.o || fail=1

	libs=$(make -s --no-print-directory list-static-libs "${LINK_ARGS[@]}")
	if [ -z "$libs" ]; then
		echo "the Makefile lists no static libraries to check" >&2
		fail=1
	fi
	while IFS= read -r lib; do
		if [ -z "$lib" ]; then
			continue
		elif [ ! -f "$lib" ]; then
			echo "$lib is missing, so its hardening can't be checked" >&2
			fail=1
			continue
		fi
		assert_stack_protection "$lib" "$lib" || fail=1
		# at level 2, the Secret Agent client has no call that _FORTIFY_SOURCE checks
		if [[ "$lib" != */libsecret-agent-client-c.a ]]; then
			assert_fortified "$lib" "$lib" || fail=1
		fi
	done <<<"$libs"
	return $fail
}

# what the package's asbench links: the build and assert_hardening's list of
# libraries take the same ones
LINK_ARGS=(EVENT_LIB=libuv LIBUV_STATIC_PATH=/usr/local/lib)

function build_packages() {
	if [ "${ENV_DISTRO:-}" = "" ]; then
		echo "ENV_DISTRO is not set" >&2
		return 1
	fi
	GIT_DIR=$(git rev-parse --show-toplevel)

	# build
	cd "$GIT_DIR" || exit 1
	echo "build_package.sh version: $(git describe --tags --always --abbrev=9)"
	VERSION=${BUILD_VERSION:-${PKG_VERSION:-$(git describe --tags --always --abbrev=9)}}
	export VERSION
	make clean
	# Pass VERSION explicitly so the embedded TOOL_VERSION matches the package
	# version, even when the git tag hasn't been pushed yet (tag-last pipeline).
	make "${LINK_ARGS[@]}" VERSION="${VERSION}"

	assert_dynamic_deps
	assert_system_openssl
	assert_hardening

	# package
	cd "$GIT_DIR"/pkg || exit 1
	make clean
	echo "building package for $BUILD_DISTRO"

	if [[ $ENV_DISTRO == *"ubuntu"* ]]; then
		make deb
	elif [[ $ENV_DISTRO == *"debian"* ]]; then
		make deb
	elif [[ $ENV_DISTRO == *"el"* ]]; then
		make rpm
	elif [[ $ENV_DISTRO == *"amzn"* ]]; then
		make rpm
	else
		make tar
	fi

	mkdir -p /tmp/output/"$ENV_DISTRO"
	cp -a "$GIT_DIR"/pkg/target/* /tmp/output/"$ENV_DISTRO"
}
