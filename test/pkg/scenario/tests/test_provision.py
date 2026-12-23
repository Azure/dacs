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

from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import sys
import types
import unittest
from unittest.mock import Mock, patch


PROVISION_SCRIPT = Path(__file__).resolve().parents[1] / "workloads" / "provision.py"


class ProvisionTests(unittest.TestCase):
    def test_existing_model_data_does_not_require_huggingface(self):
        blobfile = types.ModuleType("blobfile")
        blobfile.listdir = Mock(return_value=["model.safetensors"])
        blobfile.stat = Mock(return_value=types.SimpleNamespace(size=1024))
        output = StringIO()
        with patch.dict(
            sys.modules, {"huggingface_hub": None, "blobfile": blobfile}
        ), patch("subprocess.check_call") as install, redirect_stdout(output):
            runpy.run_path(str(PROVISION_SCRIPT), run_name="__main__")
        self.assertIn("Data provisioning: SKIPPED (already exists)", output.getvalue())
        install.assert_not_called()

    def test_missing_dependency_requests_rebuilt_image(self):
        blobfile = types.ModuleType("blobfile")
        blobfile.listdir = Mock(return_value=[])
        output = StringIO()
        with patch.dict(
            sys.modules, {"huggingface_hub": None, "blobfile": blobfile}
        ), patch("subprocess.check_call") as install, redirect_stdout(output):
            with self.assertRaises(SystemExit) as error:
                runpy.run_path(str(PROVISION_SCRIPT), run_name="__main__")
        self.assertEqual(error.exception.code, 1)
        self.assertIn("rebuilt cache-test-client image", output.getvalue())
        self.assertIn("runtime package installation is disabled", output.getvalue())
        install.assert_not_called()


if __name__ == "__main__":
    unittest.main()
