# Deployment

This document describes how to deploy clusters for cache-server testing.

## Quick Start

```bash
# Create a cluster
make provision TARGET=<aks|minikube>

# Install helm charts
make deploy

# Apply a Cache fixture (use minikube.yaml for Minikube)
CACHE_FIXTURE=src/subsystems/cache-controller/charts/dacs/examples/cache/dynamic.yaml
kubectl apply -n cache-server -f "$CACHE_FIXTURE"
kubectl wait -n cache-server -f "$CACHE_FIXTURE" --for=condition=Ready --timeout=10m

# Run e2e tests (auto-detects cluster type)
make test-e2e

# Clean up helm charts
kubectl delete -n cache-server -f "$CACHE_FIXTURE" --wait=true
make undeploy

# Delete cluster (auto-detects cluster type from kubectl context)
make unprovision
```

For AKS, apply the dynamic Cache manifest directly:

```bash
make deploy
kubectl apply -n cache-server \
  -f src/subsystems/cache-controller/charts/dacs/examples/cache/dynamic.yaml
kubectl wait -n cache-server \
  -f src/subsystems/cache-controller/charts/dacs/examples/cache/dynamic.yaml \
  --for=condition=Ready --timeout=10m
```

Use the static example on clusters with enough eligible nodes. For Minikube,
use `minikube.yaml`.
Cache manifests are not managed
by Make targets. The controller chart blocks uninstall while Cache resources
remain. Delete them first, or explicitly enable `cleanup.forceDeleteCaches`
on the release before uninstalling; see the
[chart uninstall instructions](../src/subsystems/cache-controller/charts/dacs/README.md#uninstall).

## Minikube (Local Development)

```bash
# Create minikube cluster
make provision TARGET=minikube

# Load images into minikube
make images load-images

# Install helm charts
make deploy

# Apply the Minikube Cache
CACHE_FIXTURE=src/subsystems/cache-controller/charts/dacs/examples/cache/minikube.yaml
kubectl apply -n cache-server -f "$CACHE_FIXTURE"
kubectl wait -n cache-server -f "$CACHE_FIXTURE" --for=condition=Ready --timeout=10m

# Clean up
kubectl delete -n cache-server -f "$CACHE_FIXTURE" --wait=true
make undeploy
make unprovision
```

## AKS Cluster

### Parameters

| Parameter | Description | Default Value |
|-----------|-------------|---------------|
| `AKS_LOCATION` | The Azure region for the resources | `eastus` |
| `AKS_TEMPLATE` | The template to use (parameter file name) | `nvme` |
| `AKS_RESOURCE_GROUP` | The name of the resource group | `${USER}-cache-${AKS_TEMPLATE}-${AKS_LOCATION}` |
| `AKS_IS_TEST` | Mark cluster as test (for cleanup policies) | `false` |
| `AKS_PARAMETER_FILE` | Optional parameter file override for the AKS creation script | Named template file |
| `AKS_RESOURCE_PREFIX` | Integration-only `aks-<suite>-<build>-<stage-attempt>-<job-attempt>` prefix; requires the existing `dacs-integration` RG and `AKS_IS_TEST=true` | Empty (local subscription deployment) |

### Templates

Templates are defined as parameter files in `deploy/parameters/`. Available templates:

| Template | Description | VM Size |
|----------|-------------|---------|
| `nvme` | AKS cluster with Standard_L8s_v3 VMs with NVMe disks | Standard_L8s_v3 |
| `nvme-l8` | Performance testing cluster with L8s_v3 VMs | Standard_L8s_v3 |
| `nvme-l16` | Performance testing cluster with L16s_v3 VMs | Standard_L16s_v3 |
| `nvme-l32` | Performance testing cluster with L32s_v3 VMs | Standard_L32s_v3 |
| `nvme-mixed` | Seven AMD64 nodes across six Linux OS/FIPS pools for correctness tests | Standard_L8s_v3 |

The `nvme-perf-*` templates are optimized for performance testing with larger VM sizes and more NVMe storage capacity.

### Usage

```bash
# Create AKS cluster with default settings
make provision TARGET=aks

# Create AKS cluster in a specific region
make provision TARGET=aks AKS_LOCATION=westus2

# Preview what will be created (what-if)
make aks-cluster-requirements

# Get credentials for the cluster
make aks-get-credentials

# Install helm charts
make deploy

# Apply an AKS Cache fixture
CACHE_FIXTURE=src/subsystems/cache-controller/charts/dacs/examples/cache/dynamic.yaml
kubectl apply -n cache-server -f "$CACHE_FIXTURE"
kubectl wait -n cache-server -f "$CACHE_FIXTURE" --for=condition=Ready --timeout=10m

# Delete helm charts
kubectl delete -n cache-server -f "$CACHE_FIXTURE" --wait=true
make undeploy

# Delete the cluster (auto-detected from kubectl context)
make unprovision
```

### Mixed Linux Integration Profile

`AKS_TEMPLATE=nvme-mixed` selects seven AMD64 nodes across six Linux OS/FIPS
pools for AKS correctness tests; performance uses a single-pool template.
See the [integration test guide](../test/README.md#mixed-linux-node-images).
The parameter file supplies `nodePools` overrides merged with NVMe defaults
and pins Kubernetes `1.35` with OS image auto-upgrades disabled.
Without `nodePools`, deployments use one pool. ACL enables Secure Boot and
vTPM; its storage initialization requires live validation. The shared template
uses AKS API `2026-08-01`; older Bicep type bundles report `BCP081`.

## Helm Charts

### Parameters

| Parameter | Description | Default Value |
|-----------|-------------|---------------|
| `DACS_CACHE_NAMESPACE` | Kubernetes namespace for the controller | `cache-server` |
| `HELM_NAMESPACE` | Kubernetes namespace for `make helm-prereq-install` | `cache-server` |
| `DOCKER_REGISTRY` | Docker registry for images | `docker.io` |
| `BUILD_NUMBER` | Image tag to use | `latest` |
| `HELM_ARGS` | Additional arguments to pass to helm | - |
| `HELM_TIMEOUT` | Helm install/upgrade timeout; keep longer than the prerequisite rollout-check timeout | `15m` |
| `CACHE_SERVER_PREREQ_ENABLED` | Enable bundled NVMe prerequisites | `false`; `make deploy` enables it on AKS |
| `CACHE_SETUP_IMG` | NVMe setup image repository | `$(DOCKER_REGISTRY)/dacs/cache-setup` |

### Usage

```bash
# Install the controller without prerequisites
make helm-dacs-install

# Install with NVMe prerequisites
make helm-dacs-install CACHE_SERVER_PREREQ_ENABLED=true

# Install with custom image
DOCKER_REGISTRY=myregistry.azurecr.io BUILD_NUMBER=v1.2.3 make helm-dacs-install

# Uninstall the controller and bundled prerequisites (host data is retained)
make helm-dacs-uninstall
```

The legacy `cache-server` chart and its Make targets have been removed.
`make deploy` and `make undeploy` do not migrate or uninstall an existing
`cache-server` release; remove or migrate it separately.

The chart defaults prerequisites to off. AKS `make deploy` and the AKS test
pipeline opt in explicitly; Minikube deployments do not. See the
[prerequisite configuration](../helm/dacs-prereq/README.md) for rollout
limits and validation-hook behavior.

`make helm-dacs-install` and `make deploy` install the
controller and optional prerequisites without creating a Cache. Wait for
prerequisite setup to succeed, then apply a standalone Cache manifest, as shown in the
[user guide](../user-guide.md#step-2-deploy-a-cache-instance).
Minikube needs no NVMe setup and uses the standalone Minikube Cache fixture.

## Dependencies

The deployment targets automatically download required tools:

| Tool | Version | Description |
|------|---------|-------------|
| Bicep | v0.37.4 | Azure Bicep CLI for infrastructure deployment |
| Helm | v3.18.6 | Kubernetes package manager |

Tools are installed to `.local/bin/` in the project root.
