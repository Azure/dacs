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

#include "Metrics.h"

#include <iostream>
#include <string>
#include <string_view>

#include "Logger.h"
#include "MetricsStore.h"
#include "StorageMetrics.h"
#include "Utils.h"
#include "ServerLocatorCache.h"
#include <string>

using namespace std;

//---------------------------------------------------------------------------------------------------------------------
MetricsStore MetricsStore::s_instance;
//---------------------------------------------------------------------------------------------------------------------
void Metrics::Init()
{    
    static_assert(MetricsStore::m_arrRequestTypes.size() == Request::TypeCase::kEndmarker,
              "Request::TypeCase and MetricsStore::m_arrRequestTypes are out of sync");
    static_assert(MetricsStore::m_arrResponseCodes.size() == (int)ResponseCode::END_MARKER,
              "ResponseCode and MetricsStore::m_arrResponseCodes are out of sync");
    static_assert(MetricsStore::m_arrTransports.size() == static_cast<size_t>(Transport::Count),
                  "Transport and MetricsStore::m_arrTransports are out of sync");

    LOG_INFO("Initializing cache server metrics");
    MetricsStore::s_instance.m_spRegistry = std::make_shared<prometheus::Registry>();
    MetricsStore::s_instance.m_sExposerAddress = "0.0.0.0:" + GetCacheServerMetricPort();
    MetricsStore::s_instance.m_pExposer = std::make_shared<prometheus::Exposer>(MetricsStore::s_instance.m_sExposerAddress);
    MetricsStore::s_instance.m_pExposer->RegisterCollectable(MetricsStore::s_instance.m_spRegistry);
    MetricsStore::s_instance.m_serverHostName = GetServerHostName();

    STORAGE_METRIC_INITIALIZE();
    const Dacs::Metrics::Labels defaultLabels{{"instance", MetricsStore::s_instance.m_serverHostName}};
    STORAGE_METRIC_REGISTER("cache_server_request_counter", "Number of requests.", defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_request_latency_ms",
                            "Successful request latency: TCP worker handling, IB enqueue to response SEND completion.",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_download_request_size_bytes", "Size of download requests.", defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_upload_request_size_bytes", "Size of upload requests.", defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_download_transfer_latency_ms",
                            "Successful download transfer latency: TCP Sendfile duration, IB SEND post to completion.",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_download_queuing_latency_ms",
                            "Time a download waits in the server's request handler queue before processing.",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_download_disk_read_latency_ms",
                            "Disk read latency during download (RDMA).",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_upload_queuing_latency_ms",
                            "Time an upload waits in the server's request handler queue before processing.",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_upload_disk_write_latency_ms",
                            "Upload file-write latency, including fsync when enabled; excludes network receive time.",
                            defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_successful_upload_response_transfer_latency_ms",
                            "Successful upload response transfer latency: TCP Send duration, IB SEND post to completion.",
                            defaultLabels);

    STORAGE_METRIC_REGISTER("cache_server_ib_request_counter",
        "Number of IB requests enqueued in the normal queue.", defaultLabels);
    STORAGE_METRIC_REGISTER("cache_server_ib_high_priority_request_counter",
        "Number of IB requests enqueued in the high-priority queue.", defaultLabels);

    MetricsStore::s_instance.m_pActiveConnectionsGauge = &prometheus::BuildGauge()
            .Name("cache_server_active_connections")
            .Help("Number of active connections.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
    MetricsStore::s_instance.m_pCacheSizeGauge = &prometheus::BuildGauge()
            .Name("cache_server_cache_size_bytes")
            .Help("Size of the cache in bytes.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pListenBacklogMaxGauge = &prometheus::BuildGauge()
            .Name("cache_server_listen_backlog_max")
            .Help("Configured listen backlog passed to listen().")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pAcceptQueueOverflowsCounter = &prometheus::BuildCounter()
            .Name("cache_server_accept_queue_overflows_total")
            .Help("Total accept queue overflows from TcpExt.ListenOverflows.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pListenDropsCounter = &prometheus::BuildCounter()
            .Name("cache_server_listen_drops_total")
            .Help("Total listen drops from TcpExt.ListenDrops.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pSynQueueFullDropsCounter = &prometheus::BuildCounter()
            .Name("cache_server_syn_queue_full_drops_total")
            .Help("Total SYN request queue drops from TcpExt.TCPReqQFullDrop.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pSynCookiesSentCounter = &prometheus::BuildCounter()
            .Name("cache_server_syn_cookies_sent_total")
            .Help("Total SYN cookies sent from TcpExt.TCPReqQFullDoCookies.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pPassiveOpensCounter = &prometheus::BuildCounter()
            .Name("cache_server_passive_opens_total")
            .Help("Total PassiveOpens from Tcp.PassiveOpens via nstat.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pOpenFdCountGauge = &prometheus::BuildGauge()
            .Name("cache_server_open_fds")
            .Help("Current number of open file descriptors from /proc/sys/fs/file-nr.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
        MetricsStore::s_instance.m_pAcceptErrorsFamily = &prometheus::BuildCounter()
            .Name("cache_server_accept_errors_total")
            .Help("Total accept() errors, labeled by errno value.")
            .Register(*MetricsStore::s_instance.m_spRegistry);

    size_t nSize = MetricsStore::m_arrRequestTypes.size();
    size_t nTransports = MetricsStore::m_arrTransports.size();
    size_t requestVecSize = MetricsStore::m_arrResponseCodes.size();
    MetricsStore::s_instance.m_vecSuccessfulRequestLatencies.assign(nTransports, std::vector<prometheus::Histogram*>(nSize));
    MetricsStore::s_instance.m_vecRequestCounter.assign(nTransports, std::vector<std::vector<prometheus::Counter*>>(nSize, std::vector<prometheus::Counter*>(requestVecSize)));
    MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram.resize(nTransports);
    MetricsStore::s_instance.m_vecUploadRequestSizeHistogram.resize(nTransports);
    MetricsStore::s_instance.m_vecQueuingDuration.assign(nTransports, nullptr);
    MetricsStore::s_instance.m_vecDownloadTransferDuration.assign(nTransports, nullptr);
    MetricsStore::s_instance.m_vecDiskReadDuration.assign(nTransports, nullptr);
    MetricsStore::s_instance.m_vecUploadQueuingDuration.assign(nTransports, nullptr);
    MetricsStore::s_instance.m_vecUploadTransferDuration.assign(nTransports, nullptr);
    MetricsStore::s_instance.m_vecDiskWriteDuration.assign(nTransports, nullptr);

    for (size_t t = 0; t < nTransports; t++)
    {
        std::string transport = MetricsStore::m_arrTransports[t];
        // Sub-millisecond resolution (IB transfer/disk-read are often <1 ms) plus the existing coarse tail.
        prometheus::Histogram::BucketBoundaries buckets = {0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 500.0, 1000.0, 2500.0, 5000.0, 10000.0};
        for (size_t i = 0; i < nSize; i++)
        {
            std::string str = MetricsStore::m_arrRequestTypes[i];
            MetricsStore::s_instance.m_vecSuccessfulRequestLatencies[t][i] =
                &prometheus::BuildHistogram()
                     .Name("cache_server_successful_request_latency_ms")
                     .Help("Successful request latency: TCP worker handling, IB enqueue to response SEND completion.")
                     .Register(*MetricsStore::s_instance.m_spRegistry)
                     .Add({{"instance", MetricsStore::s_instance.m_serverHostName},
                           {"transport", transport},
                           {"request_type", str},
                           {"status", MetricsStore::m_arrResponseCodes[static_cast<size_t>(ResponseCode::SUCCESS)]}},
                          buckets);

            for( size_t j = 0; j < requestVecSize; j++)
            {
                std::string errorCode = MetricsStore::m_arrResponseCodes[j];
                MetricsStore::s_instance.m_vecRequestCounter[t][i][j] = &prometheus::BuildCounter()
                        .Name("cache_server_request_counter")
                        .Help("Number of requests.")
                        .Register(*MetricsStore::s_instance.m_spRegistry)
                        .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"transport", transport}, {"request_type", str}, {"status", errorCode}});
            }
        }

        prometheus::Histogram::BucketBoundaries sizeBuckets = {131072, 524288, 1048576, 4194304, 16777216, 33554432, 67108864};
        MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[t] = &prometheus::BuildHistogram()
                .Name("cache_server_download_request_size_bytes")
                .Help("Size of download requests with successful operation and response sending.")
                .Register(*MetricsStore::s_instance.m_spRegistry)
                .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"transport", transport}}, sizeBuckets);
        MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[t] = &prometheus::BuildHistogram().
                Name("cache_server_upload_request_size_bytes")
                .Help("Size of upload requests with successful operation and response sending.")
                .Register(*MetricsStore::s_instance.m_spRegistry)
                .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"transport", transport}}, sizeBuckets);

        // Transfer and upload disk-write are available on both transports; queuing and disk-read are RDMA-only.
        auto registerLatencyPhase = [&](const char* name, const char* help)
        {
            return &prometheus::BuildHistogram()
                    .Name(name)
                    .Help(help)
                    .Register(*MetricsStore::s_instance.m_spRegistry)
                .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"transport", transport}}, buckets);
        };
        MetricsStore::s_instance.m_vecDownloadTransferDuration[t] = registerLatencyPhase(
            "cache_server_successful_download_transfer_latency_ms", "Successful download transfer latency: TCP Sendfile duration, IB SEND post to completion.");
        MetricsStore::s_instance.m_vecUploadTransferDuration[t] = registerLatencyPhase(
            "cache_server_successful_upload_response_transfer_latency_ms",
            "Successful upload response transfer latency: TCP Send duration, IB SEND post to completion.");
        MetricsStore::s_instance.m_vecDiskWriteDuration[t] =
            registerLatencyPhase("cache_server_successful_upload_disk_write_latency_ms",
                                 "Upload file-write latency, including fsync when enabled; excludes network receive time.");
        if (t == static_cast<size_t>(Transport::Ib))
        {
            MetricsStore::s_instance.m_vecQueuingDuration[t] = registerLatencyPhase(
                "cache_server_successful_download_queuing_latency_ms", "Time a download waits in the server's request handler queue before processing.");
            MetricsStore::s_instance.m_vecDiskReadDuration[t] = registerLatencyPhase(
                "cache_server_successful_download_disk_read_latency_ms", "Disk read latency during download (RDMA).");
            MetricsStore::s_instance.m_vecUploadQueuingDuration[t] = registerLatencyPhase(
                "cache_server_successful_upload_queuing_latency_ms", "Time an upload waits in the server's request handler queue before processing.");
        }
    }

    // TachyonKV locator cache metrics
    MetricsStore::s_instance.m_pLocatorLookupsHit = &prometheus::BuildCounter()
            .Name("tachyonkv_locator_lookups_total")
            .Help("Locator cache lookups.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"result", "hit"}});
    MetricsStore::s_instance.m_pLocatorLookupsMiss = &prometheus::BuildCounter()
            .Name("tachyonkv_locator_lookups_total")
            .Help("Locator cache lookups.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"result", "miss"}});
    MetricsStore::s_instance.m_pLocatorRegistrations = &prometheus::BuildCounter()
            .Name("tachyonkv_locator_registrations_total")
            .Help("Locator cache registrations.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
    MetricsStore::s_instance.m_pLocatorUnregisterMissingGeneration = &prometheus::BuildCounter()
            .Name("tachyonkv_locator_unregister_rejections_total")
            .Help("Conditional locator removals rejected without mutation.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"reason", "missing_generation"}});
    MetricsStore::s_instance.m_pLocatorUnregisterNotFound = &prometheus::BuildCounter()
            .Name("tachyonkv_locator_unregister_rejections_total")
            .Help("Conditional locator removals rejected without mutation.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}, {"reason", "not_found"}});
    MetricsStore::s_instance.m_pTTLExtensions = &prometheus::BuildCounter()
            .Name("tachyonkv_ttl_extensions_total")
            .Help("TTL refresh operations.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
    MetricsStore::s_instance.m_pLocatorEntryCount = &prometheus::BuildGauge()
            .Name("tachyonkv_locator_entries")
            .Help("Number of locator cache entries.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
    MetricsStore::s_instance.m_pLocatorReplicaCount = &prometheus::BuildGauge()
            .Name("tachyonkv_locator_replicas")
            .Help("Number of locator cache replicas.")
            .Register(*MetricsStore::s_instance.m_spRegistry)
            .Add({{"instance", MetricsStore::s_instance.m_serverHostName}});
    UpdateLocatorCounts();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementActiveConnections()
{
    MetricsStore::s_instance.m_pActiveConnectionsGauge->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::DecrementActiveConnections()
{
    MetricsStore::s_instance.m_pActiveConnectionsGauge->Decrement();
}
//---------------------------------------------------------------------------------------------------------------------
static void ObservePhase(prometheus::Histogram* pHistogram,
                         std::string_view metricName,
                         const std::optional<double>& value,
                         const Dacs::Metrics::Labels& labels)
{
    if (value.has_value() && pHistogram != nullptr)
    {
        pHistogram->Observe(*value);
        STORAGE_METRIC_OBSERVE_HISTOGRAM(metricName, *value, labels);
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::RegisterRequest(Transport transport,
                              enum Request::TypeCase eRequestType,
                              enum ResponseCode eResponseCode,
                              std::size_t nBytes,
                              const RequestTiming& timing)
{
    const size_t t = static_cast<size_t>(transport);
    size_t requestIndex = static_cast<size_t>(eRequestType);
    if (requestIndex >= MetricsStore::m_arrRequestTypes.size())
    {
        LOG_WARN("Invalid request type for metrics: {}", static_cast<int>(eRequestType));
        requestIndex = static_cast<size_t>(Request::TYPE_NOT_SET);
    }
    size_t responseIndex = static_cast<size_t>(eResponseCode);
    if (responseIndex >= MetricsStore::m_arrResponseCodes.size())
    {
        responseIndex = static_cast<size_t>(ResponseCode::NOT_SET);
    }
    const Dacs::Metrics::Labels transportLabels{{"instance", MetricsStore::s_instance.m_serverHostName},
                                                   {"transport", MetricsStore::m_arrTransports[t]}};
    auto requestLabels = transportLabels;
    requestLabels["request_type"] = MetricsStore::m_arrRequestTypes[requestIndex];
    requestLabels["status"] = MetricsStore::m_arrResponseCodes[responseIndex];
    MetricsStore::s_instance.m_vecRequestCounter[t][requestIndex][responseIndex]->Increment();
    STORAGE_METRIC_COUNTER_INCREMENT("cache_server_request_counter", 1, requestLabels);

    if (eResponseCode == ResponseCode::SUCCESS)
    {
        ObservePhase(MetricsStore::s_instance.m_vecSuccessfulRequestLatencies[t][requestIndex],
                     "cache_server_successful_request_latency_ms",
                     timing.totalMs,
                     requestLabels);
        if (eRequestType == Request::TypeCase::kDownloadrequest)
        {
            MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[t]->Observe(static_cast<double>(nBytes));
            STORAGE_METRIC_OBSERVE_HISTOGRAM(
                "cache_server_download_request_size_bytes", static_cast<double>(nBytes), transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecQueuingDuration[t],
                         "cache_server_successful_download_queuing_latency_ms",
                         timing.queuingMs,
                         transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecDownloadTransferDuration[t],
                         "cache_server_successful_download_transfer_latency_ms",
                         timing.transferMs,
                         transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecDiskReadDuration[t],
                         "cache_server_successful_download_disk_read_latency_ms",
                         timing.diskReadMs,
                         transportLabels);
        }
        else if (eRequestType == Request::TypeCase::kUploadrequest)
        {
            MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[t]->Observe(static_cast<double>(nBytes));
            STORAGE_METRIC_OBSERVE_HISTOGRAM(
                "cache_server_upload_request_size_bytes", static_cast<double>(nBytes), transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecUploadQueuingDuration[t],
                         "cache_server_successful_upload_queuing_latency_ms",
                         timing.queuingMs,
                         transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecDiskWriteDuration[t],
                         "cache_server_successful_upload_disk_write_latency_ms",
                         timing.diskWriteMs,
                         transportLabels);
            ObservePhase(MetricsStore::s_instance.m_vecUploadTransferDuration[t],
                         "cache_server_successful_upload_response_transfer_latency_ms",
                         timing.transferMs,
                         transportLabels);
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::UpdateCacheSize(std::size_t nBytes)
{
    MetricsStore::s_instance.m_pCacheSizeGauge->Set(static_cast<double>(nBytes));
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::SetListenBacklogMax(std::size_t backlog)
{
    MetricsStore::s_instance.m_pListenBacklogMaxGauge->Set(static_cast<double>(backlog));
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementAcceptQueueOverflows(uint64_t delta)
{
    if (delta > 0)
    {
        MetricsStore::s_instance.m_pAcceptQueueOverflowsCounter->Increment(static_cast<double>(delta));
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementListenDrops(uint64_t delta)
{
    if (delta > 0)
    {
        MetricsStore::s_instance.m_pListenDropsCounter->Increment(static_cast<double>(delta));
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementSynQueueFullDrops(uint64_t delta)
{
    if (delta > 0)
    {
        MetricsStore::s_instance.m_pSynQueueFullDropsCounter->Increment(static_cast<double>(delta));
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementSynCookiesSent(uint64_t delta)
{
    if (delta > 0)
    {
        MetricsStore::s_instance.m_pSynCookiesSentCounter->Increment(static_cast<double>(delta));
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementPassiveOpens(uint64_t delta)
{
    if (delta > 0)
    {
        MetricsStore::s_instance.m_pPassiveOpensCounter->Increment(static_cast<double>(delta));
    }
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::UpdateOpenFdCount(std::size_t count)
{
    MetricsStore::s_instance.m_pOpenFdCountGauge->Set(static_cast<double>(count));
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementAcceptError(int errnum)
{
    auto it = MetricsStore::s_instance.m_mapAcceptErrorCounters.find(errnum);
    if (it == MetricsStore::s_instance.m_mapAcceptErrorCounters.end())
    {
        std::string errString = std::to_string(errnum);
        auto& counter = MetricsStore::s_instance.m_pAcceptErrorsFamily->Add(
            {{"instance", MetricsStore::s_instance.m_serverHostName}, {"errno", errString}});
        it = MetricsStore::s_instance.m_mapAcceptErrorCounters.emplace(errnum, &counter).first;
    }

    it->second->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementLocatorLookups(bool bHit)
{
    if (MetricsStore::s_instance.m_pLocatorLookupsHit == nullptr ||
        MetricsStore::s_instance.m_pLocatorLookupsMiss == nullptr)
    {
        return;
    }

    if (bHit)
        MetricsStore::s_instance.m_pLocatorLookupsHit->Increment();
    else
        MetricsStore::s_instance.m_pLocatorLookupsMiss->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementLocatorRegistrations()
{
    if (MetricsStore::s_instance.m_pLocatorRegistrations == nullptr)
    {
        return;
    }
    MetricsStore::s_instance.m_pLocatorRegistrations->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementLocatorUnregisterMissingGeneration()
{
    if (auto* counter = MetricsStore::s_instance.m_pLocatorUnregisterMissingGeneration)
        counter->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementLocatorUnregisterNotFound()
{
    if (auto* counter = MetricsStore::s_instance.m_pLocatorUnregisterNotFound)
        counter->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::IncrementTTLExtensions()
{
    if (MetricsStore::s_instance.m_pTTLExtensions == nullptr)
    {
        return;
    }
    MetricsStore::s_instance.m_pTTLExtensions->Increment();
}
//---------------------------------------------------------------------------------------------------------------------
void Metrics::UpdateLocatorCounts()
{
    const auto& locator = kvclient::GetServerLocatorCache();
    if (auto* entries = MetricsStore::s_instance.m_pLocatorEntryCount)
    {
        entries->Set(static_cast<double>(locator.GetEntryCount()));
    }
    if (auto* replicas = MetricsStore::s_instance.m_pLocatorReplicaCount)
    {
        replicas->Set(static_cast<double>(locator.GetReplicaCount()));
    }
}
//---------------------------------------------------------------------------------------------------------------------