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

# deploy.mk - AKS and Minikube deployment targets

.PHONY: help-deploy
help-deploy:
	@echo "Cluster Provisioning:"
	@echo "  make provision TARGET=<aks|minikube> 	- Create AKS cluster or Minikube"
	@echo "  make unprovision                     	- Delete cluster (auto-detects from kubectl context)"
	@echo ""
	@echo "Helm Deployment:"
	@echo "  make deploy                          	- Deploy cache-server helm chart (default: CONTROLLER=old)"
	@echo "  make deploy CONTROLLER=new           	- Deploy dacs helm chart (new controller)"
	@echo "  make undeploy                        	- Uninstall deployed helm charts"
	@echo ""
	@echo "AKS Options:"
	@echo "  make provision TARGET=aks            	- Create AKS cluster"
	@echo ""
	@echo "Minikube Options:"
	@echo "  make load-images                     	- Load images into Minikube"
	@echo ""
	@echo "Perf Profiling (via kubectl-prof):"
	@echo "  make perf-record-server              	- Profile all CacheServer pods"
	@echo "  make perf-record-client              	- Profile PerfClient pods"
	@echo ""
	@echo "  PERF_SERVER_LABEL=app=cacheserver      \t- Label selector for cache server pods"
	@echo "  PERF_CLIENT_LABEL=app=perf-client      \t- Label selector for perf client pods"
	@echo "  PERF_DURATION=2m                      \t- Recording duration (e.g. 2m, 30s, 5m)"
	@echo "  PERF_LANG=clang++                     \t- Language: clang, clang++, go, python, java, etc."

##@ Infrastructure

# AKS deployment settings
AKS_TEMPLATE ?= nvme
AKS_LOCATION ?= eastus
AKS_RESOURCE_GROUP ?= $(USER)-cache-$(AKS_TEMPLATE)-$(AKS_LOCATION)
AKS_IS_TEST ?= false
AKS_RESOURCE_PREFIX ?=

# Controller mode: old (cache-server helm chart) or new (dacs helm chart)
CONTROLLER ?= old

# Image settings
DOCKER_REGISTRY ?= dacstest.azurecr.io
COMMIT_HASH ?= $(shell git describe --always --dirty)
BUILD_NUMBER ?= latest
BASE_REPO ?= $(DOCKER_REGISTRY)
CACHE_SERVER_IMG ?= $(BASE_REPO)/cache-server
SCHEDULER_IMG ?= $(BASE_REPO)/cacheserver-scheduler
CACHE_CONTROLLER_IMG ?= $(BASE_REPO)/cache-controller
CACHE_SETUP_IMG ?= $(DOCKER_REGISTRY)/dacs/cache-setup
IMAGE_TAG ?= $(BUILD_NUMBER)

# Tool versions
BICEP_VERSION ?= v0.37.4
HELM_VERSION ?= v3.18.6
KUBELOGIN_VERSION ?= v0.2.22

# Architecture detection
ARCH := $(shell uname -m)
ifeq ($(ARCH),x86_64)
    ARCH_SUFFIX := amd64
    BICEP_ARCH := x64
else ifeq ($(ARCH),aarch64)
    ARCH_SUFFIX := arm64
    BICEP_ARCH := arm64
else ifeq ($(ARCH),arm64)
    ARCH_SUFFIX := arm64
    BICEP_ARCH := arm64
else
    ARCH_SUFFIX := amd64
    BICEP_ARCH := x64
endif

# Local bin directory
LOCALBIN ?= $(shell pwd)/.local/bin
$(LOCALBIN):
	mkdir -p $(LOCALBIN)

export PATH := $(PATH):$(LOCALBIN)

BICEP ?= $(LOCALBIN)/bicep
HELM_BIN ?= $(shell command -v helm 2>/dev/null || echo $(LOCALBIN)/helm)
KUBELOGIN ?= $(shell command -v kubelogin 2>/dev/null || echo $(LOCALBIN)/kubelogin)

##@ Cluster Provisioning

TARGET ?= minikube

# Detect cluster type from kubectl context (assume AKS if not minikube)
KUBE_CONTEXT := $(shell kubectl config current-context 2>/dev/null)
CLUSTER_TYPE := $(shell if echo "$(KUBE_CONTEXT)" | grep -q "minikube"; then echo "minikube"; else echo "aks"; fi)

