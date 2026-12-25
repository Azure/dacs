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
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <thread>
#include <vector>

#include "CacheManager.h"
#include "ConnectionUtils.h"
#include "Constants.h"
#include "HandleRequest.h"
#include "IBConnection.h"
#include "IBConstants.h"
#include "IBRequestTracker.h"
#include "Metrics.h"
#include "MetricsStore.h"
#include "MockConnection.h"
#include "Utils.h"
//---------------------------------------------------------------------------------------------------------------------
using namespace cache;
using namespace std::chrono_literals;
//---------------------------------------------------------------------------------------------------------------------
namespace
{
using Clock = IBRequestTracker::Clock;
const auto StartTime = Clock::time_point{} + 10ms;

struct HistogramSample
{
    uint64_t count;
    double sum;
};

HistogramSample Sample(prometheus::Histogram* histogram)
{
    const auto sample = histogram->Collect().histogram;
    return {sample.sample_count, sample.sample_sum};
}

void ExpectDelta(prometheus::Histogram* histogram, HistogramSample before, uint64_t count, double sum)
{
    const auto after = Sample(histogram);
    EXPECT_EQ(after.count - before.count, count);
    EXPECT_NEAR(after.sum - before.sum, sum, 1e-8);
}

std::vector<char> Frame(const Request& request)
{
    const auto payload = request.SerializeAsString();
    const auto prefix = static_cast<std::size_t>(REQUEST_METADATA_SIZE);
    std::vector<char> frame(prefix + payload.size());
    ConvertIntToBytes(static_cast<uint64_t>(payload.size()), frame.data(), 0, REQUEST_METADATA_SIZE);
    std::copy(payload.begin(), payload.end(), frame.data() + prefix);
    return frame;
}

class CompletingIBConnection : public MockConnection
{
    public:
        CompletingIBConnection(IBRequestTracker& tracker, IBRequestTracker::RequestState& state,
                               std::vector<char> data = {}, bool sendSucceeded = true)
            : MockConnection(std::move(data)), m_tracker(tracker), m_state(state), m_sendSucceeded(sendSucceeded)
        {
        }

        int WriteFinal(char*, int size) override
        {
            return CompleteSend() ? size : -1;
        }

        bool Sendfile(int, uint64_t, uint64_t) override
        {
            m_state.RecordRequestDiskReadDuration(250us);
            return CompleteSend();
        }

        bool WasResponseSendPosted() const { return m_posted; }

    private:
        bool CompleteSend()
        {
            if (!m_tracker.RecordRequestResponseSendStart(m_state, 10000, StartTime + 500us))
            {
                return false;
            }
            m_posted = true;
            return m_tracker.RecordRequestResponseSendCompletion(10000, m_sendSucceeded, StartTime + 1500us);
        }

        IBRequestTracker& m_tracker;
        IBRequestTracker::RequestState& m_state;
        bool m_sendSucceeded;
        bool m_posted = false;
};

class ShortWriteConnection : public MockConnection
{
    public:
        using MockConnection::MockConnection;

        int WriteFinal(char*, int size) override { return size - 1; }
};

class FailingDownloadConnection : public MockConnection
{
  public:
    enum class Failure
    {
        Header,
        FileSend,
        FinalHeader
    };

    FailingDownloadConnection(std::vector<char> data, Failure failure)
        : MockConnection(std::move(data)), m_failure(failure)
    {
    }

    int Write(char* buffer, int size) override
    {
        return m_failure == Failure::Header ? -1 : MockConnection::Write(buffer, size);
    }

    int WriteFinal(char* buffer, int size) override
    {
        return m_failure == Failure::FinalHeader ? -1 : MockConnection::WriteFinal(buffer, size);
    }

    bool Sendfile(int, uint64_t, uint64_t) override
    {
        return m_failure != Failure::FileSend;
    }

  private:
    Failure m_failure;
};
}
//---------------------------------------------------------------------------------------------------------------------
class IBRequestTrackerTest : public ::testing::Test
{
    protected:
        static void SetUpTestSuite()
        {
            s_previousRoot = std::filesystem::path(GetCacheFolderPath()).parent_path();
            char root[] = "/tmp/cache-server-metrics-XXXXXX";
            ASSERT_NE(::mkdtemp(root), nullptr);
            s_root = root;
            SetCacheRootPath(s_root.string());

            const char* oldPort = std::getenv("CACHESERVER_METRICS_PORT");
            const auto previousPort = oldPort ? std::optional<std::string>(oldPort) : std::nullopt;
            ASSERT_EQ(::setenv("CACHESERVER_METRICS_PORT", "0", 1), 0);
            InitializeUtils();
            Metrics::Init();
            if (previousPort)
            {
                ASSERT_EQ(::setenv("CACHESERVER_METRICS_PORT", previousPort->c_str(), 1), 0);
            }
            else
            {
                ASSERT_EQ(::unsetenv("CACHESERVER_METRICS_PORT"), 0);
            }
        }

        static void TearDownTestSuite()
        {
            SetCacheRootPath(s_previousRoot.string());
            if (!s_root.empty())
            {
                std::filesystem::remove_all(s_root);
            }
        }

        IBRequestTracker::RequestState State(Request::TypeCase type = Request::kDownloadrequest,
                                             ResponseCode code = ResponseCode::SUCCESS, std::size_t size = 0)
        {
            IBRequestTracker::RequestState state;
            state.requestType = type;
            state.responseCode = code;
            state.fileSize = size;
            state.RecordRequestEnqueue(StartTime - 4125us);
            state.RecordRequestDequeue(StartTime - 10us);
            state.RecordRequestProcessingStart();
            return state;
        }

