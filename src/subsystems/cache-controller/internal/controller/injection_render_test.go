/*
Copyright (c) Microsoft Corporation. All rights reserved.
*/

package controller

import (
	"os/exec"
	"strings"
	"testing"

	appsv1 "k8s.io/api/apps/v1"
	corev1 "k8s.io/api/core/v1"
	"k8s.io/utils/ptr"

	storagev1 "github.com/Azure/dacs/cache-controller/api/v1"
)

// renderValues mirrors the anonymous appValues struct built in
// reconcileStatefulSet. Only field names must match, because the template is
// executed against interface{}.
type renderValues struct {
	Namespace                    string
	NumServers                   int32
	ManagedById                  string
	EgressBandwidthInGb          *int32
	UseEphemeralStorage          bool
	NodeSelectorLabelKey         string
	NodeSelectorValue            []string
	Image                        string
	ImagePullPolicy              string
	ImagePullSecrets             []corev1.LocalObjectReference
	Tolerations                  []corev1.Toleration
	ServerThreads                int32
	Port                         int
	MetricsPort                  int
	EnableAccessTimeEviction     bool
	EvictionLastAccessThreshold  string
	EvictionSizeThreshold        string
	EvictionPassFrequency        string
	EvictionMaintainFreeSpace    bool
	EvictionSizeTarget           string
	EvictionBucketInterval       string
	InfinibandResourceLimitCount int32
	InfinibandResourceLimitName  string
	MemoryLimitMB                *int32
	CpuLimit                     *int32
	DisableMemoryRequest         bool
	DisableCpuRequest            bool
	MountSsdPath                 string
	Name                         string
	ServerSizeInGB               int32
	NodeCacheFolderPath          string
	UseHostPath                  bool
	SnapshotIntervalSeconds      int32
	GracefulShutdownEnabled      bool
	UseZeroCopy                  bool
	UseFlatRadixLocatorIndex     bool
}

func baseRenderValues() renderValues {
	return renderValues{
		Namespace:                    "tenant-a",
		NumServers:                   1,
		NodeSelectorLabelKey:         "dacs.azure.com/processing-unit",
		NodeSelectorValue:            []string{"gpu"},
		Image:                        "img:1",
		ImagePullPolicy:              "IfNotPresent",
		ServerThreads:                8,
		Port:                         9065,
		MetricsPort:                  9096,
		EnableAccessTimeEviction:     true,
		EvictionLastAccessThreshold:  "30d",
		EvictionSizeThreshold:        "80",
		EvictionPassFrequency:        "1h",
		EvictionMaintainFreeSpace:    true,
		EvictionSizeTarget:           "70",
		EvictionBucketInterval:       "1h",
		InfinibandResourceLimitCount: 0,
		InfinibandResourceLimitName:  "rdma/hca_rdma_infiniband",
		MountSsdPath:                 "/var/lib/ssd/cacheserver",
		Name:                         "mycache",
		ServerSizeInGB:               10,
		NodeCacheFolderPath:          "/var/lib/ssd/cacheserver",
		UseHostPath:                  true,
		SnapshotIntervalSeconds:      60,
	}
}