.PHONY: provision
provision: ## Create cluster (TARGET=aks|minikube)
	@if [ -z "$(TARGET)" ]; then echo "Error: TARGET is required. Usage: make provision TARGET=<aks|minikube>"; exit 1; fi
	@if [ "$(TARGET)" = "aks" ]; then \
		$(MAKE) aks; \
	elif [ "$(TARGET)" = "minikube" ]; then \
		$(MAKE) minikube; \
	else \
		echo "Error: Invalid TARGET '$(TARGET)'. Must be 'aks' or 'minikube'"; exit 1; \
	fi

.PHONY: unprovision
unprovision: ## Delete cluster (auto-detects from kubectl context)
	@if [ "$(CLUSTER_TYPE)" = "minikube" ]; then \
		echo "Detected minikube cluster from context '$(KUBE_CONTEXT)'"; \
		$(MAKE) minikube-clean; \
	else \
		echo "Detected AKS cluster from context '$(KUBE_CONTEXT)'"; \
		$(MAKE) aks-clean; \
	fi

##@ AKS Deployment

.PHONY: aks
aks: bicep kubelogin ## Create an AKS cluster with NVMe nodes using Bicep.
	@if [ ! -f deploy/parameters/$(AKS_TEMPLATE).json ]; then echo "deploy/parameters/$(AKS_TEMPLATE).json does not exist" && exit 1; fi
	@if [ -z "$(AKS_RESOURCE_GROUP)" ]; then echo "AKS_RESOURCE_GROUP is not set"; exit 1; fi
	@if [ -z "$(AKS_LOCATION)" ]; then echo "AKS_LOCATION is not set"; exit 1; fi
	./deploy/scripts/aks/create.sh --resource-group $(AKS_RESOURCE_GROUP) --location $(AKS_LOCATION) --template $(AKS_TEMPLATE) --is-test $(AKS_IS_TEST) $(if $(AKS_RESOURCE_PREFIX),--resource-prefix "$(AKS_RESOURCE_PREFIX)",)

.PHONY: aks-cluster-requirements
aks-cluster-requirements: bicep ## Print the requirements for the AKS cluster (what-if).
	@if [ ! -f deploy/parameters/$(AKS_TEMPLATE).json ]; then echo "deploy/parameters/$(AKS_TEMPLATE).json does not exist" && exit 1; fi
	@if [ -z "$(AKS_RESOURCE_GROUP)" ]; then echo "AKS_RESOURCE_GROUP is not set"; exit 1; fi
	@if [ -z "$(AKS_LOCATION)" ]; then echo "AKS_LOCATION is not set"; exit 1; fi
	@./deploy/scripts/aks/create.sh --resource-group $(AKS_RESOURCE_GROUP) --location $(AKS_LOCATION) --template $(AKS_TEMPLATE) --is-test $(AKS_IS_TEST) $(if $(AKS_RESOURCE_PREFIX),--resource-prefix "$(AKS_RESOURCE_PREFIX)",) --what-if

.PHONY: aks-clean
aks-clean: ## Delete the AKS cluster.
	@if [ -z "$(AKS_RESOURCE_GROUP)" ]; then echo "AKS_RESOURCE_GROUP is not set"; exit 1; fi
	./deploy/scripts/aks/clean.sh --resource-group $(AKS_RESOURCE_GROUP) $(if $(AKS_RESOURCE_PREFIX),--resource-prefix "$(AKS_RESOURCE_PREFIX)",)

##@ Minikube (Local Development)

.PHONY: minikube
minikube: ## Create a local Minikube cluster.
	@echo "Creating Minikube cluster..."
	@./deploy/scripts/minikube/create.sh

.PHONY: load-images
load-images: ## Load images and deploy cache server to Minikube.
	@echo "Loading images and deploying to Minikube..."
	@./deploy/scripts/minikube/load-images.sh

.PHONY: minikube-clean
minikube-clean: ## Delete the Minikube cluster.
	@echo "Deleting Minikube cluster..."
	@./deploy/scripts/minikube/clean.sh