        static prometheus::Counter* Counter(Transport transport, Request::TypeCase type, ResponseCode code)
        {
            return MetricsStore::s_instance.m_vecRequestCounter[static_cast<size_t>(transport)]
                [static_cast<size_t>(type)][static_cast<size_t>(code)];
        }

        static prometheus::Histogram* Latency(Transport transport, Request::TypeCase type = Request::kDownloadrequest)
        {
            return MetricsStore::s_instance.m_vecSuccessfulRequestLatencies[static_cast<size_t>(transport)]
                [static_cast<size_t>(type)];
        }

        using SuccessSamples = std::vector<std::pair<prometheus::Histogram*, HistogramSample>>;

        static SuccessSamples SuccessfulSamples(Transport transport, Request::TypeCase type)
        {
            auto& store = MetricsStore::s_instance;
            const auto t = static_cast<size_t>(transport);
            SuccessSamples samples;
            for (auto* histogram : {Latency(transport, type),
                                    store.m_vecDownloadRequestSizeHistogram[t],
                                    store.m_vecUploadRequestSizeHistogram[t],
                                    store.m_vecQueuingDuration[t],
                                    store.m_vecDownloadTransferDuration[t],
                                    store.m_vecDiskReadDuration[t],
                                    store.m_vecUploadQueuingDuration[t],
                                    store.m_vecDiskWriteDuration[t],
                                    store.m_vecUploadTransferDuration[t]})
            {
                if (histogram)
                {
                    samples.emplace_back(histogram, Sample(histogram));
                }
            }
            return samples;
        }

        static void ExpectNoSuccessfulSamples(const SuccessSamples& samples)
        {
            for (const auto& [histogram, before] : samples)
            {
                ExpectDelta(histogram, before, 0, 0);
            }
        }

        IBRequestTracker m_tracker;

