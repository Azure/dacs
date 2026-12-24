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

#pragma once

#include "cache.pb.h"
#include "ResponseCode.h"
#include <cstddef>
#include <cstdint>
#include <optional>

using namespace cache;   

enum class Transport { Tcp = 0, Ib = 1, Count = 2 };

// Per-request latency breakdown (ms); each field is set only when a valid measurement exists.
struct RequestTiming
{
    std::optional<double> totalMs;
    std::optional<double> queuingMs;
    std::optional<double> transferMs;
    std::optional<double> diskReadMs;
    std::optional<double> diskWriteMs;
};

class Metrics {
    
    public:

        static void Init();
        static void IncrementActiveConnections();
        static void DecrementActiveConnections();
        static void RegisterRequest(Transport transport, Request::TypeCase requestType,
                                    ResponseCode responseCode, std::size_t fileSize, const RequestTiming& timing);
        static void UpdateCacheSize(std::size_t nBytes);
        static void SetListenBacklogMax(std::size_t backlog);
        static void IncrementAcceptQueueOverflows(uint64_t delta);
        static void IncrementListenDrops(uint64_t delta);
        static void IncrementSynQueueFullDrops(uint64_t delta);
        static void IncrementSynCookiesSent(uint64_t delta);
        static void IncrementPassiveOpens(uint64_t delta);
        static void UpdateOpenFdCount(std::size_t count);
        static void IncrementAcceptError(int errnum);

        // TachyonKV locator cache metrics
        static void IncrementLocatorLookups(bool bHit);
        static void IncrementLocatorRegistrations();
        static void IncrementLocatorUnregisterMissingGeneration();
        static void IncrementLocatorUnregisterNotFound();
        static void IncrementTTLExtensions();
        static void UpdateLocatorCounts();
};