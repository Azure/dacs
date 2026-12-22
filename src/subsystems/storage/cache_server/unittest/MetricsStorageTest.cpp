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
#include <array>
#include <cstdlib>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Logger.h"
#include "Metrics.h"
#include "MetricsStore.h"
#include "StorageMetrics.h"

namespace
{
    class MetricsStorageTest : public testing::Test
    {
      protected:
        void SetUp() override
        {
            STORAGE_METRIC_SHUTDOWN();
            std::swap(MetricsStore::s_instance, m_previousStore);
            LoggingApi::Init();
            LoggingApi::FlushCachedLog();
            const std::array<std::pair<const char*, const char*>, 3> settings{
                {{"STORAGE_METRIC_LOGGING_ENABLED", "true"},
                 {"STORAGE_METRIC_LOGGING_INTERVAL_MINS", "60"},
                 {"STORAGE_METRIC_OTEL_ENABLED", "false"}}};
            for (const auto& [name, value] : settings)
            {
                const auto* previous = std::getenv(name);
                m_previousEnvironment[name] = previous ? std::optional<std::string>{previous} : std::nullopt;
                ASSERT_EQ(setenv(name, value, 1), 0);
            }
            STORAGE_METRIC_INITIALIZE();

            auto& store = MetricsStore::s_instance;
            const auto transports = MetricsStore::m_arrTransports.size();
            const auto requestTypes = MetricsStore::m_arrRequestTypes.size();
            const auto responses = MetricsStore::m_arrResponseCodes.size();
            store.m_serverHostName = "metrics-test";
            store.m_vecRequestCounter.assign(
                transports,
                std::vector<std::vector<prometheus::Counter*>>(
                    requestTypes, std::vector<prometheus::Counter*>(responses, &m_requests)));
            store.m_vecSuccessfulRequestLatencies.assign(transports,
                                                         std::vector<prometheus::Histogram*>(requestTypes, &m_total));
            store.m_vecDownloadRequestSizeHistogram.assign(transports, &m_downloadSize);
            store.m_vecUploadRequestSizeHistogram.assign(transports, &m_uploadSize);
            store.m_vecDownloadTransferDuration.assign(transports, &m_downloadTransfer);
            store.m_vecUploadTransferDuration.assign(transports, &m_uploadTransfer);
            store.m_vecQueuingDuration = {nullptr, &m_queue};
            store.m_vecDiskReadDuration = {nullptr, &m_diskRead};
            store.m_vecUploadQueuingDuration = {nullptr, &m_uploadQueue};
            store.m_vecDiskWriteDuration.assign(transports, &m_diskWrite);
        }

        void TearDown() override
        {
            STORAGE_METRIC_SHUTDOWN();
            std::swap(MetricsStore::s_instance, m_previousStore);
            for (const auto& [name, previous] : m_previousEnvironment)
            {
                EXPECT_EQ(previous ? setenv(name.c_str(), previous->c_str(), 1) : unsetenv(name.c_str()), 0);
            }
        }

        std::string FlushMetrics()
        {
            testing::internal::CaptureStdout();
            STORAGE_METRIC_FLUSH();
            return testing::internal::GetCapturedStdout();
        }

        void ExpectHistogram(const std::string& output,
                             std::string_view name,
                             prometheus::Histogram& histogram,
                             double value,
                             uint64_t count = 1)
        {
            const auto metric = histogram.Collect();
            EXPECT_EQ(metric.histogram.sample_count, count);
            EXPECT_DOUBLE_EQ(metric.histogram.sample_sum, value * static_cast<double>(count));
            const auto start = output.find("type=histogram name=" + std::string(name) + " ");
            ASSERT_NE(start, std::string::npos) << output;
            const auto line = output.substr(start, output.find('\n', start) - start);
            EXPECT_NE(line.find(fmt::format("count={} ", count)), std::string::npos) << line;
            EXPECT_NE(line.find(fmt::format("min={:.2f} max={:.2f} avg={:.2f}", value, value, value)),
                      std::string::npos)
                << line;
        }

