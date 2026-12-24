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

#include <prometheus/exposer.h>
#include <prometheus/gauge.h>
#include <prometheus/histogram.h>
#include <prometheus/registry.h>
#include <prometheus/counter.h>
#include <array>
#include <unordered_map>
#include <vector>
#include "ResponseCode.h"
#include "cache.pb.h"

using namespace cache;

class MetricsStore
{
  public:
    std::shared_ptr<prometheus::Exposer> m_pExposer;
    std::shared_ptr<prometheus::Registry> m_spRegistry;
    std::string m_serverHostName;
    std::string m_sExposerAddress;
    prometheus::Gauge* m_pActiveConnectionsGauge;
    prometheus::Gauge* m_pCacheSizeGauge;
    prometheus::Gauge* m_pListenBacklogMaxGauge;
    // Indexed by [transport][requestType].
    std::vector<std::vector<prometheus::Histogram*>> m_vecSuccessfulRequestLatencies;
    // Indexed by [transport][requestType][responseCode].
    std::vector<std::vector<std::vector<prometheus::Counter*>>> m_vecRequestCounter;
    // Indexed by [transport].
    std::vector<prometheus::Histogram*> m_vecDownloadRequestSizeHistogram;
    std::vector<prometheus::Histogram*> m_vecUploadRequestSizeHistogram;
    // Download-latency phase durations (ms), indexed by [transport]. Queuing and disk-read are RDMA-only (nullptr for TCP).
    std::vector<prometheus::Histogram*> m_vecQueuingDuration;
    std::vector<prometheus::Histogram*> m_vecDownloadTransferDuration;
    std::vector<prometheus::Histogram*> m_vecDiskReadDuration;
    // Upload-latency phase durations (ms), indexed by [transport]. Queuing is RDMA-only (nullptr for TCP).
    std::vector<prometheus::Histogram*> m_vecUploadQueuingDuration;
    std::vector<prometheus::Histogram*> m_vecUploadTransferDuration;
    std::vector<prometheus::Histogram*> m_vecDiskWriteDuration;
    prometheus::Counter* m_pAcceptQueueOverflowsCounter;
    prometheus::Counter* m_pListenDropsCounter;
    prometheus::Counter* m_pSynQueueFullDropsCounter;
    prometheus::Counter* m_pSynCookiesSentCounter;
    prometheus::Counter* m_pPassiveOpensCounter;
    prometheus::Gauge* m_pOpenFdCountGauge;
    prometheus::Family<prometheus::Counter>* m_pAcceptErrorsFamily;
    std::unordered_map<int, prometheus::Counter*> m_mapAcceptErrorCounters;
    constexpr static std::array<const char*, (int)Request::TypeCase::kEndmarker> m_arrRequestTypes = {
        "Unknown",
        "Reserved1",
        "Upload",
        "Download",
        "Reserved4",
        "Reserved5",
        "Delete",
        "Ibinit",
        "Getcachelastaccesstimedistributionrequest",
        "Getcacheservers",
        "Reserved10",
        "LocatorRegister",
        "LocatorLookup",
        "LocatorRefresh",
        "LocatorUnregister",
        "LocatorPrefixLookup",
        "LocatorRegisterChain",
    };
    constexpr static std::array<const char*, (int)ResponseCode::END_MARKER> m_arrResponseCodes = {
      "Success",
      "InvalidTransition",
      "BadRequest",
      "InternalError",
      "NetworkError",
      "NotSet"
  };
    constexpr static std::array<const char*, 2> m_arrTransports = { "tcp", "ib" };
    static MetricsStore s_instance;

    // TachyonKV locator cache metrics
    prometheus::Counter* m_pLocatorLookupsHit = nullptr;
    prometheus::Counter* m_pLocatorLookupsMiss = nullptr;
    prometheus::Counter* m_pLocatorRegistrations = nullptr;
    prometheus::Counter* m_pLocatorUnregisterMissingGeneration = nullptr;
    prometheus::Counter* m_pLocatorUnregisterNotFound = nullptr;
    prometheus::Counter* m_pTTLExtensions = nullptr;
    prometheus::Gauge* m_pLocatorEntryCount = nullptr;
    prometheus::Gauge* m_pLocatorReplicaCount = nullptr;
};