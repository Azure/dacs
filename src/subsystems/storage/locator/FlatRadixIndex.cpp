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
#include "FlatRadixIndex.h"
#include "LoggingApi.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <iterator>
#include <utility>
//---------------------------------------------------------------------------------------------------------------------
//
// Lock-ordering invariant
// -----------------------
// Entries are sharded across NUM_LOCATOR_BUCKETS buckets, each guarded by its own mutex.
// Register, Unregister and expiry cleanup change a child and its parent's links together.
// Acquire the lower bucket first, locking only once if both keys share a bucket.
// Release these locks before cascading an explicit removal, one descendant at a time.
//
//---------------------------------------------------------------------------------------------------------------------

namespace kvclient
{

namespace
{

//---------------------------------------------------------------------------------------------------------------------
class BucketLocks
{
  public:
    BucketLocks(std::vector<std::mutex>& mutexes, uint32_t child, uint32_t parent)
        : m_lower(mutexes[std::min(child, parent)])
    {
        if (child != parent)
        {
            m_higher = std::unique_lock<std::mutex>(mutexes[std::max(child, parent)]);
        }
    }

  private:
    std::lock_guard<std::mutex> m_lower;
    std::unique_lock<std::mutex> m_higher;
};

//---------------------------------------------------------------------------------------------------------------------
// Push a child's storage_key into its parent's child list (deduplicated).
// Caller must hold the lock for the bucket owning strParentKey.
//---------------------------------------------------------------------------------------------------------------------
void AddChildLocked(std::unordered_map<std::string, LocatorEntry>& parentMap,
                    const std::string& strParentKey, const std::string& strChildKey)
{
    auto it = parentMap.find(strParentKey);
    if (it == parentMap.end())
    {
        // Parent not registered (yet) - the child is still registered independently.
        LOG_WARN("FlatRadixIndex: parent entry {} not found while linking child {}",
                 strParentKey, strChildKey);
        return;
    }

    auto& children = it->second.m_vChildren;
    if (std::find(children.begin(), children.end(), strChildKey) == children.end())
    {
        children.push_back(strChildKey);
    }
}

//---------------------------------------------------------------------------------------------------------------------
// Remove a child's storage_key from its parent's child list, if present.
// Caller must hold the lock for the bucket owning strParentKey.
//---------------------------------------------------------------------------------------------------------------------
void RemoveChildLocked(std::unordered_map<std::string, LocatorEntry>& parentMap,
                       const std::string& strParentKey, const std::string& strChildKey)
{
    auto it = parentMap.find(strParentKey);
    if (it == parentMap.end())
    {
        return;
    }

    auto& children = it->second.m_vChildren;
    children.erase(std::remove(children.begin(), children.end(), strChildKey), children.end());
}

} // namespace

//---------------------------------------------------------------------------------------------------------------------
FlatRadixIndex::FlatRadixIndex()
    : m_vEntries(NUM_LOCATOR_BUCKETS)
    , m_vMutexes(NUM_LOCATOR_BUCKETS)
{
}

//---------------------------------------------------------------------------------------------------------------------
uint64_t FlatRadixIndex::Register(const std::string& strKey, const std::string& strParentKey,
                                  const std::string& strRootKey, const ContentReplica& replica)
{
    const uint32_t nChildBucket = GetBucketIndex(strKey);
    const uint32_t nParentBucket = strParentKey.empty() ? nChildBucket : GetBucketIndex(strParentKey);
    const uint64_t nNowMs = NowMs();
    BucketLocks locks(m_vMutexes, nChildBucket, nParentBucket);
    auto [it, inserted] = m_vEntries[nChildBucket].try_emplace(
        strKey, strKey, nNowMs, strParentKey, strRootKey);
    auto& entry = it->second;
    if (!inserted && (entry.m_strParentKey != strParentKey || entry.m_strRootKey != strRootKey))
    {
        LOG_WARN("FlatRadixIndex: skipping re-registration of {} - parent/root ({}/{}) differs "
                 "from stored ({}/{})",
                 strKey, strParentKey, strRootKey, entry.m_strParentKey, entry.m_strRootKey);
        return 0;
    }

    const auto generation = RegisterReplicaLocked(entry, replica);
    if (!strParentKey.empty())
    {
        AddChildLocked(m_vEntries[nParentBucket], strParentKey, strKey);
    }
    return generation;
}

//---------------------------------------------------------------------------------------------------------------------
std::optional<LocatorEntry> FlatRadixIndex::Lookup(const std::string& strKey) const
{
    const uint32_t nBucket = GetBucketIndex(strKey);
    std::lock_guard<std::mutex> lock(m_vMutexes[nBucket]);

    const auto& map = m_vEntries[nBucket];
    auto it = map.find(strKey);
    if (it == map.end())
    {
        return std::nullopt;
    }
    return it->second;
}

//---------------------------------------------------------------------------------------------------------------------
bool FlatRadixIndex::Refresh(const std::string& strKey, uint32_t nNodeId, uint64_t nNewExpiresAt)
{
    const uint32_t nBucket = GetBucketIndex(strKey);
    std::lock_guard<std::mutex> lock(m_vMutexes[nBucket]);

    auto& map = m_vEntries[nBucket];
    auto it = map.find(strKey);
    if (it == map.end())
    {
        return false;
    }

    // TTL refresh targets cache-tier replicas by node id; the durable blob replica has its own
    // soft-TTL (bumped via re-register by the refresh-hot sweep), so it is never touched here.
    auto& replicas = it->second.m_vReplicas;
    auto replicaIt = std::find_if(replicas.begin(), replicas.end(),
        [nNodeId](const ContentReplica& r) { return r.m_tier == ReplicaTier::Cache && r.m_nNodeId == nNodeId; });

    if (replicaIt == replicas.end())
    {
        return false;
    }

    replicaIt->m_nExpiresAt = nNewExpiresAt;
    replicaIt->m_nLastRefreshed = NowMs();
    return true;
}

//---------------------------------------------------------------------------------------------------------------------
bool FlatRadixIndex::Unregister(const std::string& strKey, uint32_t nNodeId,
                                uint64_t nExpectedGeneration)
{
    const uint32_t nChildBucket = GetBucketIndex(strKey);

    // Peek the entry's parent so we know whether a second (parent) lock is required.
    std::string strParentKey;
    {
        std::lock_guard<std::mutex> lock(m_vMutexes[nChildBucket]);
        const auto& map = m_vEntries[nChildBucket];
        auto it = map.find(strKey);
        if (it == map.end())
        {
            return false;
        }
        strParentKey = it->second.m_strParentKey;
    }

    const uint32_t nParentBucket = strParentKey.empty() ? nChildBucket : GetBucketIndex(strParentKey);
    std::vector<std::string> vChildrenToCascade;
    {
        BucketLocks locks(m_vMutexes, nChildBucket, nParentBucket);
        auto& map = m_vEntries[nChildBucket];
        auto it = map.find(strKey);
        if (it == map.end() || it->second.m_strParentKey != strParentKey ||
            !UnregisterReplicaLocked(it->second, nNodeId, nExpectedGeneration))
        {
            return false;
        }

        if (!it->second.HasReplicas())
        {
            vChildrenToCascade = std::move(it->second.m_vChildren);
            map.erase(it);
            if (!strParentKey.empty())
            {
                RemoveChildLocked(m_vEntries[nParentBucket], strParentKey, strKey);
            }
        }
    }

    CascadeDeleteDescendants(std::move(vChildrenToCascade));
    return true;
}

//---------------------------------------------------------------------------------------------------------------------
size_t FlatRadixIndex::PurgeExpired()
{
    const uint64_t nNowMs = NowMs();
    size_t nTotalPurged = 0;

    std::vector<std::pair<std::string, std::string>> vExpiredChildren;

    for (uint32_t i = 0; i < NUM_LOCATOR_BUCKETS; ++i)
    {
        auto& map = m_vEntries[i];
        vExpiredChildren.clear();
        {
            std::lock_guard<std::mutex> lock(m_vMutexes[i]);
            for (auto it = map.begin(); it != map.end();)
            {
                auto& entry = it->second;
                // Defer removal of a child's last replica until we can lock its parent too.
                if (!entry.m_strParentKey.empty() &&
                    std::all_of(entry.m_vReplicas.begin(), entry.m_vReplicas.end(),
                        [nNowMs](const ContentReplica& replica) { return replica.IsExpired(nNowMs); }))
                {
                    vExpiredChildren.emplace_back(entry.m_strParentKey, it->first);
                    ++it;
                    continue;
                }
                nTotalPurged += PurgeExpiredReplicasLocked(entry, nNowMs);
                it = entry.HasReplicas() ? std::next(it) : map.erase(it);
            }
        }

        for (const auto& [strParentKey, strChildKey] : vExpiredChildren)
        {
            const uint32_t nParentBucket = GetBucketIndex(strParentKey);
            BucketLocks locks(m_vMutexes, i, nParentBucket);
            auto it = map.find(strChildKey);
            if (it == map.end() || it->second.m_strParentKey != strParentKey)
            {
                continue;
            }

            // A concurrent refresh or registration may have made the child live again.
            nTotalPurged += PurgeExpiredReplicasLocked(it->second, nNowMs);
            if (!it->second.HasReplicas())
            {
                RemoveChildLocked(m_vEntries[nParentBucket], strParentKey, strChildKey);
                map.erase(it);
            }
        }
    }
    return nTotalPurged;
}

//---------------------------------------------------------------------------------------------------------------------
PrefixLookupResult FlatRadixIndex::PrefixLookup(const std::string& strBaseParentKey,
                                                std::span<const std::string> vStorageKeys,
                                                uint64_t nNowMs) const
{
    PrefixLookupResult result;

    // The parent of the first block is strBaseParentKey; thereafter each block's parent is
    // the previous block's storage_key (a chain is parent-linked by construction).
    const std::string* pExpectedParent = &strBaseParentKey;

    size_t i = 0;
    for (; i < vStorageKeys.size(); ++i)
    {
        const std::string& strKey = vStorageKeys[i];
        auto entry = Lookup(strKey);

        // Stop at the first absent block or parent mismatch (broken chain).
        if (!entry.has_value() || entry->m_strParentKey != *pExpectedParent)
        {
            break;
        }

        // Select this block's replica, preferring a warm cache replica and falling back to the
        // durable blob replica (see LocatorEntry::SelectLiveReplica). A block with no live replica
        // of either tier breaks the usable prefix just like an absent block: the chain must be
        // contiguous, so stop here and report the rest missing. The selected replica keeps its
        // tier, which the RPC handler maps to node_replica (Cache) or blob_ref (Blob).
        const ContentReplica* pSelected = entry->SelectLiveReplica(nNowMs);
        if (pSelected == nullptr)
        {
            break;
        }

        result.selected.push_back(*pSelected);
        ++result.matched_count;

        // Advance the cursor: the next block's parent is this block's storage_key.
        pExpectedParent = &strKey;
    }

    return result;
}

//---------------------------------------------------------------------------------------------------------------------
void FlatRadixIndex::ForEachEntry(const std::function<void(const LocatorEntry&)>& fn) const
{
    for (uint32_t i = 0; i < NUM_LOCATOR_BUCKETS; ++i)
    {
        std::lock_guard<std::mutex> lock(m_vMutexes[i]);
        for (const auto& item : m_vEntries[i])
        {
            fn(item.second);
        }
    }
}

//---------------------------------------------------------------------------------------------------------------------
void FlatRadixIndex::CascadeDeleteDescendants(std::vector<std::string> vChildKeys)
{
    // Iterative BFS/DFS over the subtree. Only one bucket lock is held at a time: each node
    // is erased under its own bucket lock, and its children are enqueued for the same
    // treatment. No parent-link fix-up is needed - every ancestor in the cascade is being
    // deleted too - so a single lock per node suffices and cannot deadlock.
    while (!vChildKeys.empty())
    {
        const std::string strKey = std::move(vChildKeys.back());
        vChildKeys.pop_back();

        const uint32_t nBucket = GetBucketIndex(strKey);
        std::lock_guard<std::mutex> lock(m_vMutexes[nBucket]);

        auto& map = m_vEntries[nBucket];
        auto it = map.find(strKey);
        if (it == map.end())
        {
            continue;
        }

        // Enqueue this node's children before erasing it, then drop the node entirely
        // regardless of any replicas it still holds.
        for (const auto& strChildKey : it->second.m_vChildren)
        {
            vChildKeys.push_back(strChildKey);
        }
        RecordRemoval(it->second.m_vReplicas.size(), /*bEntryRemoved=*/true);
        map.erase(it);
    }
}

//---------------------------------------------------------------------------------------------------------------------
uint32_t FlatRadixIndex::GetBucketIndex(const std::string& strKey) const
{
    return static_cast<uint32_t>(std::hash<std::string>{}(strKey) % NUM_LOCATOR_BUCKETS);
}

//---------------------------------------------------------------------------------------------------------------------
uint64_t FlatRadixIndex::NowMs()
{
    // Must match the epoch used to STAMP replica expiry (KVClient Impl::NowMs) and the epoch the
    // cache server uses to CHECK it. Replica expiry is a cross-host absolute timestamp, so this
    // uses system_clock (shared UNIX epoch), not steady_clock (per-host, non-comparable).
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

} // namespace kvclient