// TestRenderTemplate_NoYAMLInjection is the injection regression test. Even if
// validation were bypassed and a crafted selector value reached the renderer,
// JSON encoding must keep it a scalar so it cannot add PodSpec structure.
func TestRenderTemplate_NoYAMLInjection(t *testing.T) {
	payload := "gpu]\n      nodeName: victim-node\n" +
		"      automountServiceAccountToken: false\n" +
		"      initContainers:\n" +
		"      - name: injected\n" +
		"        image: busybox:1.36\n" +
		"        command: [\"sh\",\"-c\",\"true\"]\n" +
		"        volumeMounts:\n" +
		"        - name: cache-data-volume\n" +
		"          mountPath: /host\n" +
		"      tolerations:\n" +
		"      - operator: Exists\n" +
		"      sink: [x"

	v := baseRenderValues()
	v.NodeSelectorValue = []string{payload}

	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed: %v", err)
	}

	pod := sts.Spec.Template.Spec
	if got := len(pod.Containers); got != 1 {
		t.Errorf("expected exactly 1 container, got %d", got)
	}
	if got := len(pod.InitContainers); got != 0 {
		t.Errorf("expected no init containers, got %d (injection succeeded)", got)
	}
	if pod.NodeName != "" {
		t.Errorf("expected empty nodeName, got %q (injection succeeded)", pod.NodeName)
	}
	if got := len(pod.Tolerations); got != 0 {
		t.Errorf("expected no tolerations, got %d (injection succeeded)", got)
	}

	// The payload must survive as a single, intact label value.
	terms := pod.Affinity.NodeAffinity.RequiredDuringSchedulingIgnoredDuringExecution.NodeSelectorTerms
	if len(terms) != 1 || len(terms[0].MatchExpressions) != 1 {
		t.Fatalf("unexpected node affinity shape: %#v", terms)
	}
	vals := terms[0].MatchExpressions[0].Values
	if len(vals) != 1 || vals[0] != payload {
		t.Errorf("expected selector value preserved as one scalar, got %#v", vals)
	}
}

// TestRenderTemplate_NoInfinibandKeyInjection ensures the InfiniBand resource
// name cannot inject an extra resource map entry.
func TestRenderTemplate_NoInfinibandKeyInjection(t *testing.T) {
	v := baseRenderValues()
	v.InfinibandResourceLimitCount = 1
	v.InfinibandResourceLimitName = "rdma/x\n            evil.com/steal: \"1"

	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		// Rejecting the malformed document is an acceptable outcome.
		return
	}

	res := sts.Spec.Template.Spec.Containers[0].Resources
	for name := range res.Requests {
		if name == "evil.com/steal" {
			t.Errorf("injected resource key present in requests")
		}
	}
	for name := range res.Limits {
		if name == "evil.com/steal" {
			t.Errorf("injected resource key present in limits")
		}
	}
}

// TestRenderTemplate_ValidInputStillWorks guards against the encoding change
// breaking normal rendering.
func TestRenderTemplate_ValidInputStillWorks(t *testing.T) {
	v := baseRenderValues()
	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed for valid input: %v", err)
	}
	if sts.Spec.Template.Spec.TerminationGracePeriodSeconds == nil ||
		*sts.Spec.Template.Spec.TerminationGracePeriodSeconds != 10 {
		t.Errorf("expected termination grace period of 10 seconds, got %v",
			sts.Spec.Template.Spec.TerminationGracePeriodSeconds)
	}
	terms := sts.Spec.Template.Spec.Affinity.NodeAffinity.RequiredDuringSchedulingIgnoredDuringExecution.NodeSelectorTerms
	if len(terms) != 1 {
		t.Fatalf("expected 1 node selector term, got %d", len(terms))
	}
	me := terms[0].MatchExpressions[0]
	if me.Key != "dacs.azure.com/processing-unit" {
		t.Errorf("unexpected selector key %q", me.Key)
	}
	if len(me.Values) != 1 || me.Values[0] != "gpu" {
		t.Errorf("unexpected selector values %#v", me.Values)
	}
	vols := sts.Spec.Template.Spec.Volumes
	found := false
	for _, vol := range vols {
		if vol.Name == "cache-data-volume" && vol.HostPath != nil {
			if vol.HostPath.Path != "/var/lib/ssd/cacheserver" {
				t.Errorf("unexpected hostPath %q", vol.HostPath.Path)
			}
			found = true
		}
	}
	if !found {
		t.Errorf("cache-data-volume hostPath not found")
	}
}

