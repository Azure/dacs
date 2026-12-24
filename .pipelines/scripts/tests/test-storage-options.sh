#!/bin/bash
# Copyright (c) Microsoft Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
build="${BUILD_TYPE}/${BUILD_ARCH}"
archive="bin/$build/native-storage-cache-client/libCacheClientStaticLib.a"
if [[ ! -s "$archive" ]]; then
    echo "Missing native client archive: $archive" >&2
    exit 1
fi

# Reuse the sources fetched by make build, not its CMake cache or targets.
export CMAKE_DEP_INSTALL_DIR=/dependency
deps=(-DFETCHCONTENT_FULLY_DISCONNECTED=ON)
for src in "$PWD/build/$build/_deps/"*-src; do
    name=$(basename "$src" -src)
    deps+=("-DFETCHCONTENT_SOURCE_DIR_${name^^}=$src")
done

work=$(mktemp -d)
trap 'rm -rf -- "${work:?}"' EXIT
export CMAKE_RUNTIME_OUTPUT_DIRECTORY="$work/native"
export CMAKE_LIBRARY_OUTPUT_DIRECTORY="$work/native"
export CMAKE_REMOTE_PUBLISH_DIRECTORY="$work/native"
export CCACHE_DIR="${CCACHE_DIR:-$PWD/.ccache}"
export CCACHE_BASEDIR="$PWD"
export CMAKE_CXX_COMPILER_LAUNCHER=ccache CMAKE_C_COMPILER_LAUNCHER=ccache

check() {
    local option=$1 required=$2 excluded=$3 dir="$work/$1"
    echo "Checking DACS_BUILD_$option=OFF"
    cmake -S . -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
        "${deps[@]}" "-DDACS_BUILD_$option=OFF" >"$work/configure.log" 2>&1 || {
        cat "$work/configure.log" >&2
        exit 1
    }
    ninja -C "$dir" -t targets all >"$work/targets"
    if ! grep -q "^$required:" "$work/targets" || grep -E "^($excluded):" "$work/targets"; then
        echo "Expected $required but not $excluded with DACS_BUILD_$option=OFF" >&2
        exit 1
    fi
}

check TOOLS CacheServer 'PerfClient|GetCacheChunkProperties|dacsfs'
check CACHE_SERVER CacheClientLib 'CacheServer|GetCacheChunkProperties'
check CACHE_CLIENT CacheServer 'CacheClientLib|StorageIntercept|PerfClient|StorageInterceptorClient'
check STORAGE_INTERCEPT PerfClient 'StorageIntercept|StorageInterceptorClient'
check TESTS GetCacheChunkProperties 'StorageUtilsUnitTests|GetCacheChunkPropertiesTest|CacheServerUnitTests'

# Missing test headers only surface when a stray test target compiles.
ninja -C "$work/TESTS" -j"$(nproc)" all