##@ Helm Charts

HELM_NAMESPACE ?= cache-server
HELM_ARGS ?=
HELM_TIMEOUT ?= 15m
CACHE_SERVER_PREREQ_ENABLED ?= false

# Local image settings for minikube
LOCAL_CACHE_SERVER_IMG ?= cache-server
LOCAL_CACHE_SERVER_TAG ?= local
LOCAL_SCHEDULER_IMG ?= cacheserver-scheduler
LOCAL_SCHEDULER_TAG ?= local
LOCAL_CACHE_CONTROLLER_IMG ?= cache-controller
LOCAL_CACHE_CONTROLLER_TAG ?= local

# Remote chart settings (ACR) - cache-server (old controller)
HELM_CHART_REPO ?= helmchart/cache-server
HELM_CHART_BASE_VERSION ?= $(shell grep '^version:' helm/cache-server/Chart.yaml | awk '{print $$2}')
HELM_CHART_VERSION ?= $(HELM_CHART_BASE_VERSION)-$(BUILD_NUMBER)

# Remote chart settings (ACR) - dacs (new controller)
DACS_CACHE_CHART_PATH ?= src/subsystems/cache-controller/charts/dacs
DACS_CACHE_CHART_REPO ?= helmchart/dacs
DACS_CACHE_CHART_BASE_VERSION ?= $(shell grep '^version:' $(DACS_CACHE_CHART_PATH)/Chart.yaml | awk '{print $$2}')
DACS_CACHE_CHART_VERSION ?= $(DACS_CACHE_CHART_BASE_VERSION)-$(BUILD_NUMBER)
DACS_CACHE_NAMESPACE ?= cache-server

define helm_install
$(HELM_BIN) dependency build ./helm/cache-server
$(HELM_BIN) upgrade --install cache-server ./helm/cache-server \
	--namespace $(HELM_NAMESPACE) --create-namespace \
	--set cacheServer.image.repository=$(1) \
	--set cacheServer.image.tag=$(2) \
	--set cacheServer.scheduler.image.repository=$(3) \
	--set cacheServer.scheduler.image.tag=$(4) \
	--set cacheServerPrereq.enabled=$(CACHE_SERVER_PREREQ_ENABLED) \
	--set cacheServerPrereq.nvmeRaidSetup.image.repository=$(CACHE_SETUP_IMG) \
	--set-string cacheServerPrereq.nvmeRaidSetup.image.tag=$(IMAGE_TAG) \
	--wait --timeout $(HELM_TIMEOUT) --atomic $(HELM_ARGS)
endef

define helm_install_remote
$(HELM_BIN) upgrade --install cache-server oci://$(DOCKER_REGISTRY)/$(HELM_CHART_REPO) \
	--version $(HELM_CHART_VERSION) \
	--namespace $(HELM_NAMESPACE) --create-namespace \
	--set cacheServer.image.repository=$(CACHE_SERVER_IMG) \
	--set cacheServer.image.tag=$(IMAGE_TAG) \
	--set cacheServer.scheduler.image.repository=$(SCHEDULER_IMG) \
	--set cacheServer.scheduler.image.tag=$(IMAGE_TAG) \
	--set cacheServerPrereq.enabled=$(CACHE_SERVER_PREREQ_ENABLED) \
	--set cacheServerPrereq.nvmeRaidSetup.image.repository=$(CACHE_SETUP_IMG) \
	--set-string cacheServerPrereq.nvmeRaidSetup.image.tag=$(IMAGE_TAG) \
	--wait --timeout $(HELM_TIMEOUT) --atomic $(HELM_ARGS)
endef

# Login to ACR for Helm if the registry is an Azure Container Registry
define acr_login
@if echo "$(DOCKER_REGISTRY)" | grep -q "azurecr.io"; then \
	ACR_NAME=$$(echo "$(DOCKER_REGISTRY)" | cut -d. -f1); \
	echo "Logging into ACR $$ACR_NAME for Helm..."; \
	TOKEN=$$(az acr login --name "$$ACR_NAME" --expose-token --output tsv --query accessToken 2>/dev/null); \
	if [ -n "$$TOKEN" ]; then \
		echo "$$TOKEN" | $(HELM_BIN) registry login "$(DOCKER_REGISTRY)" --username 00000000-0000-0000-0000-000000000000 --password-stdin; \
	else \
		echo "Warning: Could not get ACR token, helm may fail if not already logged in"; \
	fi \
