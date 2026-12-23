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

package common

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	. "github.com/onsi/ginkgo/v2"
	. "github.com/onsi/gomega"
)

func TestTeardown(t *testing.T) {
	RegisterFailHandler(Fail)
	RunSpecs(t, "Teardown suite")
}

var _ = Describe("Teardown", func() {
	DescribeTable("cleaning up the test Cache before uninstall",
		func(ctx SpecContext, install, uninstall bool) {
			originalInstall, originalUninstall, originalSkip := doInstall, doUninstall, skipSupportBundle
			DeferCleanup(func() {
				doInstall, doUninstall, skipSupportBundle = originalInstall, originalUninstall, originalSkip
			})
			doInstall, doUninstall, skipSupportBundle = install, uninstall, true

			directory := GinkgoT().TempDir()
			commandLog := filepath.Join(directory, "commands")
			GinkgoT().Setenv("COMMAND_LOG", commandLog)
			GinkgoT().Setenv("PATH", directory+string(os.PathListSeparator)+os.Getenv("PATH"))
			for _, name := range []string{"kubectl", "make"} {
				Expect(os.WriteFile(filepath.Join(directory, name),
					[]byte("#!/bin/sh\nset -eu\nprintf '%s\\n' \"$*\" >> \"$COMMAND_LOG\"\n"), 0o755)).
					To(Succeed(), "creating the %s command stub", name)
			}

			Teardown(ctx, nil, "dacs", directory)

			output, err := os.ReadFile(commandLog)
			Expect(err).NotTo(HaveOccurred(), "reading the cleanup commands")
			commands := strings.Split(strings.TrimSpace(string(output)), "\n")
			Expect(commands[0]).To(HavePrefix("delete job "), "cleaning up test Jobs")
			if !uninstall {
				Expect(commands).To(HaveLen(1), "leaving the Cache and chart installed")
				return
			}
			Expect(commands).To(HaveLen(3), "deleting the Cache before uninstalling Helm")
			Expect(commands[1]).To(And(
				HavePrefix("delete cache cache-sample -n dacs "),
				ContainSubstring("--ignore-not-found=true"),
				ContainSubstring("--wait=true"),
			), "deleting only cache-sample and tolerating an absent Cache")
			Expect(commands[2]).To(Equal("helm-dacs-uninstall DACS_CACHE_NAMESPACE=dacs"),
				"uninstalling Helm after Cache cleanup")
		},
		Entry("using an existing installation", false, true),
		Entry("using this run's installation", true, true),
		Entry("retaining an existing installation", false, false),
		Entry("retaining this run's installation", true, false),
	)
})