func TestRenderTemplate_PodAntiAffinity(t *testing.T) {
	for _, tt := range []struct {
		name                string
		useEphemeralStorage bool
	}{
		{name: "ephemeral storage", useEphemeralStorage: true},
		{name: "persistent storage", useEphemeralStorage: false},
	} {
		t.Run(tt.name, func(t *testing.T) {
			v := baseRenderValues()
			v.UseEphemeralStorage = tt.useEphemeralStorage
			// Ensure we render a valid, realistic storage configuration:
			// ephemeral storage uses emptyDir, persistent uses hostPath.
			v.UseHostPath = !tt.useEphemeralStorage

			var sts appsv1.StatefulSet
			if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
				t.Fatalf("render failed: %v", err)
			}
			affinity := sts.Spec.Template.Spec.Affinity
			schedulerName := sts.Spec.Template.Spec.SchedulerName
			if affinity == nil || affinity.NodeAffinity == nil ||
				affinity.NodeAffinity.RequiredDuringSchedulingIgnoredDuringExecution == nil {
				t.Fatal("required node affinity must be preserved")
			}
			if !tt.useEphemeralStorage {
				if affinity.PodAntiAffinity != nil {
					t.Fatal("persistent storage must not set pod anti-affinity")
				}
				if schedulerName != "cache-controller" {
					t.Errorf("persistent storage should use cache-controller scheduler, got %q", schedulerName)
				}
				return
			}
			if affinity.PodAntiAffinity == nil {
				t.Fatal("ephemeral storage must set preferred pod anti-affinity")
			}
			antiAffinity := affinity.PodAntiAffinity
			if len(antiAffinity.RequiredDuringSchedulingIgnoredDuringExecution) != 0 {
				t.Fatal("pod anti-affinity must not be required")
			}
			preferred := antiAffinity.PreferredDuringSchedulingIgnoredDuringExecution
			if len(preferred) != 1 || preferred[0].Weight != 100 {
				t.Fatalf("expected one weight-100 preference, got %#v", preferred)
			}
			term := preferred[0].PodAffinityTerm
			if term.TopologyKey != corev1.LabelHostname || term.LabelSelector == nil {
				t.Fatalf("unexpected pod affinity term: %#v", term)
			}
			expressions := term.LabelSelector.MatchExpressions
			if len(expressions) != 1 || expressions[0].Key != "app" ||
				expressions[0].Operator != "In" ||
				len(expressions[0].Values) != 1 || expressions[0].Values[0] != "cacheserver" {
				t.Fatalf("unexpected cache pod selector: %#v", expressions)
			}
			if schedulerName != "" {
				t.Errorf("ephemeral storage should not set a custom scheduler, got %q", schedulerName)
			}
		})
	}
}

func TestRenderTemplate_GracefulShutdownFlag(t *testing.T) {
	for _, enabled := range []bool{false, true} {
		name := "disabled"
		expectedValue := "false"
		expectedGrace := int64(10)
		if enabled {
			name = "enabled"
			expectedValue = "true"
			expectedGrace = 20
		}
		t.Run(name, func(t *testing.T) {
			v := baseRenderValues()
			v.GracefulShutdownEnabled = enabled
			var sts appsv1.StatefulSet
			if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
				t.Fatal(err)
			}
			pod := sts.Spec.Template.Spec
			if pod.TerminationGracePeriodSeconds == nil || *pod.TerminationGracePeriodSeconds != expectedGrace {
				t.Errorf("expected termination grace %d, got %v", expectedGrace, pod.TerminationGracePeriodSeconds)
			}
			container := pod.Containers[0]
			found := false
			for _, env := range container.Env {
				if env.Name == "CACHESERVER_GRACEFUL_SHUTDOWN_ENABLED" {
					found = true
					if env.Value != expectedValue {
						t.Errorf("expected flag %q, got %q", expectedValue, env.Value)
					}
				}
			}
			if !found {
				t.Fatal("graceful shutdown flag missing")
			}
			if got := strings.Contains(strings.Join(container.Args, "\n"), "exec /root/CacheServer"); got != enabled {
				t.Errorf("expected exec=%v, got %v", enabled, got)
			}
		})
	}
}

