#!/usr/bin/env bash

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

# Deletes AKS test resource groups left behind by pipeline runs whose teardown did not complete
# (agent loss, timeouts, cancellations, transient failures). Only groups created by the AKS test
# pipelines are touched: tagged createdBy=cache-server-tests (main.bicep with isTest=true), named
# aks-<stage>-<BuildId>, and older than --max-age-hours.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
    echo "Usage: $0 [--max-age-hours <hours>] [--what-if]"
    echo "  --max-age-hours  Minimum age of a test resource group before it is deleted (default: 24)"
    echo "  --what-if        Only print the resource groups that would be deleted"
    exit 1
}

MAX_AGE_HOURS=24
WHAT_IF=false
while [[ "$#" -gt 0 ]]; do
    case $1 in
        --max-age-hours) MAX_AGE_HOURS="$2"; shift ;;
        --what-if) WHAT_IF=true ;;
        *) usage ;;
    esac
    shift
done

if ! [[ "$MAX_AGE_HOURS" =~ ^[0-9]+$ ]]; then
    echo "Error: --max-age-hours must be a whole number of hours."
    usage
fi

cutoff=$(date -u -d "-${MAX_AGE_HOURS} hours" +%s)
test_groups=$(az group list --tag createdBy=cache-server-tests --query "[].[name, tags.createdAt]" --output tsv)
stale_count=0

while IFS=$'\t' read -r name created_at; do
    [[ "$name" =~ ^aks-[a-z-]+-[0-9]+$ ]] || continue
    # GNU date treats a blank timestamp as midnight, not a parse error.
    [[ "$created_at" =~ [^[:space:]] ]] || continue
    created=$(date -u -d "$created_at" +%s 2>/dev/null) || continue
    (( created < cutoff )) || continue
    stale_count=$((stale_count + 1))

    if [[ "$WHAT_IF" == "true" ]]; then
        echo "What if: deleting stale test resource group $name (created $created_at)"
        continue
    fi

    echo "Deleting stale test resource group $name (created $created_at)"
    # The test pipeline created the whole group, so skip clean.sh's unmanaged-resource check: groups from older
    # template versions contain untagged resources and would otherwise never be deleted.
    "$SCRIPT_DIR/clean.sh" --resource-group "$name" --force < /dev/null \
        || echo "##vso[task.logissue type=warning]Failed to clean up stale test resource group $name."
done <<< "$test_groups"

echo "Found $stale_count stale test resource groups older than $MAX_AGE_HOURS hours."