    private:
        static inline std::filesystem::path s_root;
        static inline std::filesystem::path s_previousRoot;
};
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, CompletionBeforeWorkerReturnEmitsFractionalTimings)
{
    auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 8192);
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    auto& store = MetricsStore::s_instance;
    const auto t = static_cast<size_t>(Transport::Ib);
    const auto count = counter->Value();
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);

    state.RecordRequestDiskReadDuration(250us);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 1, StartTime + 500us));
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(1, true, StartTime + 2750us));

    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectDelta(Latency(Transport::Ib), before[0].second, 1, 6.875);
    ExpectDelta(store.m_vecDownloadRequestSizeHistogram[t], before[1].second, 1, 8192);
    ExpectDelta(store.m_vecQueuingDuration[t], before[3].second, 1, 4.115);
    ExpectDelta(store.m_vecDownloadTransferDuration[t], before[4].second, 1, 2.25);
    ExpectDelta(store.m_vecDiskReadDuration[t], before[5].second, 1, 0.25);
    ExpectDelta(store.m_vecUploadQueuingDuration[t], before[6].second, 0, 0);
    ExpectDelta(store.m_vecDiskWriteDuration[t], before[7].second, 0, 0);
    ExpectDelta(store.m_vecUploadTransferDuration[t], before[8].second, 0, 0);

    const auto afterCompletion = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    m_tracker.RecordRequestProcessingCompletion(state, true);
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectNoSuccessfulSamples(afterCompletion);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, CompletionOwnsSnapshotAfterWorkerStateIsDestroyed)
{
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    const auto count = counter->Value();
    {
        auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 1024);
        state.RecordRequestDiskReadDuration(250us);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 2, StartTime + 500us));
        state.requestType = Request::kUploadrequest;
        state.responseCode = ResponseCode::INTERNAL_ERROR;
        state.fileSize = 9999;
        state.RecordRequestEnqueue(StartTime + 1ms);
        state.RecordRequestDiskReadDuration(1000us);
        m_tracker.RecordRequestProcessingCompletion(state, true);
    }
    EXPECT_DOUBLE_EQ(counter->Value(), count);
    ExpectNoSuccessfulSamples(before);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(2, true, StartTime + 1750us));
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectDelta(Latency(Transport::Ib), before[0].second, 1, 5.875);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)],
                before[1].second, 1, 1024);
    ExpectDelta(
        MetricsStore::s_instance.m_vecDiskReadDuration[static_cast<size_t>(Transport::Ib)], before[5].second, 1, 0.25);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, FailedCompletionRecordsNetworkErrorWithoutSuccessSamples)
{
    for (const auto type : {Request::kDownloadrequest, Request::kUploadrequest})
    {
        auto state = State(type, ResponseCode::SUCCESS, 8388608);
        const auto before = SuccessfulSamples(Transport::Ib, type);
        auto* counter = Counter(Transport::Ib, type, ResponseCode::NETWORK_ERROR);
        const auto count = counter->Value();
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 3, StartTime + 500us));
        m_tracker.RecordRequestProcessingCompletion(state, true);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(3, false, StartTime + 1500us));
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ApplicationErrorIsNotSuccessEvenWhenSendCompletesSuccessfully)
{
    for (const bool delivered : {true, false})
    {
        auto state = State(Request::kUploadrequest, ResponseCode::INTERNAL_ERROR);
        const auto before = SuccessfulSamples(Transport::Ib, Request::kUploadrequest);
        auto* counter = Counter(Transport::Ib, Request::kUploadrequest, ResponseCode::INTERNAL_ERROR);
        auto* network = Counter(Transport::Ib, Request::kUploadrequest, ResponseCode::NETWORK_ERROR);
        const auto count = counter->Value();
        const auto networkCount = network->Value();
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 4, StartTime + 500us));
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(4, delivered, StartTime + 1500us));
        m_tracker.RecordRequestProcessingCompletion(state, true);
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        EXPECT_DOUBLE_EQ(network->Value(), networkCount);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, FailedPostUsesFinalHandlerResultAndReleasesReservationOnce)
{
    auto failed = State(Request::kDownloadrequest, ResponseCode::INTERNAL_ERROR, 1024);
    auto* network = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::NETWORK_ERROR);
    const auto count = network->Value();
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(failed, 5, StartTime + 500us));
    failed.responseCode = ResponseCode::NETWORK_ERROR;
    m_tracker.RecordRequestProcessingCompletion(failed, false);
    EXPECT_DOUBLE_EQ(network->Value(), count + 1);
    ExpectNoSuccessfulSamples(before);
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendCompletion(5, true, StartTime + 1ms));

    auto next = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 4096);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(next, 5, StartTime + 500us));
    m_tracker.RecordRequestProcessingCompletion(failed, false);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(5, true, StartTime + 1500us));
    EXPECT_DOUBLE_EQ(network->Value(), count + 1);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)],
                before[1].second, 1, 4096);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, LateWorkerCannotConsumeReusedBuffersPendingSend)
{
    auto first = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 64);
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    const auto count = counter->Value();
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(first, 6, StartTime + 500us));
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(6, true, StartTime + 1500us));

    auto second = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 128);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(second, 6, StartTime + 500us));
    const auto beforeSecondCompletion = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    m_tracker.RecordRequestProcessingCompletion(first, true);
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectNoSuccessfulSamples(beforeSecondCompletion);

    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(6, true, StartTime + 2500us));
    m_tracker.RecordRequestProcessingCompletion(second, true);
    EXPECT_DOUBLE_EQ(counter->Value(), count + 2);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)],
                beforeSecondCompletion[1].second, 1, 128);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, RepeatedSendStartAndDuplicateCompletionDoNotReplaceOrRepeatSamples)
{
    auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 64);
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    const auto count = counter->Value();
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 7, StartTime + 500us));
    state.responseCode = ResponseCode::INTERNAL_ERROR;
    state.fileSize = 9999;
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendStart(state, 7, StartTime + 1ms));
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(7, true, StartTime + 1500us));
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendCompletion(7, false, StartTime + 2ms));
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)],
                before[1].second, 1, 64);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadTransferDuration[static_cast<size_t>(Transport::Ib)],
                before[4].second, 1, 1);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, DuplicateBufferReservationDoesNotOverwriteOrEraseOriginalRequest)
{
    auto first = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 64);
    auto second = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 128);
    auto* size = MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)];
    const auto before = Sample(size);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(first, 8, StartTime + 500us));
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendStart(second, 8, StartTime + 500us));
    m_tracker.RecordRequestProcessingCompletion(second, false);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(8, true, StartTime + 1500us));
    ExpectDelta(size, before, 1, 64);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ZeroByteSuccessRecordsSizeWithoutFabricatingDiskRead)
{
    for (const auto type : {Request::kDownloadrequest, Request::kUploadrequest})
    {
        auto state = State(type);
        CompletingIBConnection connection(m_tracker, state);
        const auto t = static_cast<size_t>(Transport::Ib);
        auto* size = type == Request::kDownloadrequest ? MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[t]
                                                      : MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[t];
        auto* queue = type == Request::kDownloadrequest ? MetricsStore::s_instance.m_vecQueuingDuration[t]
                                                       : MetricsStore::s_instance.m_vecUploadQueuingDuration[t];
        const auto beforeSize = Sample(size);
        const auto beforeQueue = Sample(queue);
        const auto beforeDisk = Sample(MetricsStore::s_instance.m_vecDiskReadDuration[t]);
        state.RecordRequestDiskReadDuration(Clock::duration::zero());
        UploadResponse response;
        ASSERT_TRUE(SendMessageToRemoteFinal(connection, response, "test"));
        m_tracker.RecordRequestProcessingCompletion(state, connection.WasResponseSendPosted());
        ExpectDelta(size, beforeSize, 1, 0);
        ExpectDelta(queue, beforeQueue, 1, 4.115);
        ExpectDelta(MetricsStore::s_instance.m_vecDiskReadDuration[t], beforeDisk, 0, 0);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, SuccessfulUploadPublishesFractionalQueueLatencyWithoutDownloadPhases)
{
    auto state = State(Request::kUploadrequest, ResponseCode::SUCCESS, 4096);
    const auto before = SuccessfulSamples(Transport::Ib, Request::kUploadrequest);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(9, true, StartTime + 1500us));
    ExpectDelta(Latency(Transport::Ib, Request::kUploadrequest), before[0].second, 1, 5.625);
    ExpectDelta(MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)],
                before[2].second, 1, 4096);
    ExpectDelta(MetricsStore::s_instance.m_vecUploadQueuingDuration[static_cast<size_t>(Transport::Ib)],
                before[6].second, 1, 4.115);
    ExpectDelta(MetricsStore::s_instance.m_vecUploadTransferDuration[static_cast<size_t>(Transport::Ib)],
                before[8].second, 1, 1.0);
    for (std::size_t index : {1u, 3u, 4u, 5u})
    {
        ExpectDelta(before[index].first, before[index].second, 0, 0);
    }

    const auto afterCompletion = SuccessfulSamples(Transport::Ib, Request::kUploadrequest);
    m_tracker.RecordRequestProcessingCompletion(state, true);
    ExpectNoSuccessfulSamples(afterCompletion);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ZeroUploadQueueWaitIsRecorded)
{
    auto state = State(Request::kUploadrequest);
    state.RecordRequestEnqueue(StartTime - 10us);
    auto* queue = MetricsStore::s_instance.m_vecUploadQueuingDuration[static_cast<size_t>(Transport::Ib)];
    const auto beforeQueue = Sample(queue);
    auto* total = Latency(Transport::Ib, Request::kUploadrequest);
    const auto beforeTotal = Sample(total);
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(9, true, StartTime + 1500us));
    ExpectDelta(queue, beforeQueue, 1, 0);
    ExpectDelta(total, beforeTotal, 1, 1.51);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, UploadDiskWriteSnapshotPreservesOptionalDurationsAndSuccessGating)
{
    for (const bool completionBeforeWorker : {false, true})
    {
        for (const bool sendSucceeded : {false, true})
        {
            for (const auto code : {ResponseCode::SUCCESS, ResponseCode::INTERNAL_ERROR})
            {
                for (const std::optional<Clock::duration> diskWrite :
                     {std::optional<Clock::duration>{},
                      std::optional<Clock::duration>{Clock::duration::zero()},
                      std::optional<Clock::duration>{125us}})
                {
                    SCOPED_TRACE(testing::Message()
                                 << "completionBeforeWorker=" << completionBeforeWorker
                                 << " sendSucceeded=" << sendSucceeded << " code=" << static_cast<int>(code)
                                 << " hasDiskWrite=" << diskWrite.has_value());
                    auto state = State(Request::kUploadrequest, code, 4096);
                    auto* histogram =
                        MetricsStore::s_instance.m_vecDiskWriteDuration[static_cast<size_t>(Transport::Ib)];
                    const auto before = Sample(histogram);
                    if (diskWrite)
                    {
                        state.RecordRequestDiskWriteDuration(*diskWrite);
                    }
                    ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
                    state.RecordRequestDiskWriteDuration(1ms);
                    if (!completionBeforeWorker)
                    {
                        m_tracker.RecordRequestProcessingCompletion(state, true);
                    }
                    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(9, sendSucceeded, StartTime + 1500us));
                    const bool observed = sendSucceeded && code == ResponseCode::SUCCESS && diskWrite.has_value();
                    ExpectDelta(histogram,
                                before,
                                observed ? 1u : 0u,
                                observed ? std::chrono::duration<double, std::milli>(*diskWrite).count() : 0.0);
                    const auto after = Sample(histogram);
                    m_tracker.RecordRequestProcessingCompletion(state, true);
                    ExpectDelta(histogram, after, 0, 0);
                }
            }
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, UnpostedUploadDoesNotPublishSuccessfulSamples)
{
    for (const bool sendStarted : {false, true})
    {
        auto state = State(Request::kUploadrequest, ResponseCode::SUCCESS, 4096);
        const auto before = SuccessfulSamples(Transport::Ib, Request::kUploadrequest);
        auto* counter = Counter(Transport::Ib, Request::kUploadrequest, ResponseCode::NETWORK_ERROR);
        const auto count = counter->Value();
        if (sendStarted)
        {
            ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
        }
        m_tracker.RecordRequestProcessingCompletion(state, false);
        m_tracker.RecordRequestProcessingCompletion(state, false);
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, MissingEnqueueDoesNotFallBackToProcessingOnlyTotal)
{
    for (const auto type : {Request::kDownloadrequest, Request::kUploadrequest})
    {
        IBRequestTracker::RequestState state;
        state.requestType = type;
        state.RecordRequestDequeue(StartTime - 10us);
        state.RecordRequestProcessingStart();
        const auto before = SuccessfulSamples(Transport::Ib, type);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 10, StartTime + 500us));
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(10, true, StartTime + 1500us));
        ExpectDelta(before[0].first, before[0].second, 0, 0);
        ExpectDelta(before[3].first, before[3].second, 0, 0);
        ExpectDelta(before[5].first, before[5].second, 0, 0);
        ExpectDelta(before[6].first, before[6].second, 0, 0);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, MissingDequeueDoesNotInventQueuingSample)
{
    for (const auto type : {Request::kDownloadrequest, Request::kUploadrequest})
    {
        IBRequestTracker::RequestState state;
        state.requestType = type;
        state.RecordRequestEnqueue(StartTime - 4125us);
        state.RecordRequestProcessingStart();
        const auto before = SuccessfulSamples(Transport::Ib, type);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 10, StartTime + 500us));
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(10, true, StartTime + 1500us));
        ExpectDelta(before[0].first, before[0].second, 1, 5.625);
        ExpectDelta(before[3].first, before[3].second, 0, 0);
        ExpectDelta(before[6].first, before[6].second, 0, 0);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, MissingProcessingStartDoesNotPublishMetrics)
{
    IBRequestTracker::RequestState state;
    state.requestType = Request::kDownloadrequest;
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    const auto count = counter->Value();
    auto* errorCounter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::NETWORK_ERROR);
    const auto errorCount = errorCounter->Value();
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendStart(state, 11, StartTime + 500us));
    EXPECT_FALSE(m_tracker.RecordRequestResponseSendCompletion(11, true, StartTime + 1500us));
    m_tracker.RecordRequestProcessingCompletion(state, false);
    EXPECT_DOUBLE_EQ(counter->Value(), count);
    EXPECT_DOUBLE_EQ(errorCounter->Value(), errorCount);
    ExpectNoSuccessfulSamples(before);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ProcessingCompletionWithoutSendRecordsUnknownNetworkErrorOnce)
{
    auto state = State(Request::TYPE_NOT_SET);
    auto* counter = Counter(Transport::Ib, Request::TYPE_NOT_SET, ResponseCode::NETWORK_ERROR);
    const auto count = counter->Value();
    const auto before = SuccessfulSamples(Transport::Ib, Request::TYPE_NOT_SET);

    m_tracker.RecordRequestProcessingCompletion(state, false);
    m_tracker.RecordRequestProcessingCompletion(state, false);

    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectNoSuccessfulSamples(before);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ConcurrentDistinctBuffersKeepTheirOwnedResults)
{
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::SUCCESS);
    auto* size = MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)];
    const auto count = counter->Value();
    const auto beforeSize = Sample(size);
    std::vector<std::thread> workers;
    for (uint64_t worker = 0; worker < 4; ++worker)
    {
        workers.emplace_back([this, worker]
        {
            for (uint64_t index = 0; index < 64; ++index)
            {
                const uint64_t address = worker * 64 + index;
                auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, static_cast<std::size_t>(address));
                ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, address, StartTime + 500us));
                state.fileSize = 9999;
                ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(address, true, StartTime + 1500us));
                m_tracker.RecordRequestProcessingCompletion(state, true);
            }
        });
    }
    for (auto& worker : workers)
    {
        worker.join();
    }
    EXPECT_DOUBLE_EQ(counter->Value(), count + 256);
    ExpectDelta(size, beforeSize, 256, 32640);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ExistingHandlerOutputReferencesSupplyRequestTypeAndApplicationError)
{
    for (const bool delivered : {true, false})
    {
        Request request;
        request.mutable_deleterequest()->set_requestid("tracker-invalid-delete");
        auto state = State(Request::TYPE_NOT_SET);
        CompletingIBConnection connection(m_tracker, state, Frame(request), delivered);
        auto* counter = Counter(Transport::Ib, Request::kDeleterequest, ResponseCode::INTERNAL_ERROR);
        const auto count = counter->Value();
        const auto before = SuccessfulSamples(Transport::Ib, Request::kDeleterequest);
        ASSERT_TRUE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
        EXPECT_EQ(state.requestType, Request::kDeleterequest);
        EXPECT_EQ(state.responseCode, ResponseCode::INTERNAL_ERROR);
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        m_tracker.RecordRequestProcessingCompletion(state, connection.WasResponseSendPosted());
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, MalformedOrUnsupportedUnsentRequestIsNotSuccessful)
{
    for (const auto type : {Request::TYPE_NOT_SET, Request::kEndmarker})
    {
        auto state = State(type);
        MockConnection connection;
        EXPECT_FALSE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
        const auto before = SuccessfulSamples(Transport::Ib, Request::TYPE_NOT_SET);
        auto* counter = Counter(Transport::Ib, Request::TYPE_NOT_SET, ResponseCode::NETWORK_ERROR);
        const auto count = counter->Value();
        m_tracker.RecordRequestProcessingCompletion(state, false);
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, DownloadOfMissingCacheFileRecordsNotFoundResponse)
{
    const std::string filename = "tracker-missing-download";
    auto& cacheManager = CacheManager::GetInstance();
    ASSERT_TRUE(cacheManager.InitCacheInfo(filename, true, 8));
    ASSERT_EQ(cacheManager.CommitCacheFile(filename, "", 8, {}, 0, ""),
        CacheManager::CommitResult::SUCCESS);
    Request request;
    request.mutable_downloadrequest()->set_filename(filename);
    auto state = State(Request::TYPE_NOT_SET, ResponseCode::SUCCESS, 123);
    CompletingIBConnection connection(m_tracker, state, Frame(request));
    auto* counter = Counter(Transport::Ib, Request::kDownloadrequest, ResponseCode::INVALID_TRANSITION);
    const auto count = counter->Value();
    const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);
    EXPECT_TRUE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
    EXPECT_EQ(state.fileSize, 0u);
    EXPECT_TRUE(connection.WasResponseSendPosted());
    EXPECT_EQ(state.responseCode, ResponseCode::INVALID_TRANSITION);
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    m_tracker.RecordRequestProcessingCompletion(state, connection.WasResponseSendPosted());
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectNoSuccessfulSamples(before);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, DownloadSendFailuresResetOutputSize)
{
    const std::string filename = "tracker-download-send-failure";
    const std::string contents = "12345678";
    std::ofstream file(GetCachePath(filename), std::ios::binary);
    file << contents;
    file.close();
    ASSERT_TRUE(file);
    auto& cacheManager = CacheManager::GetInstance();
    ASSERT_TRUE(cacheManager.InitCacheInfo(filename, true, contents.size()));
    ASSERT_EQ(cacheManager.CommitCacheFile(filename, "", contents.size(), {}, 0, ""),
        CacheManager::CommitResult::SUCCESS);

    using Failure = FailingDownloadConnection::Failure;
    for (const auto failure : {Failure::Header, Failure::FileSend, Failure::FinalHeader})
    {
        SCOPED_TRACE(static_cast<int>(failure));
        Request request;
        auto* download = request.mutable_downloadrequest();
        download->set_filename(filename);
        if (failure == Failure::FinalHeader)
        {
            download->set_offset(contents.size());
        }
        auto state = State(Request::TYPE_NOT_SET, ResponseCode::SUCCESS, 123);
        FailingDownloadConnection connection(Frame(request), failure);
        const auto before = SuccessfulSamples(Transport::Ib, Request::kDownloadrequest);

        EXPECT_FALSE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
        EXPECT_EQ(state.requestType, Request::kDownloadrequest);
        EXPECT_EQ(state.responseCode, ResponseCode::NETWORK_ERROR);
        EXPECT_EQ(state.fileSize, 0u);
        m_tracker.RecordRequestProcessingCompletion(state, false);
        ExpectNoSuccessfulSamples(before);
    }
    cacheManager.ResetCacheInfo(filename, contents.size());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, DownloadOutputSizeIsClippedBeforeCompletionInsideHandler)
{
    const std::string filename = "tracker-clipped-download";
    const std::string contents = "12345678";
    std::ofstream file(GetCachePath(filename), std::ios::binary);
    file << contents;
    file.close();
    ASSERT_TRUE(file);
    auto& cacheManager = CacheManager::GetInstance();
    ASSERT_TRUE(cacheManager.InitCacheInfo(filename, true, contents.size()));
    ASSERT_EQ(cacheManager.CommitCacheFile(filename, "", contents.size(), {}, 0, ""),
        CacheManager::CommitResult::SUCCESS);

    for (const auto [offset, length, expected] :
         {std::array<uint64_t, 3>{3, 10, 5}, std::array<uint64_t, 3>{2, 0, 6}, std::array<uint64_t, 3>{8, 0, 0}})
    {
        Request request;
        auto* download = request.mutable_downloadrequest();
        download->set_filename(filename);
        download->set_offset(offset);
        download->set_length(length);
        auto state = State(Request::TYPE_NOT_SET);
        CompletingIBConnection connection(m_tracker, state, Frame(request));
        auto* size = MetricsStore::s_instance.m_vecDownloadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)];
        const auto beforeSize = Sample(size);
        ASSERT_TRUE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
        EXPECT_EQ(state.requestType, Request::kDownloadrequest);
        EXPECT_EQ(state.responseCode, ResponseCode::SUCCESS);
        EXPECT_EQ(state.fileSize, expected);
        ExpectDelta(size, beforeSize, 1, static_cast<double>(expected));
        m_tracker.RecordRequestProcessingCompletion(state, connection.WasResponseSendPosted());
        ExpectDelta(size, beforeSize, 1, static_cast<double>(expected));
    }
    cacheManager.ResetCacheInfo(filename, contents.size());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ZeroByteUploadHandlerPublishesExistingOutputSize)
{
    const std::string filename = "tracker-zero-upload";
    Request request;
    auto* upload = request.mutable_uploadrequest();
    upload->set_filename(filename);
    upload->set_filesize(0);
    upload->set_ignorelock(true);
    auto state = State(Request::TYPE_NOT_SET);
    CompletingIBConnection connection(m_tracker, state, Frame(request));
    auto* size = MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[static_cast<size_t>(Transport::Ib)];
    const auto beforeSize = Sample(size);
    ASSERT_TRUE(HandleRequest(connection, state.requestType, state.responseCode, state.fileSize));
    EXPECT_EQ(state.requestType, Request::kUploadrequest);
    EXPECT_EQ(state.responseCode, ResponseCode::SUCCESS);
    EXPECT_EQ(state.fileSize, 0u);
    ExpectDelta(size, beforeSize, 1, 0);
    m_tracker.RecordRequestProcessingCompletion(state, connection.WasResponseSendPosted());
    ExpectDelta(size, beforeSize, 1, 0);
    CacheManager::GetInstance().ResetCacheInfo(filename, 0);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, SendHelpersNeedNoMetricsArgumentsAndLeavePublicationToObserver)
{
    MockConnection connection;
    auto* size = MetricsStore::s_instance.m_vecUploadRequestSizeHistogram[static_cast<size_t>(Transport::Tcp)];
    const auto beforeSize = Sample(size);
    const auto beforeTotal = Sample(Latency(Transport::Tcp, Request::kUploadrequest));
    UploadResponse response;
    ASSERT_TRUE(SendMessageToRemoteFinal(connection, response, "test"));
    ExpectDelta(size, beforeSize, 0, 0);
    Metrics::RegisterRequest(Transport::Tcp, Request::kUploadrequest, ResponseCode::SUCCESS, 4096, {.totalMs = 2.5});
    ExpectDelta(size, beforeSize, 1, 4096);
    ExpectDelta(Latency(Transport::Tcp, Request::kUploadrequest), beforeTotal, 1, 2.5);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, ShortFinalWriteDoesNotPublishSuccessfulSamples)
{
    ShortWriteConnection connection;
    const auto before = SuccessfulSamples(Transport::Tcp, Request::kUploadrequest);
    auto* counter = Counter(Transport::Tcp, Request::kUploadrequest, ResponseCode::NETWORK_ERROR);
    const auto count = counter->Value();
    UploadResponse response;
    ASSERT_FALSE(SendMessageToRemoteFinal(connection, response, "test"));
    Metrics::RegisterRequest(Transport::Tcp, Request::kUploadrequest, ResponseCode::NETWORK_ERROR, 4096, {.totalMs = 2});
    EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
    ExpectNoSuccessfulSamples(before);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, IbConnectionDiskReadTimingOutlivesConnectionAndWorkerState)
{
    auto* histogram = MetricsStore::s_instance.m_vecDiskReadDuration[static_cast<size_t>(Transport::Ib)];
    const auto before = Sample(histogram);
    {
        auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 4096);
        EXPECT_FALSE(state.GetRequestDiskReadDuration().has_value());
        {
            IBConnection connection({}, nullptr, 0, 0, MakeIBSendWrId(0), m_tracker, state);
            IConnection& transport = connection;
            EXPECT_FALSE(transport.GetDiskReadDuration().has_value());
            transport.AddDiskReadDuration(Clock::duration::zero());
            ASSERT_TRUE(state.GetRequestDiskReadDuration().has_value());
            EXPECT_EQ(*state.GetRequestDiskReadDuration(), Clock::duration::zero());
            transport.AddDiskReadDuration(125us);
            transport.AddDiskReadDuration(250us);
            ASSERT_TRUE(transport.GetDiskReadDuration().has_value());
            EXPECT_EQ(*transport.GetDiskReadDuration(), 375us);
        }
        EXPECT_EQ(*state.GetRequestDiskReadDuration(), 375us);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
    }
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(9, true, StartTime + 1500us));
    ExpectDelta(histogram, before, 1, 0.375);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, IbConnectionSnapshotsDiskReadBeforeImmediateSendCompletion)
{
    struct CompletingContext : ibv_context
    {
        IBRequestTracker* tracker = nullptr;
        IBRequestTracker::RequestState* state = nullptr;
        std::optional<Clock::duration> diskRead;
        bool completed = false;
    };
    CompletingContext context{};
    context.tracker = &m_tracker;
    context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr**)
    {
        auto& completion = *static_cast<CompletingContext*>(qp->context);
        completion.diskRead = completion.state->GetRequestDiskReadDuration();
        completion.completed = completion.tracker->RecordRequestResponseSendCompletion(wr->sg_list->addr, true);
        return 0;
    };
    ibv_qp qp{};
    qp.context = &context;
    ibutils::shared_ibv_qp sharedQp(&qp, [](ibv_qp*) {});
    auto state = State(Request::kDownloadrequest, ResponseCode::SUCCESS, 1);
    context.state = &state;
    const auto now = Clock::now();
    state.RecordRequestEnqueue(now - 4ms);
    state.RecordRequestDequeue(now);
    auto* histogram = MetricsStore::s_instance.m_vecDiskReadDuration[static_cast<size_t>(Transport::Ib)];
    const auto before = Sample(histogram);
    std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::tmpfile(), &std::fclose);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(std::fputc('d', file.get()), 'd');
    ASSERT_EQ(std::fflush(file.get()), 0);
    std::array<char, 1> buffer{};
    IBConnection connection(sharedQp, buffer.data(), 0, 0, MakeIBSendWrId(0), m_tracker, state);
    ASSERT_TRUE(connection.Sendfile(fileno(file.get()), 0, 1));
    EXPECT_TRUE(context.completed);
    ASSERT_TRUE(context.diskRead.has_value());
    EXPECT_EQ(connection.GetDiskReadDuration(), context.diskRead);
    const auto readMs = std::chrono::duration<double, std::milli>(*context.diskRead).count();
    ExpectDelta(histogram, before, context.diskRead->count() > 0 ? 1u : 0u, readMs);
    connection.AddDiskReadDuration(250us);
    m_tracker.RecordRequestProcessingCompletion(state, true);
    ExpectDelta(histogram, before, context.diskRead->count() > 0 ? 1u : 0u, readMs);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, IbConnectionDiskWriteTimingOutlivesConnectionAndWorkerState)
{
    auto* histogram = MetricsStore::s_instance.m_vecDiskWriteDuration[static_cast<size_t>(Transport::Ib)];
    const auto before = Sample(histogram);
    {
        auto state = State(Request::kUploadrequest, ResponseCode::SUCCESS, 4096);
        EXPECT_FALSE(state.GetRequestDiskWriteDuration().has_value());
        {
            IBConnection connection({}, nullptr, 0, 0, MakeIBSendWrId(0), m_tracker, state);
            IConnection& transport = connection;
            EXPECT_FALSE(transport.GetDiskWriteDuration().has_value());
            transport.AddDiskWriteDuration(Clock::duration::zero());
            ASSERT_TRUE(state.GetRequestDiskWriteDuration().has_value());
            EXPECT_EQ(*state.GetRequestDiskWriteDuration(), Clock::duration::zero());
            transport.AddDiskWriteDuration(125us);
            transport.AddDiskWriteDuration(250us);
            ASSERT_TRUE(transport.GetDiskWriteDuration().has_value());
            EXPECT_EQ(*transport.GetDiskWriteDuration(), 375us);
        }
        EXPECT_EQ(*state.GetRequestDiskWriteDuration(), 375us);
        ASSERT_TRUE(m_tracker.RecordRequestResponseSendStart(state, 9, StartTime + 500us));
    }
    ASSERT_TRUE(m_tracker.RecordRequestResponseSendCompletion(9, true, StartTime + 1500us));
    ExpectDelta(histogram, before, 1, 0.375);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, IbConnectionSnapshotsDiskWriteBeforeImmediateSendCompletion)
{
    struct CompletingContext : ibv_context
    {
        IBRequestTracker* tracker = nullptr;
        bool completed = false;
    };
    CompletingContext context{};
    context.tracker = &m_tracker;
    context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr**)
    {
        auto& completion = *static_cast<CompletingContext*>(qp->context);
        completion.completed = completion.tracker->RecordRequestResponseSendCompletion(wr->sg_list->addr, true);
        return 0;
    };
    ibv_qp qp{};
    qp.context = &context;
    ibutils::shared_ibv_qp sharedQp(&qp, [](ibv_qp*) {});
    auto state = State(Request::kUploadrequest, ResponseCode::SUCCESS, 4096);
    const auto now = Clock::now();
    state.RecordRequestEnqueue(now - 4ms);
    state.RecordRequestDequeue(now);
    auto* histogram = MetricsStore::s_instance.m_vecDiskWriteDuration[static_cast<size_t>(Transport::Ib)];
    const auto before = Sample(histogram);
    std::array<char, 1> buffer{};
    {
        IBConnection connection(sharedQp, buffer.data(), 0, 0, MakeIBSendWrId(0), m_tracker, state);
        connection.AddDiskWriteDuration(125us);
        char response = 'r';
        ASSERT_EQ(connection.WriteFinal(&response, 1), 1);
        EXPECT_TRUE(context.completed);
        ExpectDelta(histogram, before, 1, 0.125);
        connection.AddDiskWriteDuration(250us);
    }
    m_tracker.RecordRequestProcessingCompletion(state, true);
    ExpectDelta(histogram, before, 1, 0.125);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, GenericObserverRecordsTcpTotalAndTransferWithoutIbPhases)
{
    const auto before = SuccessfulSamples(Transport::Tcp, Request::kDownloadrequest);
    Metrics::RegisterRequest(Transport::Tcp, Request::kDownloadrequest, ResponseCode::SUCCESS, 256,
                             {.totalMs = 3.5, .transferMs = 0.5});
    ExpectDelta(Latency(Transport::Tcp), before[0].second, 1, 3.5);
    const auto t = static_cast<size_t>(Transport::Tcp);
    ExpectDelta(MetricsStore::s_instance.m_vecDownloadTransferDuration[t], before[3].second, 1, 0.5);
    EXPECT_EQ(MetricsStore::s_instance.m_vecQueuingDuration[t], nullptr);
    EXPECT_EQ(MetricsStore::s_instance.m_vecDiskReadDuration[t], nullptr);
    EXPECT_EQ(MetricsStore::s_instance.m_vecUploadQueuingDuration[t], nullptr);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, GenericObserverKeepsTransferHistogramsSeparateByRequestAndTransport)
{
    auto& store = MetricsStore::s_instance;
    std::array<HistogramSample, static_cast<size_t>(Transport::Count)> downloads;
    std::array<HistogramSample, static_cast<size_t>(Transport::Count)> uploads;
    for (size_t t = 0; t < downloads.size(); ++t)
    {
        ASSERT_NE(store.m_vecDownloadTransferDuration[t], nullptr);
        ASSERT_NE(store.m_vecUploadTransferDuration[t], nullptr);
        EXPECT_NE(store.m_vecDownloadTransferDuration[t], store.m_vecUploadTransferDuration[t]);
        downloads[t] = Sample(store.m_vecDownloadTransferDuration[t]);
        uploads[t] = Sample(store.m_vecUploadTransferDuration[t]);
    }

    for (const auto transport : {Transport::Tcp, Transport::Ib})
    {
        const auto t = static_cast<size_t>(transport);
        Metrics::RegisterRequest(
            transport, Request::kUploadrequest, ResponseCode::SUCCESS, 256, {.transferMs = 0.125});
        for (size_t other = 0; other < downloads.size(); ++other)
        {
            ExpectDelta(store.m_vecDownloadTransferDuration[other], downloads[other], 0, 0);
            ExpectDelta(store.m_vecUploadTransferDuration[other], uploads[other], other == t ? 1u : 0u,
                        other == t ? 0.125 : 0.0);
        }
        uploads[t] = Sample(store.m_vecUploadTransferDuration[t]);

        Metrics::RegisterRequest(
            transport, Request::kDownloadrequest, ResponseCode::SUCCESS, 256, {.transferMs = 0.75});
        for (size_t other = 0; other < downloads.size(); ++other)
        {
            ExpectDelta(store.m_vecDownloadTransferDuration[other], downloads[other], other == t ? 1u : 0u,
                        other == t ? 0.75 : 0.0);
            ExpectDelta(store.m_vecUploadTransferDuration[other], uploads[other], 0, 0);
        }
        downloads[t] = Sample(store.m_vecDownloadTransferDuration[t]);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, GenericObserverUsesFinalErrorStatusAndSuppressesAllSuccessSamples)
{
    for (const auto transport : {Transport::Tcp, Transport::Ib})
    {
        for (const auto type : {Request::kDownloadrequest, Request::kUploadrequest})
        {
            for (const auto code : {ResponseCode::NETWORK_ERROR, ResponseCode::INTERNAL_ERROR})
            {
                const auto before = SuccessfulSamples(transport, type);
                auto* counter = Counter(transport, type, code);
                const auto count = counter->Value();
                Metrics::RegisterRequest(transport, type, code, 8192,
                                         {.totalMs = 4, .queuingMs = 3, .transferMs = 2, .diskReadMs = 1});
                EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
                ExpectNoSuccessfulSamples(before);
            }
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(IBRequestTrackerTest, InvalidRequestAndResponseKindsUseUnknownLabelsSafely)
{
    for (const auto type : {Request::kEndmarker, static_cast<Request::TypeCase>(-1)})
    {
        auto* counter = Counter(Transport::Tcp, Request::TYPE_NOT_SET, ResponseCode::NOT_SET);
        const auto count = counter->Value();
        const auto before = SuccessfulSamples(Transport::Tcp, Request::TYPE_NOT_SET);
        Metrics::RegisterRequest(Transport::Tcp, type, static_cast<ResponseCode>(999), 0, {.totalMs = 1});
        EXPECT_DOUBLE_EQ(counter->Value(), count + 1);
        ExpectNoSuccessfulSamples(before);
    }
}
//---------------------------------------------------------------------------------------------------------------------