fi
endef

.PHONY: helm-prereq-install
helm-prereq-install: helm ## Deploy standalone NVMe prerequisites for older parent charts.
	$(HELM_BIN) upgrade --install dacs-prereq ./helm/dacs-prereq \
		--namespace $(HELM_NAMESPACE) --create-namespace \
		--set nvmeRaidSetup.image.repository=$(CACHE_SETUP_IMG) \
		--set-string nvmeRaidSetup.image.tag=$(IMAGE_TAG) \
		--wait --timeout $(HELM_TIMEOUT) --atomic $(HELM_ARGS)

.PHONY: helm-prereq-uninstall
helm-prereq-uninstall: helm ## Uninstall standalone NVMe prerequisites.
	$(HELM_BIN) uninstall dacs-prereq --namespace $(HELM_NAMESPACE) --ignore-not-found --wait

.PHONY: teardown-raid
teardown-raid: ## Tear down NVMe RAID arrays and mounts on all nodes (destructive).
	./deploy/scripts/aks/teardown-raid.sh

.PHONY: helm-install
helm-install: helm ## Deploy cache-server chart (minikube: local images, AKS: remote ACR chart).
ifeq ($(CLUSTER_TYPE),minikube)
	$(call helm_install,$(LOCAL_CACHE_SERVER_IMG),$(LOCAL_CACHE_SERVER_TAG),$(LOCAL_SCHEDULER_IMG),$(LOCAL_SCHEDULER_TAG))
else
	$(call acr_login)
	@echo "Installing cache-server from $(DOCKER_REGISTRY)/$(HELM_CHART_REPO):$(HELM_CHART_VERSION)"
	$(call helm_install_remote)
endif

.PHONY: helm-install-remote
helm-install-remote: helm ## Deploy cache-server chart from remote ACR registry (explicit).
	@echo "Installing cache-server from $(DOCKER_REGISTRY)/$(HELM_CHART_REPO):$(HELM_CHART_VERSION)"
	$(call helm_install_remote)

.PHONY: helm-install-local
helm-install-local: helm ## Deploy cache-server chart from local ./helm/cache-server with local images.
	$(call helm_install,$(LOCAL_CACHE_SERVER_IMG),$(LOCAL_CACHE_SERVER_TAG),$(LOCAL_SCHEDULER_IMG),$(LOCAL_SCHEDULER_TAG))

.PHONY: helm-uninstall
helm-uninstall: helm ## Uninstall cache-server chart.
	$(HELM_BIN) uninstall cache-server --namespace $(HELM_NAMESPACE) --ignore-not-found --wait

##@ DACS Cache Controller Helm (New Controller)

define helm_install_dacs_cache
$(HELM_BIN) dependency build ./$(DACS_CACHE_CHART_PATH)
$(HELM_BIN) upgrade --install dacs ./$(DACS_CACHE_CHART_PATH) \
	--namespace $(DACS_CACHE_NAMESPACE) --create-namespace \
	--set-string global.registry= \
	--set manager.image.repository=$(1) \
	--set manager.image.tag=$(2) \
	--set manager.cacheServerImage.repository=$(LOCAL_CACHE_SERVER_IMG) \
	--set manager.cacheServerImage.tag=$(LOCAL_CACHE_SERVER_TAG) \
	--set cacheServerPrereq.enabled=$(CACHE_SERVER_PREREQ_ENABLED) \
	--set cacheServerPrereq.nvmeRaidSetup.image.repository=$(CACHE_SETUP_IMG) \
	--set-string cacheServerPrereq.nvmeRaidSetup.image.tag=$(IMAGE_TAG) \
	--wait --timeout $(HELM_TIMEOUT) --atomic $(HELM_ARGS)
endef

