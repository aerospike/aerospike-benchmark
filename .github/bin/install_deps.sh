#!/usr/bin/env bash
# Copyright 2025 Aerospike
# SPDX-License-Identifier: Apache-2.0

set -xeuo pipefail

export FPM_VERSION="1.17.0"

DEBIAN_DEPS="libtool automake autoconf m4 cmake make gcc g++ build-essential zlib1g-dev libssl-dev libyaml-dev ruby-dev curl git rsync"
UBUNTU_DEPS="libtool automake autoconf m4 cmake make gcc g++ build-essential zlib1g-dev libssl-dev libyaml-dev ruby-dev curl git rsync"
FPM_DEPS_DEBIAN="ruby-rubygems rpm binutils"
FPM_DEPS_UBUNTU_2004="ruby rpm binutils"
FPM_DEPS_UBUNTU="ruby-rubygems rpm binutils"
# RHEL dependencies (no curl - UBI images have curl-minimal pre-installed which conflicts)
REDHAT_DEPS="libtool automake autoconf m4 cmake make gcc gcc-c++ zlib zlib-devel openssl-devel libyaml-devel ruby-devel git rsync"
FPM_DEPS_EL8="ruby rubygems redhat-rpm-config rpm-build"
FPM_DEPS_EL="ruby rpmdevtools"

# The packages link libuv statically. It is pinned by commit, since a tag can
# move, and built position independent, which the PIE asbench needs, with the
# same hardening flags as asbench's own code. As in the Makefile, the
# compiler's own _FORTIFY_SOURCE level is kept where it has one.
function install_libuv() {
	local defs fortify=
	defs=$(cc -O2 -dM -E - </dev/null)
	grep -q _FORTIFY_SOURCE <<<"$defs" || fortify=-D_FORTIFY_SOURCE=2

	cd /opt
	git clone https://github.com/libuv/libuv
	cd libuv
	git checkout 988f2bfc4defb9a85a536a3e645834c161143ee0 # v1.43.0
	sh autogen.sh
	./configure --enable-static --disable-shared --with-pic \
		CFLAGS="-O2 -fstack-protector-strong $fortify"
	make
	make install
	cd /
}

function install_deps_debian12() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $DEBIAN_DEPS $FPM_DEPS_DEBIAN
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_debian13() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $DEBIAN_DEPS $FPM_DEPS_DEBIAN
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_ubuntu20.04() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $UBUNTU_DEPS $FPM_DEPS_UBUNTU_2004
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_ubuntu22.04() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $UBUNTU_DEPS $FPM_DEPS_UBUNTU
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_ubuntu24.04() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $UBUNTU_DEPS $FPM_DEPS_UBUNTU
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_ubuntu26.04() {
	rm -rf /var/lib/apt/lists/*
	apt-get clean
	apt-get update -o Acquire::Retries=5
	apt-get install -y --no-install-recommends $UBUNTU_DEPS $FPM_DEPS_UBUNTU
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	apt-get clean
	rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/*
}

function install_deps_el8() {
	dnf -y update
	dnf module enable -y ruby:2.7
	dnf -y install $REDHAT_DEPS $FPM_DEPS_EL8
	gem install --no-document fpm -v "$FPM_VERSION"
	install_libuv
	dnf clean all
}

function install_deps_el9() {
	dnf -y update
	dnf -y install $REDHAT_DEPS $FPM_DEPS_EL
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	dnf clean all
}

function install_deps_el10() {
	dnf -y update
	dnf -y install $REDHAT_DEPS $FPM_DEPS_EL
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	dnf clean all
}

function install_deps_amzn2023() {
	dnf -y update
	dnf -y install $REDHAT_DEPS $FPM_DEPS_EL
	gem install fpm -v "$FPM_VERSION"
	install_libuv
	dnf clean all
}
