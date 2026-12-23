/*
--------------------------------------------------------------------------------------------------------------------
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
# Scenario job dependency regression tests
# --------------------------------------------------------------------------------------------------------------------
*/
package scenario

import (
	"context"
	"strings"
	"testing"
)

func TestScenarioJobsUsePreinstalledDependencies(t *testing.T) {
	for method := range methodScriptFile {
		t.Run(string(method), func(t *testing.T) {
			runner := ModelLoadingRunner{
				Config: ModelLoadingConfig{Namespace: "test", TestImage: "cache-test-client:test"},
				Scale:  ScaleProfile{Name: "1B"},
				Method: method,
				Cache:  NoCache,
			}
			job, err := runner.buildJob(context.Background(), "test-model-loading")
			if err != nil {
				t.Fatal(err)
			}
			script := strings.Join(job.Spec.Template.Spec.Containers[0].Args, "\n")
			for _, installer := range []string{"pip3 install", "pip install", `"pip", "install"`, "download.pytorch.org"} {
				if strings.Contains(script, installer) {
					t.Fatalf("runtime script still installs dependencies: %s", installer)
				}
			}
			if !strings.Contains(script, "python3 /tmp/harness.py") {
				t.Fatal("runtime script does not invoke the scenario harness")
			}
		})
	}
}