define helm_install_dacs_cache_remote
$(HELM_BIN) upgrade --install dacs oci://$(DOCKER_REGISTRY)/$(DACS_CACHE_CHART_REPO) \
	--version $(DACS_CACHE_CHART_VERSION) \
	--namespace $(DACS_CACHE_NAMESPACE) --create-namespace \
	--set global.registry=$(DOCKER_REGISTRY) \
	--set manager.image.tag=$(IMAGE_TAG) \
	--set manager.cacheServerImage.tag=$(IMAGE_TAG) \
	--set cacheServerPrereq.enabled=$(CACHE_SERVER_PREREQ_ENABLED) \
	--set cacheServerPrereq.nvmeRaidSetup.image.repository=$(CACHE_SETUP_IMG) \
	--set-string cacheServerPrereq.nvmeRaidSetup.image.tag=$(IMAGE_TAG) \
	--wait --timeout $(HELM_TIMEOUT) --atomic $(HELM_ARGS)
endef

.PHONY: helm-dacs-install
helm-dacs-install: helm ## Deploy dacs chart (new controller).
ifeq ($(CLUSTER_TYPE),minikube)
	$(call helm_install_dacs_cache,$(LOCAL_CACHE_CONTROLLER_IMG),$(LOCAL_CACHE_CONTROLLER_TAG))
else
	$(call acr_login)
	@echo "Installing dacs from $(DOCKER_REGISTRY)/$(DACS_CACHE_CHART_REPO):$(DACS_CACHE_CHART_VERSION)"
	$(call helm_install_dacs_cache_remote)
endif

.PHONY: helm-dacs-uninstall
helm-dacs-uninstall: helm ## Uninstall dacs chart.
	$(HELM_BIN) uninstall dacs --namespace $(DACS_CACHE_NAMESPACE) --ignore-not-found --wait

##@ Unified Helm Deploy/Undeploy

.PHONY: deploy
deploy: helm ## Deploy cache system. Use CONTROLLER=old (default) or CONTROLLER=new.
ifeq ($(CONTROLLER),new)
	@echo "Deploying with new controller (dacs helm chart)..."
ifeq ($(CLUSTER_TYPE),minikube)
	@$(MAKE) helm-dacs-install
else
	@$(MAKE) helm-dacs-install CACHE_SERVER_PREREQ_ENABLED=true
endif
else
	@echo "Deploying with old controller (cache-server helm chart)..."
ifeq ($(CLUSTER_TYPE),minikube)
	@$(MAKE) helm-install
else
	@$(MAKE) helm-install CACHE_SERVER_PREREQ_ENABLED=true
endif
endif
	@echo "Deployment complete (CONTROLLER=$(CONTROLLER))."

.PHONY: undeploy
undeploy: helm ## Uninstall both helm charts (gracefully ignores missing).
	@echo "Uninstalling dacs and cache-server charts..."
	@$(MAKE) helm-dacs-uninstall
	@$(MAKE) helm-uninstall
	@$(MAKE) helm-prereq-uninstall
	@echo "Undeployment complete."

##@ Dependencies

.PHONY: bicep
bicep: $(BICEP) ## Download bicep locally if necessary.
$(BICEP): $(LOCALBIN)
	@[ -f "$(BICEP)" ] || { \
	echo "Downloading bicep $(BICEP_VERSION) for $(ARCH) ($(BICEP_ARCH))..."; \
	curl --fail --retry 5 --retry-delay 10 --retry-connrefused -Lo bicep https://github.com/Azure/bicep/releases/download/$(BICEP_VERSION)/bicep-linux-$(BICEP_ARCH); \
	chmod +x bicep; \
	mkdir -p $(LOCALBIN); \
	mv bicep $(BICEP); \
	}

.PHONY: helm
helm: $(HELM_BIN) ## Download helm locally if necessary.
$(HELM_BIN): $(LOCALBIN)
	@set -e; [ -f "$(HELM_BIN)" ] || { \
	echo "Downloading helm $(HELM_VERSION) for $(ARCH) ($(ARCH_SUFFIX))..."; \
	curl --fail --retry 5 --retry-delay 10 --retry-connrefused -Lo helm.tar.gz https://get.helm.sh/helm-$(HELM_VERSION)-linux-$(ARCH_SUFFIX).tar.gz; \
	tar -zxvf helm.tar.gz; \
	mv linux-$(ARCH_SUFFIX)/helm $(HELM_BIN); \
	rm -rf linux-$(ARCH_SUFFIX) helm.tar.gz; \
	}

