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
	"context"
	"testing"

	storagev1 "github.com/Azure/dacs/cache-controller/api/v1"
	"github.com/onsi/gomega"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	"sigs.k8s.io/controller-runtime/pkg/client/fake"
)

func TestGetCacheName(t *testing.T) {
	gomega.RegisterTestingT(t)
	scheme := runtime.NewScheme()
	if err := storagev1.AddToScheme(scheme); err != nil {
		t.Fatal(err)
	}
	client := fake.NewClientBuilder().WithScheme(scheme).WithObjects(
		&storagev1.Cache{ObjectMeta: metav1.ObjectMeta{Name: "my-cache", Namespace: "target"}},
		&storagev1.Cache{ObjectMeta: metav1.ObjectMeta{Name: "other-cache", Namespace: "other"}},
	).Build()

	if got := GetCacheName(context.Background(), client, "target"); got != "my-cache" {
		t.Fatalf("GetCacheName() = %q, want my-cache", got)
	}
}
