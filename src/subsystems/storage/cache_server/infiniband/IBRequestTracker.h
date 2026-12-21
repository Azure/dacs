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
//---------------------------------------------------------------------------------------------------------------------
#include "ResponseCode.h"
#include "cache.pb.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
//---------------------------------------------------------------------------------------------------------------------
// Owns IB metrics lifecycle state and completion snapshots, without waiting for worker return.
class IBRequestTracker
{
    public:
        using Clock = std::chrono::steady_clock;

        struct RequestState
        {
            cache::Request::TypeCase requestType = cache::Request::TYPE_NOT_SET;
            ResponseCode responseCode = ResponseCode::SUCCESS;
            std::size_t fileSize = 0;

            void RecordRequestEnqueue(Clock::time_point time = Clock::now());
            void RecordRequestDequeue(Clock::time_point time = Clock::now());
            void RecordRequestProcessingStart();
            void RecordRequestDiskReadDuration(Clock::duration duration);
            std::optional<Clock::duration> GetRequestDiskReadDuration() const;
            void RecordRequestDiskWriteDuration(Clock::duration duration);
            std::optional<Clock::duration> GetRequestDiskWriteDuration() const;

        private:
            friend class IBRequestTracker;

            std::optional<Clock::time_point> m_enqueueTime;
            std::optional<Clock::time_point> m_dequeueTime;
            Clock::time_point m_sendPostTime{};
            std::optional<Clock::duration> m_diskReadDuration;
            std::optional<Clock::duration> m_diskWriteDuration;
            uint64_t m_bufferAddress = 0;
            bool m_processingStarted = false;
            bool m_finished = false;
            bool m_sendStarted = false;
            bool m_pendingSend = false;
        };

        IBRequestTracker();

        bool RecordRequestResponseSendStart(RequestState& request,
                                            uint64_t bufferAddress,
                                            Clock::time_point time = Clock::now());
        bool RecordRequestResponseSendCompletion(uint64_t bufferAddress, bool succeeded,
                                                 Clock::time_point time = Clock::now());
        void RecordRequestProcessingCompletion(RequestState& request, bool responseSendPosted);

    private:
        std::mutex m_mutex;
        std::unordered_map<uint64_t, RequestState> m_pending;
};
//---------------------------------------------------------------------------------------------------------------------