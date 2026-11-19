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

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_CONFIGURATION="${1:-Debug}"
BUILD_ARCH=${BUILD_ARCH:-$(uname -m | sed 's/x86_64/amd64/;s/aarch64/arm64/')}
TEST_NAME="${2:-}"
BUILD_VARIANT=""

# Coverage is opt-in: build instrumented binaries into separate build/coverage
# and bin/coverage trees, then run CTest once against them.
if [[ -n "${COVERAGE_DIR:-}" ]]; then
  mkdir -p "$COVERAGE_DIR/native"
  OUTPUT="$(realpath "$COVERAGE_DIR/native")"
  rm -f "$OUTPUT"/*.profraw "$OUTPUT/coverage.profdata" "$OUTPUT/coverage.lcov"
  BUILD_VARIANT="coverage/"
  export ENABLE_COVERAGE=ON
  bash "$ROOT/.pipelines/scripts/build/build.sh" "$BUILD_CONFIGURATION" "$BUILD_ARCH"
  export LLVM_PROFILE_FILE="$OUTPUT/%p-%m.profraw"
fi

echo "Start running native unit tests"
# Run CTest from the CMake build directory where CTestTestfile.cmake is generated
BUILD_DIR="$ROOT/build/${BUILD_VARIANT}${BUILD_CONFIGURATION}/${BUILD_ARCH}"
echo "PWD = ${BUILD_DIR}"
cd "$BUILD_DIR"

if [[ -n "$TEST_NAME" ]]; then
  export GTEST_FILTER="*${TEST_NAME}*"
fi
test_status=0
ctest --output-on-failure -V --no-tests=error -j -1 || test_status=$?
if [[ -n "$TEST_NAME" ]]; then
  unset GTEST_FILTER
fi

if (( test_status != 0 )); then
  # Tolerate the run where every test is skipped (LastTest.log has 3 lines).
  if [[ -z "${COVERAGE_DIR:-}" ]] && [[ $(wc -l < Testing/Temporary/LastTest.log) -eq 3 ]]; then
    exit 0
  fi
  exit "$test_status"
fi

if [[ -n "${COVERAGE_DIR:-}" ]]; then
  llvm-profdata-14 merge -sparse "$OUTPUT"/*.profraw -o "$OUTPUT/coverage.profdata"
  mapfile -d '' -t binaries < <(find "$ROOT/bin/${BUILD_VARIANT}${BUILD_CONFIGURATION}/$BUILD_ARCH" -type f -executable -print0)
  objects=()
  for binary in "${binaries[@]:1}"; do
    objects+=(-object "$binary")
  done
  llvm-cov-14 export "${binaries[0]}" "${objects[@]}" \
    -instr-profile="$OUTPUT/coverage.profdata" -format=lcov \
    -ignore-filename-regex='(/dependency/|/usr/|/opt/|/_deps/|/tests?/|/stress_tests/|/unittest/|\.tests/|\.pb\.(cc|h)$|Test[^/]*\.(cpp|h)$)' \
    > "$OUTPUT/coverage.lcov"
  # Report normalized repository-relative paths so reports link to source
  # (ccache's CCACHE_BASEDIR leaves paths like build/<variant>/../../src/...).
  python3 - "$ROOT" "$OUTPUT/coverage.lcov" <<'EOF'
import os
import sys

root, report = sys.argv[1:]
with open(report, encoding="utf-8") as handle:
    lines = handle.readlines()
with open(report, "w", encoding="utf-8") as handle:
    for line in lines:
        if line.startswith("SF:"):
            path = os.path.normpath(os.path.join(root, line[3:].rstrip("\n")))
            if path.startswith(root + os.sep):
                path = os.path.relpath(path, root)
            line = f"SF:{path}\n"
        handle.write(line)
EOF
fi

echo "End running native unit tests"