.PHONY: kubelogin
kubelogin: $(KUBELOGIN) ## Download kubelogin locally if necessary.
$(KUBELOGIN): | $(LOCALBIN)
	@set -eu; \
	tmpdir=$$(mktemp -d); \
	trap 'rm -f "$$tmpdir/kubectl"; rmdir "$$tmpdir"' EXIT; \
	az aks install-cli --install-location "$$tmpdir/kubectl" \
		--kubelogin-install-location "$(KUBELOGIN)" --kubelogin-version "$(KUBELOGIN_VERSION)"

##@ Perf Profiling (CPU flamegraphs via kubectl-prof)

# Perf settings
PERF_DURATION ?= 2m
PERF_NAMESPACE ?= cache-server
PERF_OUTPUT_DIR ?= $(shell pwd)/perf-results
FLAMEGRAPH_DIR ?= $(shell pwd)/.local/FlameGraph
PERF_SERVER_LABEL ?= app=cacheserver
PERF_CLIENT_LABEL ?= dacs.azure.com/test-pod=true
PERF_LANG ?= clang++
KUBECTL_PROF_VERSION ?= 1.11.0

.PHONY: install-kubectl-prof
install-kubectl-prof: ## Install kubectl-prof plugin.
	@if command -v kubectl-prof >/dev/null 2>&1; then \
		echo "kubectl-prof already installed: $$(kubectl-prof --version 2>/dev/null || echo 'unknown version')"; \
	else \
		echo "Installing kubectl-prof $(KUBECTL_PROF_VERSION)..."; \
		wget -q https://github.com/josepdcs/kubectl-prof/releases/download/$(KUBECTL_PROF_VERSION)/kubectl-prof_$(KUBECTL_PROF_VERSION)_linux_$(ARCH_SUFFIX).tar.gz; \
		tar xzf kubectl-prof_$(KUBECTL_PROF_VERSION)_linux_$(ARCH_SUFFIX).tar.gz kubectl-prof; \
		sudo install kubectl-prof /usr/local/bin/; \
		rm -f kubectl-prof kubectl-prof_$(KUBECTL_PROF_VERSION)_linux_$(ARCH_SUFFIX).tar.gz; \
		echo "kubectl-prof $(KUBECTL_PROF_VERSION) installed"; \
	fi

$(FLAMEGRAPH_DIR)/flamegraph.pl:
	@mkdir -p $(FLAMEGRAPH_DIR)
	@curl -fsSL -o $@ https://raw.githubusercontent.com/brendangregg/FlameGraph/master/flamegraph.pl
	@chmod +x $@

# Convert any .txt without a matching .svg
define generate_flamegraphs
	@for RAW in $(1)/*.txt; do \
		[ -f "$$RAW" ] || continue; \
		SVG="$${RAW%.txt}.svg"; \
		if [ ! -f "$$SVG" ]; then \
			$(FLAMEGRAPH_DIR)/flamegraph.pl "$$RAW" > "$$SVG"; \
			echo "Flamegraph: $$SVG"; \
		fi; \
	done
endef

# $(1) = label selector, $(2) = output subdir
define perf_record
	@mkdir -p $(PERF_OUTPUT_DIR)/$(2)
	kubectl prof --selector $(1) -n $(PERF_NAMESPACE) \
		-t $(PERF_DURATION) -l $(PERF_LANG) -o raw --tool perf \
		--local-path=$(PERF_OUTPUT_DIR)/$(2)
	$(call generate_flamegraphs,$(PERF_OUTPUT_DIR)/$(2))
endef

.PHONY: perf-record-server
perf-record-server: $(FLAMEGRAPH_DIR)/flamegraph.pl ## Profile all CacheServer pods and generate flamegraphs.
	$(call perf_record,$(PERF_SERVER_LABEL),server)

.PHONY: perf-record-client
perf-record-client: $(FLAMEGRAPH_DIR)/flamegraph.pl ## Profile PerfClient pods (by label selector) and generate flamegraphs.
	$(call perf_record,$(PERF_CLIENT_LABEL),perf-client)
