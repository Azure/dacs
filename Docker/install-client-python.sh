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

readonly version=3.12.16
readonly release=20261215

case "$(dpkg --print-architecture)" in
    amd64)
        arch=x86_64
        sha256=482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad
        ;;
    arm64)
        arch=aarch64
        sha256=377068f63325422b75679c9c1b3f9a73d5630ea545b289cfe4bc6b969dfd1c20
        ;;
    *)
        echo "Unsupported architecture for the client Python runtime" >&2
        exit 1
        ;;
esac

archive="$(mktemp)"
trap 'rm -f "$archive"' EXIT
curl -fsSL --retry 3 \
    "https://github.com/astral-sh/python-build-standalone/releases/download/${release}/cpython-${version}%2B${release}-${arch}-unknown-linux-gnu-install_only_stripped.tar.gz" \
    -o "$archive"
printf '%s  %s\n' "$sha256" "$archive" | sha256sum --check

mkdir -p /opt/client-python
tar -xzf "$archive" -C /opt/client-python --strip-components=1
/opt/client-python/bin/python3 -m ensurepip --default-pip
# Use the client interpreter from SSH sessions without replacing Ubuntu's system Python.
for command in python python3 pip pip3; do
    ln -s "/opt/client-python/bin/$command" "/usr/local/bin/$command"
done
