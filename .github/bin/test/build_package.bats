#!/usr/bin/env bats
#
# Tests for assert_hardening in build_package.sh, on a fixture tree built with
# gcc and ar: a target/asbench, its own objects in target/obj, and the six
# archives assert_hardening reads. Needs gcc, ar, nm and readelf, as on the
# ubuntu runners.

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

  mkdir -p target/obj target/lib modules/c-client/target/x/lib \
    modules/secret-agent-client/target/x/lib modules/jansson/build/lib libuv
  gcc -g -O2 -fPIC -fstack-protector-strong -D_FORTIFY_SOURCE=2 -c lib.c -o lib.o
  for a in modules/c-client/target/x/lib/libaerospike.a \
    modules/secret-agent-client/target/x/lib/libsecret-agent-client-c.a \
    modules/jansson/build/lib/libjansson.a target/lib/libyaml.a \
    target/lib/libcyaml.a libuv/libuv.a; do
    ar rcs "$a" lib.o
  done
}

# build_main <cflags...>: asbench's own object, linked as the Makefile links it
build_main() {
  gcc -O2 -fPIC "$@" -c main.c -o target/obj/main.o
  gcc -pie -Wl,-z,relro,-z,now -Wl,-z,noexecstack -o target/asbench \
    target/obj/main.o lib.o
}

run_assert_hardening() {
  run bash -c 'source "$1" && set +xeu +o pipefail && LIBUV_STATIC_PATH=libuv && assert_hardening' \
    _ "$SCRIPT"
}

@test "passes a hardened build" {
  build_main -fstack-protector-strong -D_FORTIFY_SOURCE=2
  run_assert_hardening
  [ "$status" -eq 0 ]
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
  gcc -O2 -fPIC -fno-stack-protector -U_FORTIFY_SOURCE -c lib.c -o bare.o
  rm target/lib/libyaml.a
  ar rcs target/lib/libyaml.a bare.o
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"target/lib/libyaml.a has no stack protection"* ]]
}

@test "fails when asbench isn't PIE" {
  gcc -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fno-pic -c main.c \
    -o target/obj/main.o
  gcc -no-pie -Wl,-z,relro,-z,now -o target/asbench target/obj/main.o lib.o
  run_assert_hardening
  [ "$status" -ne 0 ]
  [[ "$output" == *"asbench isn't a position-independent executable"* ]]
}