func TestRenderTemplate_CachePathIsEnvironmentData(t *testing.T) {
	v := baseRenderValues()
	v.GracefulShutdownEnabled = true
	v.MountSsdPath = `/var/lib/$(touch /tmp/inj); "quoted"`

	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed: %v", err)
	}

	container := sts.Spec.Template.Spec.Containers[0]
	expectedPath := v.MountSsdPath + "/" + v.Name + "/cache"
	foundPath := false
	for _, env := range container.Env {
		if env.Name == "CACHESERVER_CACHE_PATH" {
			foundPath = true
			if env.Value != expectedPath {
				t.Errorf("expected cache path %q, got %q", expectedPath, env.Value)
			}
		}
	}
	if !foundPath {
		t.Fatal("CACHESERVER_CACHE_PATH environment variable not found")
	}

	script := strings.Join(container.Args, "\n")
	if strings.Contains(script, v.MountSsdPath) {
		t.Errorf("cache path was rendered into shell source: %q", script)
	}
	for _, command := range []string{
		`mkdir -p "$CACHESERVER_CACHE_PATH"`,
		`/root/check_space_overuse.sh "$CACHESERVER_CACHE_PATH" "$CACHESERVER_CACHE_SIZE_BYTES"`,
		`exec /root/CacheServer --port "$CACHESERVER_PORT" --cacheRoot "$CACHESERVER_CACHE_PATH" --sizeLimitBytes "$CACHESERVER_CACHE_SIZE_BYTES"`,
	} {
		if !strings.Contains(script, command) {
			t.Errorf("rendered command does not preserve argument boundaries: %q", command)
		}
	}
}

func TestSetEnvVarReportsOverrides(t *testing.T) {
	current := []corev1.EnvVar{{Name: "CACHESERVER_THREADPOOL_SIZE", Value: "16"}}

	updated, existingEnvVarOverridden := setEnvVar(current, corev1.EnvVar{Name: "CACHESERVER_THREADPOOL_SIZE", Value: "32"})
	if !existingEnvVarOverridden {
		t.Fatal("expected an existing environment variable to be reported as overridden")
	}
	if updated[0].Value != "32" {
		t.Fatalf("expected overridden value 32, got %q", updated[0].Value)
	}

	updated, existingEnvVarOverridden = setEnvVar(updated, corev1.EnvVar{Name: "STORAGE_LOG_LEVEL", Value: "DEBUG"})
	if existingEnvVarOverridden {
		t.Fatal("expected a new environment variable not to be reported as overridden")
	}
	if len(updated) != 2 || updated[1].Name != "STORAGE_LOG_LEVEL" {
		t.Fatalf("expected STORAGE_LOG_LEVEL to be appended, got %#v", updated)
	}
}

