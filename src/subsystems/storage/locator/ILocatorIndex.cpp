// Copyright (c) Microsoft Corporation.
// Licensed under the Apache License, Version 2.0.

#include "ILocatorIndex.h"

#include <algorithm>
#include <atomic>
#include <random>

namespace kvclient
{

uint64_t ILocatorIndex::NewRegistrationGeneration()
{
    // Randomize the starting point to reduce reuse across restarts. Generations are
    // compared only for equality; this is not a persistent, globally ordered epoch.
    static std::atomic<uint64_t> sequence{[] {
        std::random_device random;
        return std::uniform_int_distribution<uint64_t>(0, UINT64_MAX - 1)(random);
    }()};
    return NewRegistrationGeneration(sequence);
}

uint64_t ILocatorIndex::NewRegistrationGeneration(std::atomic<uint64_t>& sequence)
{
    uint64_t generation;
    do
    {
        generation = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    } while (generation == 0);
    return generation;
}

uint64_t ILocatorIndex::RegisterReplicaLocked(LocatorEntry& entry, ContentReplica replica)
{
    replica.m_nRegistrationGeneration = NewRegistrationGeneration();
    auto& replicas = entry.m_vReplicas;
    auto it = std::find_if(replicas.begin(), replicas.end(),
        [&replica](const ContentReplica& current) { return current.SameSlotAs(replica); });
    if (it != replicas.end())
    {
        *it = replica;
    }
    else
    {
        replicas.push_back(replica);
        if (replicas.size() == 1)
        {
            m_nEntryCount.fetch_add(1, std::memory_order_relaxed);
        }
        m_nReplicaCount.fetch_add(1, std::memory_order_relaxed);
    }
    return replica.m_nRegistrationGeneration;
}

bool ILocatorIndex::UnregisterReplicaLocked(LocatorEntry& entry, uint32_t nNodeId,
                                            uint64_t nExpectedGeneration)
{
    auto& replicas = entry.m_vReplicas;
    auto it = std::find_if(replicas.begin(), replicas.end(), [nNodeId](const ContentReplica& replica) {
        return replica.m_tier == ReplicaTier::Cache && replica.m_nNodeId == nNodeId;
    });
    if (it == replicas.end() ||
        (nExpectedGeneration != 0 && it->m_nRegistrationGeneration != nExpectedGeneration))
    {
        return false;
    }
    replicas.erase(it);
    RecordRemoval(1, replicas.empty());
    return true;
}

size_t ILocatorIndex::PurgeExpiredReplicasLocked(LocatorEntry& entry, uint64_t nNowMs)
{
    const size_t nRemoved = entry.PurgeExpiredReplicas(nNowMs);
    if (nRemoved != 0)
    {
        RecordRemoval(nRemoved, !entry.HasReplicas());
    }
    return nRemoved;
}

void ILocatorIndex::RecordRemoval(size_t nReplicas, bool bEntryRemoved)
{
    m_nReplicaCount.fetch_sub(nReplicas, std::memory_order_relaxed);
    if (bEntryRemoved)
    {
        m_nEntryCount.fetch_sub(1, std::memory_order_relaxed);
    }
}

} // namespace kvclient
