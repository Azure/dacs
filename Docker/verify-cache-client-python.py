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

"""Verify the cache test client's preinstalled Python runtime without network access.

Usage: verify-cache-client-python.py LOCK_FILE [LOCK_FILE ...]

Checks that python3 is the preinstalled virtualenv, every package in the lock
files is installed at its locked version (and nothing else is), scenario
dependencies import and work, and neither pip nor a superseded setuptools
remains anywhere in the image.
"""

import importlib.metadata
from pathlib import Path
import re
import shutil
import subprocess
import sys

VENV = Path("/opt/cache-client-python")
MINIMUM_SETUPTOOLS = (84, 1, 0)
PIN = re.compile(r"^([A-Za-z0-9][A-Za-z0-9._-]*)(?:\[[^\]]*\])?==(\S+)")
PIP_ARTIFACT = re.compile(r"pip(?:\d+(?:\.\d+)*)?(?:[-_.].*)?")
SETUPTOOLS_ARTIFACT = re.compile(r"setuptools(?:-\d.*)?")
PIP_PROBE = "import importlib.util, sys; sys.exit(importlib.util.find_spec('pip') is not None)"


def canonical(name):
    return re.sub(r"[-_.]+", "-", name).lower()


def release(version):
    return tuple(int(part) for part in re.findall(r"\d+", version.split("+")[0])[:3])


def find_artifacts(roots, pattern):
    return sorted({
        path
        for root in roots
        for path in root.rglob("*")
        if pattern.fullmatch(path.name)
    })


def verify_interpreter():
    if Path(sys.prefix).resolve() != VENV:
        raise RuntimeError(f"python3 must be {VENV}/bin/python3, got prefix {sys.prefix}")
    python3 = shutil.which("python3")
    if python3 is None or Path(python3).parent != VENV / "bin":
        raise RuntimeError(f"python3 on PATH must resolve to {VENV}/bin, got {python3}")


def verify_locked_versions(lock_files):
    locked = {}
    for lock_file in lock_files:
        for line in Path(lock_file).read_text().splitlines():
            match = PIN.match(line)
            if match:
                locked[canonical(match.group(1))] = match.group(2)
    if not locked:
        raise RuntimeError("No pinned packages found in lock files")

    installed = {
        canonical(dist.metadata["Name"]): dist.version
        for dist in importlib.metadata.distributions()
    }
    mismatched = [
        f"{name} (locked {version}, installed {installed.get(name, 'missing')})"
        for name, version in sorted(locked.items())
        if installed.get(name) != version
    ]
    if mismatched:
        raise RuntimeError("Installed packages do not match lock files: " + ", ".join(mismatched))
    unexpected = sorted(set(installed) - set(locked))
    if unexpected:
        raise RuntimeError("Packages installed outside the lock files: " + ", ".join(unexpected))


def verify_no_installer(roots):
    # Probe in a child interpreter: resolving "pip" in-process trips setuptools'
    # distutils shim (_distutils_hack disables itself when pip is imported).
    if subprocess.run([sys.executable, "-c", PIP_PROBE], check=False).returncode != 0:
        raise RuntimeError("pip must not be importable in the runtime image")
    remaining = find_artifacts(roots, PIP_ARTIFACT)
    if remaining:
        raise RuntimeError("Installer artifacts remain: " + ", ".join(map(str, remaining)))


def verify_setuptools(roots):
    import setuptools

    version = importlib.metadata.version("setuptools")
    if release(version) < MINIMUM_SETUPTOOLS:
        raise RuntimeError(f"setuptools {version} is older than the required standalone release")
    package = Path(setuptools.__file__).resolve().parent
    if VENV not in package.parents:
        raise RuntimeError(f"setuptools must come from {VENV}, got {package}")
    distribution = Path(importlib.metadata.distribution("setuptools")._path).resolve()
    stale = [
        path
        for path in find_artifacts(roots, SETUPTOOLS_ARTIFACT)
        if path.resolve() not in (package, distribution)
        and package not in path.resolve().parents
    ]
    if stale:
        raise RuntimeError("Superseded setuptools copies remain: " + ", ".join(map(str, stale)))
    return version


def verify_scenario_dependencies():
    import azure.identity  # noqa: F401
    import azure.storage.blob  # noqa: F401
    import blobfile  # noqa: F401
    import boostedblob  # noqa: F401
    import filelock  # noqa: F401
    from huggingface_hub import HfApi, hf_hub_download, snapshot_download  # noqa: F401
    import mpi4py

    mpi4py.rc.initialize = False
    from mpi4py import MPI
    import numpy
    import pytest  # noqa: F401
    from runai_model_streamer import FileChunks, FileStreamer  # noqa: F401
    import torch

    streamer_versions = {
        package: importlib.metadata.version(package)
        for package in ("runai-model-streamer", "runai-model-streamer-azure")
    }
    if len(set(streamer_versions.values())) != 1:
        raise RuntimeError(f"Run:AI Model Streamer packages must match: {streamer_versions}")
    if torch.version.cuda is not None:
        raise RuntimeError(f"Expected CPU-only torch, got CUDA {torch.version.cuda}")
    tensor = torch.from_numpy(numpy.arange(4, dtype=numpy.float32))
    if tensor.device.type != "cpu" or tensor.tolist() != [0.0, 1.0, 2.0, 3.0]:
        raise RuntimeError("Run:AI's CPU tensor conversion failed")
    if MPI.Get_version()[0] < 3:
        raise RuntimeError("MPI 3 or later is required")


def main(lock_files):
    if not lock_files:
        raise SystemExit(__doc__)
    roots = {Path(sys.prefix).resolve(), Path(sys.base_prefix).resolve()}
    verify_interpreter()
    verify_locked_versions(lock_files)
    verify_no_installer(roots)
    setuptools_version = verify_setuptools(roots)
    verify_scenario_dependencies()
    print(
        "Cache client Python runtime verified: locked packages installed, "
        f"standalone setuptools {setuptools_version}, pip and its vendor tree absent."
    )


if __name__ == "__main__":
    main(sys.argv[1:])