        void ExpectNoLatency(const std::string& output)
        {
            for (const auto name : {"cache_server_successful_request_latency_ms",
                                    "cache_server_successful_download_queuing_latency_ms",
                                    "cache_server_successful_download_transfer_latency_ms",
                                    "cache_server_successful_download_disk_read_latency_ms",
                                    "cache_server_successful_upload_queuing_latency_ms",
                                    "cache_server_successful_upload_disk_write_latency_ms",
                                    "cache_server_successful_upload_response_transfer_latency_ms"})
            {
                EXPECT_EQ(output.find("name=" + std::string(name) + " "), std::string::npos) << output;
            }
            EXPECT_EQ(m_total.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_queue.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_downloadTransfer.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_uploadTransfer.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_diskRead.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_uploadQueue.Collect().histogram.sample_count, 0u);
            EXPECT_EQ(m_diskWrite.Collect().histogram.sample_count, 0u);
        }

        MetricsStore m_previousStore{};
        std::map<std::string, std::optional<std::string>> m_previousEnvironment;
        prometheus::Counter m_requests;
        prometheus::Histogram m_total{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_queue{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_downloadTransfer{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_uploadTransfer{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_diskRead{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_uploadQueue{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_diskWrite{{0.0, 0.1, 0.25, 1.0, 10.0}};
        prometheus::Histogram m_downloadSize{{0.0, 4096.0, 8192.0}};
        prometheus::Histogram m_uploadSize{{0.0, 4096.0, 8192.0}};
    };
} // namespace

TEST_F(MetricsStorageTest, IbDownloadMirrorsEveryPhaseWithoutTruncatingMilliseconds)
{
    const RequestTiming timing{
        .totalMs = 3.5, .queuingMs = 1.25, .transferMs = 0.125, .diskReadMs = 0.25, .diskWriteMs = 2.0};
    Metrics::RegisterRequest(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS, 4096, timing);
    const auto output = FlushMetrics();

    EXPECT_DOUBLE_EQ(m_requests.Collect().counter.value, 1.0);
    EXPECT_NE(output.find("type=counter name=cache_server_request_counter value=1 "), std::string::npos) << output;
    EXPECT_NE(output.find("instance:metrics-test,request_type:Download,status:Success,transport:ib=1"),
              std::string::npos)
        << output;
    ExpectHistogram(output, "cache_server_successful_request_latency_ms", m_total, 3.5);
    ExpectHistogram(output, "cache_server_successful_download_queuing_latency_ms", m_queue, 1.25);
    ExpectHistogram(output, "cache_server_successful_download_transfer_latency_ms", m_downloadTransfer, 0.125);
    ExpectHistogram(output, "cache_server_successful_download_disk_read_latency_ms", m_diskRead, 0.25);
    ExpectHistogram(output, "cache_server_download_request_size_bytes", m_downloadSize, 4096.0);
    EXPECT_EQ(output.find("name=cache_server_successful_upload_"), std::string::npos);
    EXPECT_EQ(m_uploadQueue.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_diskWrite.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_uploadTransfer.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, TcpDownloadDoesNotEmitIbOnlyPhases)
{
    const RequestTiming timing{.totalMs = 2.5, .queuingMs = 1.0, .transferMs = 0.25, .diskReadMs = 0.5};
    Metrics::RegisterRequest(Transport::Tcp, Request::kDownloadrequest, ResponseCode::SUCCESS, 8192, timing);
    const auto output = FlushMetrics();

    EXPECT_NE(output.find("request_type:Download,status:Success,transport:tcp=1"), std::string::npos) << output;
    ExpectHistogram(output, "cache_server_successful_request_latency_ms", m_total, 2.5);
    ExpectHistogram(output, "cache_server_successful_download_transfer_latency_ms", m_downloadTransfer, 0.25);
    ExpectHistogram(output, "cache_server_download_request_size_bytes", m_downloadSize, 8192.0);
    EXPECT_EQ(output.find("name=cache_server_successful_download_queuing_latency_ms "), std::string::npos);
    EXPECT_EQ(output.find("name=cache_server_successful_download_disk_read_latency_ms "), std::string::npos);
    EXPECT_EQ(m_queue.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_diskRead.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_uploadTransfer.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, FailedRequestMirrorsCounterButNoSuccessfulHistograms)
{
    const RequestTiming timing{.totalMs = 3.5, .queuingMs = 1.25, .transferMs = 0.125, .diskReadMs = 0.25};
    Metrics::RegisterRequest(Transport::Ib, Request::kDownloadrequest, ResponseCode::NETWORK_ERROR, 4096, timing);
    const auto output = FlushMetrics();

    EXPECT_DOUBLE_EQ(m_requests.Collect().counter.value, 1.0);
    EXPECT_NE(output.find("request_type:Download,status:NetworkError,transport:ib=1"), std::string::npos) << output;
    ExpectNoLatency(output);
    EXPECT_EQ(output.find("name=cache_server_download_request_size_bytes "), std::string::npos);
    EXPECT_EQ(m_downloadSize.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, MissingTimingIsNotRecordedAsZero)
{
    Metrics::RegisterRequest(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS, 4096, RequestTiming{});
    const auto output = FlushMetrics();

    EXPECT_DOUBLE_EQ(m_requests.Collect().counter.value, 1.0);
    ExpectNoLatency(output);
    ExpectHistogram(output, "cache_server_download_request_size_bytes", m_downloadSize, 4096.0);
}

TEST_F(MetricsStorageTest, IbUploadMirrorsWriteAndQueueButNoDownloadPhases)
{
    const RequestTiming timing{
        .totalMs = 0.25, .queuingMs = 1.0, .transferMs = 2.0, .diskReadMs = 3.0, .diskWriteMs = 0.125};
    Metrics::RegisterRequest(Transport::Ib, Request::kUploadrequest, ResponseCode::SUCCESS, 8192, timing);
    const auto output = FlushMetrics();

    EXPECT_NE(output.find("request_type:Upload,status:Success,transport:ib=1"), std::string::npos) << output;
    ExpectHistogram(output, "cache_server_successful_request_latency_ms", m_total, 0.25);
    ExpectHistogram(output, "cache_server_upload_request_size_bytes", m_uploadSize, 8192.0);
    ExpectHistogram(output, "cache_server_successful_upload_queuing_latency_ms", m_uploadQueue, 1.0);
    ExpectHistogram(output, "cache_server_successful_upload_disk_write_latency_ms", m_diskWrite, 0.125);
    ExpectHistogram(output, "cache_server_successful_upload_response_transfer_latency_ms", m_uploadTransfer, 2.0);
    EXPECT_EQ(output.find("name=cache_server_successful_download_"), std::string::npos);
    EXPECT_EQ(output.find("name=cache_server_download_request_size_bytes "), std::string::npos);
    EXPECT_EQ(m_queue.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_downloadTransfer.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_diskRead.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, TcpUploadMirrorsDiskWriteButNotIbQueue)
{
    const RequestTiming timing{.queuingMs = 1.0, .transferMs = 0.25, .diskWriteMs = 0.125};
    Metrics::RegisterRequest(Transport::Tcp, Request::kUploadrequest, ResponseCode::SUCCESS, 4096, timing);
    const auto output = FlushMetrics();

    EXPECT_NE(output.find("request_type:Upload,status:Success,transport:tcp=1"), std::string::npos) << output;
    ExpectHistogram(output, "cache_server_successful_upload_disk_write_latency_ms", m_diskWrite, 0.125);
    ExpectHistogram(output, "cache_server_successful_upload_response_transfer_latency_ms", m_uploadTransfer, 0.25);
    EXPECT_EQ(output.find("name=cache_server_successful_upload_queuing_latency_ms "), std::string::npos);
    EXPECT_EQ(m_uploadQueue.Collect().histogram.sample_count, 0u);
    EXPECT_EQ(m_downloadTransfer.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, UploadWithMissingTimingsDoesNotEmitLatency)
{
    Metrics::RegisterRequest(Transport::Ib, Request::kUploadrequest, ResponseCode::SUCCESS, 4096, RequestTiming{});
    const auto output = FlushMetrics();

    ExpectNoLatency(output);
    ExpectHistogram(output, "cache_server_upload_request_size_bytes", m_uploadSize, 4096.0);
}

TEST_F(MetricsStorageTest, FailedUploadDoesNotEmitWriteOrQueueLatency)
{
    const RequestTiming timing{.totalMs = 1.0, .queuingMs = 0.25, .transferMs = 0.5, .diskWriteMs = 0.125};
    Metrics::RegisterRequest(Transport::Ib, Request::kUploadrequest, ResponseCode::INTERNAL_ERROR, 4096, timing);
    const auto output = FlushMetrics();

    EXPECT_NE(output.find("request_type:Upload,status:InternalError,transport:ib=1"), std::string::npos) << output;
    ExpectNoLatency(output);
    EXPECT_EQ(output.find("name=cache_server_upload_request_size_bytes "), std::string::npos);
    EXPECT_EQ(m_uploadSize.Collect().histogram.sample_count, 0u);
}

TEST_F(MetricsStorageTest, UploadRecordsValidZeroPhaseDurations)
{
    const RequestTiming timing{.queuingMs = 0.0, .transferMs = 0.0, .diskWriteMs = 0.0};
    Metrics::RegisterRequest(Transport::Ib, Request::kUploadrequest, ResponseCode::SUCCESS, 0, timing);
    const auto output = FlushMetrics();

    ExpectHistogram(output, "cache_server_successful_upload_queuing_latency_ms", m_uploadQueue, 0.0);
    ExpectHistogram(output, "cache_server_successful_upload_disk_write_latency_ms", m_diskWrite, 0.0);
    ExpectHistogram(output, "cache_server_successful_upload_response_transfer_latency_ms", m_uploadTransfer, 0.0);
}

TEST_F(MetricsStorageTest, ValidZeroDurationsAreRecorded)
{
    const RequestTiming timing{.totalMs = 0.0, .queuingMs = 0.0, .transferMs = 0.0, .diskReadMs = 0.0};
    Metrics::RegisterRequest(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS, 0, timing);
    const auto output = FlushMetrics();

    ExpectHistogram(output, "cache_server_successful_request_latency_ms", m_total, 0.0);
    ExpectHistogram(output, "cache_server_successful_download_queuing_latency_ms", m_queue, 0.0);
    ExpectHistogram(output, "cache_server_successful_download_transfer_latency_ms", m_downloadTransfer, 0.0);
    ExpectHistogram(output, "cache_server_successful_download_disk_read_latency_ms", m_diskRead, 0.0);
    ExpectHistogram(output, "cache_server_download_request_size_bytes", m_downloadSize, 0.0);
}

TEST_F(MetricsStorageTest, UnknownResponseMirrorsNormalizedStatus)
{
    Metrics::RegisterRequest(Transport::Ib, Request::TYPE_NOT_SET, ResponseCode::END_MARKER, 0, RequestTiming{});
    const auto output = FlushMetrics();

    EXPECT_DOUBLE_EQ(m_requests.Collect().counter.value, 1.0);
    EXPECT_NE(output.find("request_type:Unknown,status:NotSet,transport:ib=1"), std::string::npos) << output;
    ExpectNoLatency(output);
}

TEST_F(MetricsStorageTest, LoggingAggregatesHistogramsButKeepsCounterLabelTotals)
{
    const RequestTiming timing{.totalMs = 0.25};
    Metrics::RegisterRequest(Transport::Tcp, Request::kDownloadrequest, ResponseCode::SUCCESS, 4096, timing);
    Metrics::RegisterRequest(Transport::Ib, Request::kUploadrequest, ResponseCode::SUCCESS, 4096, timing);
    const auto output = FlushMetrics();

    EXPECT_DOUBLE_EQ(m_requests.Collect().counter.value, 2.0);
    EXPECT_NE(output.find("request_type:Download,status:Success,transport:tcp=1"), std::string::npos) << output;
    EXPECT_NE(output.find("request_type:Upload,status:Success,transport:ib=1"), std::string::npos) << output;
    ExpectHistogram(output, "cache_server_successful_request_latency_ms", m_total, 0.25, 2);
    ExpectHistogram(output, "cache_server_download_request_size_bytes", m_downloadSize, 4096.0);
    ExpectHistogram(output, "cache_server_upload_request_size_bytes", m_uploadSize, 4096.0);
}

TEST_F(MetricsStorageTest, MixedTransfersKeepUploadAndDownloadHistogramsSeparate)
{
    for (const auto transport : {Transport::Tcp, Transport::Ib})
    {
        Metrics::RegisterRequest(
            transport, Request::kDownloadrequest, ResponseCode::SUCCESS, 4096, {.transferMs = 0.125});
        Metrics::RegisterRequest(
            transport, Request::kUploadrequest, ResponseCode::SUCCESS, 4096, {.transferMs = 0.75});
    }
    const auto output = FlushMetrics();

    ExpectHistogram(output, "cache_server_successful_download_transfer_latency_ms", m_downloadTransfer, 0.125, 2);
    ExpectHistogram(output, "cache_server_successful_upload_response_transfer_latency_ms", m_uploadTransfer, 0.75, 2);
}
