#!/usr/bin/env bats
# Copyright 2026 Aerospike
# SPDX-License-Identifier: Apache-2.0
#
# Tests for assert_hardening and assert_dynamic_deps in build_package.sh, on a
# fixture tree built with gcc and ar: a target/asbench, its own objects in
# target/obj, and the archives that a stub of the Makefile's list-static-libs
# names. Needs gcc, ar, nm and readelf, as on the ubuntu runners.

setup() {
  SCRIPT="$(cd "$BATS_TEST_DIRNAME/.." && pwd)/build_package.sh"
  cd "$BATS_TEST_TMPDIR"

  # a local buffer and a memcpy of a size the compiler can't see, so stack
  # protection and _FORTIFY_SOURCE both leave references
  cat > lib.c <<'EOF'
#include <string.h>
int lib_fn(const char* s, size_t n) { char b[64]; memcpy(b, s, n); return b[0]; }
EOF
  cat > main.c <<'EOF'
#include <stdio.h>
#include <string.h>
int lib_fn(const char* s, size_t n);
int main(int argc, char** argv) {
  char b[64];
  memcpy(b, argv[0], strlen(argv[0]) % 64);
  printf("%d %s", argc, b);
  return lib_fn(b, (size_t) argc) + b[1];
}
EOF

  mkdir -p target/obj libs
  gcc -g -O2 -fPIC -fstack-protector-strong -D_FORTIFY_SOURCE=2 -c lib.c -o lib.o
  gcc -O2 -fPIC -fno-stack-protector -U_FORTIFY_SOURCE -c lib.c -o bare.o
  printf 'libs/%s.a\n' libyaml libaerospike liblua libuv > libs.txt
  while read -r a; do
    ar rcs "$a" lib.o
  done < libs.txt
}

# build_main <cflags...>: asbench's own object, linked as the Makefile links it
build_main() {
  gcc -O2 -fPIC "$@" -c main.c -o target/obj/main.o
  gcc -pie -Wl,-z,relro,-z,now -Wl,-z,noexecstack -o target/asbench \
    target/obj/main.o lib.o
}

# make's arguments go to make.txt, and its output is libs.txt
run_assert_hardening() {
  run bash -c 'source "$1" && set +xeu +o pipefail
    make() { printf "%s\n" "$@" > make.txt; cat libs.txt; }
    assert_hardening' _ "$SCRIPT"
}

@test "passes a hardened build" {
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  run_assert_hardening
  [ "$status" -eq 0 ]
  # it asks for the libraries of the build that the package gets
  grep -qx list-static-libs make.txt
  grep -qx EVENT_LIB=libuv make.txt
  grep -qx LIBUV_STATIC_PATH=/usr/local/lib make.txt
}

@test "fails when asbench's own code has no stack protection or fortify" {
  # the libraries still bring both references into the binary
  build_main -fno-stack-protector -U_FORTIFY_SOURCE
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"asbench's own code has no stack protection"* ]]
  [[ "$output" == *"asbench's own code has no fortified libc calls"* ]]
}

@test "fails when a library has no stack protection" {
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  rm libs/libyaml.a
  ar rcs libs/libyaml.a bare.o
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"libs/libyaml.a has no stack protection"* ]]
}

@test "fails when only one part of libaerospike.a has no stack protection" {
  # libaerospike.a itself passes, on its other members
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  rm libs/liblua.a
  ar rcs libs/liblua.a bare.o
  cp bare.o lvm.o
  ar rcs libs/libaerospike.a lvm.o
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"libs/liblua.a has no stack protection"* ]]
  [[ "$output" != *"libaerospike.a"* ]]
}

@test "fails when a listed library is missing" {
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  rm libs/libuv.a
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"libs/libuv.a is missing"* ]]
}

@test "fails when the Makefile lists no libraries" {
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  : > libs.txt
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"lists no static libraries"* ]]
}

@test "fails when asbench isn't PIE" {
  gcc -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fno-pic -c main.c \
    -o target/obj/main.o
  gcc -no-pie -Wl,-z,relro,-z,now -o target/asbench target/obj/main.o lib.o
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"asbench isn't a position-independent executable"* ]]
}

# printf is slowed down so that a grep that stops at the first match always
# leaves it writing to a closed pipe, which is an error under pipefail
run_assert_dynamic_deps() {
  ENV_DISTRO=ubuntu24.04 run bash -c 'source "$1" && set +xeu && set -o pipefail
    printf() {
      local format="$1" word
      shift
      for word; do
        builtin printf "$format" "$word" || return
        sleep 0.02
      done
    }
    assert_dynamic_deps' _ "$SCRIPT"
}

@test "accepts allowed dynamic dependencies, however slowly the list is written" {
  build_main
  run_assert_dynamic_deps
  echo "$output"
  [ "$status" -eq 0 ]
  [[ "$output" == *"DT_NEEDED: libc.so.6"* ]]
}

@test "fails on a dynamic dependency that isn't allowed" {
  gcc -shared -fPIC -Wl,-soname,libother.so.1 -o libother.so lib.c
  gcc -O2 -fPIC -c main.c -o target/obj/main.o
  gcc -pie -o target/asbench target/obj/main.o ./libother.so
  run_assert_dynamic_deps
  [ "$status" -ne 0 ]
  [[ "$output" == *"unexpected dynamic dependency libother.so.1"* ]]
  [[ "$output" != *"unexpected dynamic dependency libc.so.6"* ]]
}
