#!/usr/bin/env bash
# Build and install mongo-cxx-driver.
#
# Why a script: the C driver (libmongoc) is packaged on Ubuntu, but the C++
# driver is not packaged anywhere useful, and FetchContent'ing it into our build
# tree drags its own install rules and CMake-policy requirements into ours. A
# one-time out-of-tree build into a prefix keeps our CMake simple, and CI can
# cache the result.
#
# Version pinning matters: mongocxx checks the libmongoc version it is built
# against. r3.10.x pairs with libmongoc 1.25-1.27; r3.11+ requires 1.28+, which
# is newer than Ubuntu 24.04 ships. Bump both together or not at all.
#
# Usage:  tools/install_mongocxx.sh [prefix]     (default /usr/local)

set -euo pipefail

MONGOCXX_VERSION="${MONGOCXX_VERSION:-r3.10.2}"
PREFIX="${1:-/usr/local}"
BUILD_ROOT="${BUILD_ROOT:-$(mktemp -d)}"
JOBS="${JOBS:-$(nproc)}"

echo "mongo-cxx-driver ${MONGOCXX_VERSION} -> ${PREFIX}"

# Already installed and usable? Then do nothing - this script runs in CI on
# every build and a cached prefix should short-circuit it.
if PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig:${PREFIX}/lib64/pkgconfig" \
       pkg-config --exists libmongocxx 2>/dev/null; then
    installed="$(PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig:${PREFIX}/lib64/pkgconfig" \
        pkg-config --modversion libmongocxx)"
    echo "already installed: libmongocxx ${installed}"
    exit 0
fi

if ! pkg-config --exists libmongoc-1.0; then
    echo "error: libmongoc-1.0 not found. Install libmongoc-dev first." >&2
    exit 1
fi
echo "using system libmongoc $(pkg-config --modversion libmongoc-1.0)"

git clone --depth 1 --branch "${MONGOCXX_VERSION}" \
    https://github.com/mongodb/mongo-cxx-driver.git \
    "${BUILD_ROOT}/mongo-cxx-driver"

cmake -S "${BUILD_ROOT}/mongo-cxx-driver" -B "${BUILD_ROOT}/build" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
    -DCMAKE_CXX_STANDARD=20 \
    -DBUILD_VERSION="${MONGOCXX_VERSION#r}" \
    -DENABLE_TESTS=OFF \
    -DBUILD_SHARED_LIBS=ON \
    -DMONGOCXX_OVERRIDE_DEFAULT_INSTALL_PREFIX=OFF

cmake --build "${BUILD_ROOT}/build" -j"${JOBS}"

# mongocxx's install rules write mongocxx_install_manifest.txt into the CURRENT
# directory, not into the build tree, so installing from the repository root
# drops a 300-line generated file next to the source. Run it from the scratch
# directory instead.
( cd "${BUILD_ROOT}" && cmake --install "${BUILD_ROOT}/build" )

if [[ "${PREFIX}" == /usr/local ]] && command -v ldconfig >/dev/null; then
    ldconfig
fi

echo "installed libmongocxx to ${PREFIX}"