// TestValidateRenderInputs_FailClosed ensures the controller rejects Cache
// objects that reach rendering with required fields unset (e.g. when the
// admission webhook is disabled or was bypassed), instead of panicking on a
// nil pointer dereference during rendering.
func TestValidateRenderInputs_FailClosed(t *testing.T) {
	validName := "dacs.azure.com/processing-unit"
	validValue := "gpu"
	ibName := "rdma/hca_rdma_infiniband"
	var ibCount int32 = 1

	newValidCache := func() *storagev1.Cache {
		return &storagev1.Cache{
			Spec: storagev1.CacheSpec{
				NodeSelectorKey:              ptr.To(validName),
				NodeSelectorValue:            ptr.To(validValue),
				InfinibandResourceLimitName:  ptr.To(ibName),
				InfinibandResourceLimitCount: ptr.To(ibCount),
				Eviction: &storagev1.EvictionConfig{
					EnableAccessTimeEviction:  ptr.To(true),
					LastAccessThreshold:       ptr.To("30d"),
					SizeThreshold:             ptr.To("90"),
					PassFrequency:             ptr.To("15m"),
					EvictionMaintainFreeSpace: ptr.To(true),
					SizeTarget:                ptr.To("80"),
					BucketInterval:            ptr.To("15m"),
				},
			},
		}
	}

	// Sanity: a fully populated Cache passes.
	if err := validateRenderInputs(newValidCache(), storagev1.DefaultNodeCacheFolderPath); err != nil {
		t.Fatalf("expected valid cache to pass, got %v", err)
	}

	tests := []struct {
		name   string
		mutate func(c *storagev1.Cache)
	}{
		{"nil nodeSelectorKey", func(c *storagev1.Cache) { c.Spec.NodeSelectorKey = nil }},
		{"nil nodeSelectorValue", func(c *storagev1.Cache) { c.Spec.NodeSelectorValue = nil }},
		{"unrelated environment variable", func(c *storagev1.Cache) {
			c.Spec.Env = []corev1.EnvVar{{Name: "LD_PRELOAD", Value: "/tmp/library.so"}}
		}},
		{"nil infinibandResourceLimitName", func(c *storagev1.Cache) { c.Spec.InfinibandResourceLimitName = nil }},
		{"nil infinibandResourceLimitCount", func(c *storagev1.Cache) { c.Spec.InfinibandResourceLimitCount = nil }},
		{"nil eviction", func(c *storagev1.Cache) { c.Spec.Eviction = nil }},
		{"nil enableAccessTimeEviction", func(c *storagev1.Cache) { c.Spec.Eviction.EnableAccessTimeEviction = nil }},
		{"nil evictionMaintainFreeSpace", func(c *storagev1.Cache) { c.Spec.Eviction.EvictionMaintainFreeSpace = nil }},
		{"nil lastAccessThreshold", func(c *storagev1.Cache) { c.Spec.Eviction.LastAccessThreshold = nil }},
		{"nil passFrequency", func(c *storagev1.Cache) { c.Spec.Eviction.PassFrequency = nil }},
		{"nil sizeThreshold", func(c *storagev1.Cache) { c.Spec.Eviction.SizeThreshold = nil }},
		{"nil sizeTarget", func(c *storagev1.Cache) { c.Spec.Eviction.SizeTarget = nil }},
		{"nil bucketInterval", func(c *storagev1.Cache) { c.Spec.Eviction.BucketInterval = nil }},
		{"injected bucketInterval", func(c *storagev1.Cache) {
			c.Spec.Eviction.BucketInterval = ptr.To("15m\"\n        - name: LD_PRELOAD\n          value: \"/evil.so")
		}},
		{"oversized bucketInterval", func(c *storagev1.Cache) { c.Spec.Eviction.BucketInterval = ptr.To("8d") }},
		{"zero bucketInterval", func(c *storagev1.Cache) { c.Spec.Eviction.BucketInterval = ptr.To("0s") }},
		{"injected lastAccessThreshold", func(c *storagev1.Cache) { c.Spec.Eviction.LastAccessThreshold = ptr.To("30d\"\n        - name: X") }},
		{"injected sizeTarget", func(c *storagev1.Cache) { c.Spec.Eviction.SizeTarget = ptr.To("80\"\n        - name: X") }},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			c := newValidCache()
			tc.mutate(c)
			if err := validateRenderInputs(c, storagev1.DefaultNodeCacheFolderPath); err == nil {
				t.Errorf("expected error for %s, got nil", tc.name)
			}
		})
	}
}

// TestRenderTemplate_NoEvictionEnvInjection ensures the eviction string fields,
// which are rendered as container environment variable values, cannot add
// PodSpec structure even if validation were bypassed.
func TestRenderTemplate_NoEvictionEnvInjection(t *testing.T) {
	payload := "15m\"\n        - name: LD_PRELOAD\n          value: \"/evil.so"

	v := baseRenderValues()
	v.EvictionBucketInterval = payload

	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed: %v", err)
	}

	container := sts.Spec.Template.Spec.Containers[0]
	var found bool
	for _, env := range container.Env {
		if env.Name == "LD_PRELOAD" {
			t.Errorf("injected env var present (injection succeeded)")
		}
		if env.Name == "CACHESERVER_EVICTION_BUCKET_INTERVAL" {
			found = true
			if env.Value != payload {
				t.Errorf("expected payload preserved as one scalar, got %q", env.Value)
			}
		}
	}
	if !found {
		t.Errorf("CACHESERVER_EVICTION_BUCKET_INTERVAL not rendered")
	}
}

// locatorIndexEnv returns the rendered CACHESERVER_LOCATOR_INDEX value and
// whether the variable is present.
func locatorIndexEnv(t *testing.T, v renderValues) (string, bool) {
	t.Helper()
	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed: %v", err)
	}
	for _, env := range sts.Spec.Template.Spec.Containers[0].Env {
		if env.Name == "CACHESERVER_LOCATOR_INDEX" {
			return env.Value, true
		}
	}
	return "", false
}

