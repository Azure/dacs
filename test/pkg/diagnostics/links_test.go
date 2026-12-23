// Copyright (c) Microsoft Corporation.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package diagnostics

import (
	"strings"
	"testing"
	"time"
)

func TestCacheServerKQLUsesContainerName(t *testing.T) {
	query := cacheServerKQL(time.Unix(0, 0), time.Unix(60, 0), "cache-server", "cluster-id")
	for _, filter := range []string{
		`_ResourceId =~ "cluster-id"`,
		`PodNamespace == "cache-server"`,
		`ContainerName == "cacheserver"`,
	} {
		if !strings.Contains(query, filter) {
			t.Errorf("query missing %q:\n%s", filter, query)
		}
	}
	if strings.Contains(query, `PodName startswith "cacheserver"`) {
		t.Errorf("query excludes controller-managed cache names:\n%s", query)
	}
}