// TestRenderTemplate_LocatorIndexOffByDefault ensures that without the
// UseFlatRadixLocatorIndex gate the variable is not rendered at all, so the
// cache server keeps its default index and upgrading the controller does not
// change the StatefulSet of existing caches.
func TestRenderTemplate_LocatorIndexOffByDefault(t *testing.T) {
	if value, found := locatorIndexEnv(t, baseRenderValues()); found {
		t.Errorf("CACHESERVER_LOCATOR_INDEX rendered as %q with the gate off", value)
	}
}

// TestRenderTemplate_LocatorIndexFlatRadix ensures the gate selects the radix
// index on the cache server.
func TestRenderTemplate_LocatorIndexFlatRadix(t *testing.T) {
	v := baseRenderValues()
	v.UseFlatRadixLocatorIndex = true
	value, found := locatorIndexEnv(t, v)
	if !found {
		t.Fatal("CACHESERVER_LOCATOR_INDEX not rendered with the gate on")
	}
	if value != "flatradix" {
		t.Errorf("expected CACHESERVER_LOCATOR_INDEX=flatradix, got %q", value)
	}
}

// startScript returns the rendered start script of the cache server container.
func startScript(t *testing.T, v renderValues) string {
	t.Helper()
	var sts appsv1.StatefulSet
	if err := renderTemplateInto("templates/cacheserver-app.yaml", v, &sts); err != nil {
		t.Fatalf("render failed: %v", err)
	}
	args := sts.Spec.Template.Spec.Containers[0].Args
	if len(args) != 1 {
		t.Fatalf("expected one start script argument, got %d", len(args))
	}
	return args[0]
}

// TestRenderTemplate_LocatorNodeIdOffByDefault ensures that without the
// UseFlatRadixLocatorIndex gate the start script does not set the locator node
// ID, so upgrading the controller does not change the StatefulSet of existing
// caches.
func TestRenderTemplate_LocatorNodeIdOffByDefault(t *testing.T) {
	if script := startScript(t, baseRenderValues()); strings.Contains(script, "TACHYONKV_LOCATOR_NODE_ID") {
		t.Errorf("TACHYONKV_LOCATOR_NODE_ID set with the gate off:\n%s", script)
	}
}

// TestRenderTemplate_LocatorNodeIdFromOrdinal runs the rendered node-ID lines
// of the start script and checks that each server takes its StatefulSet
// ordinal, the ID KV clients derive from its hostname, and keeps the default
// when the hostname has no ordinal.
func TestRenderTemplate_LocatorNodeIdFromOrdinal(t *testing.T) {
	v := baseRenderValues()
	v.UseFlatRadixLocatorIndex = true
	script := startScript(t, v)
	begin := strings.Index(script, "ordinal=")
	end := strings.Index(script, "esac")
	if begin < 0 || end < begin {
		t.Fatalf("node-ID lines not rendered with the gate on:\n%s", script)
	}
	lines := script[begin : end+len("esac")]

	cases := map[string]string{
		"mycache-0":       "0",
		"mycache-3":       "3",
		"cache-sample-12": "12",
		"mycache":         "",
		"mycache-a":       "",
	}
	for hostname, want := range cases {
		cmd := exec.Command("sh", "-c", lines+"\nprintf 'NODE_ID=%s' \"$TACHYONKV_LOCATOR_NODE_ID\"")
		cmd.Env = []string{"HOSTNAME=" + hostname, "PATH=/usr/bin:/bin"}
		out, err := cmd.Output()
		if err != nil {
			t.Fatalf("hostname %s: script failed: %v", hostname, err)
		}
		_, got, found := strings.Cut(string(out), "NODE_ID=")
		if !found {
			t.Fatalf("hostname %s: no NODE_ID in output %q", hostname, out)
		}
		if got != want {
			t.Errorf("hostname %s: TACHYONKV_LOCATOR_NODE_ID=%q, want %q", hostname, got, want)
		}
	}
}
