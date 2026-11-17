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
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
//---------------------------------------------------------------------------------------------------------------------
class ServerLifecycle
{
    public:
        using Clock = std::chrono::steady_clock;
        using TimePoint = Clock::time_point;

        ServerLifecycle() = default;

        static ServerLifecycle& GetInstance();

        bool TryStartRequest();
        // Tracks additional work for an already-admitted request, including during shutdown.
        void StartWorkForAcceptedRequest();
        void FinishRequest();

        bool RequestShutdown(std::chrono::seconds timeout);
        bool IsShutdownRequested() const;
        bool WaitForShutdownFor(std::chrono::seconds timeout);
        bool WaitForRequestsUntil(TimePoint deadline);
        TimePoint GetShutdownDeadline() const;

        void CompleteShutdown();
        bool WaitForShutdownCompletionUntil(TimePoint deadline);

    private:
        mutable std::mutex m_mutex;
        std::condition_variable m_conditionVariable;
        bool m_shutdownRequested = false;
        bool m_shutdownCompleted = false;
        std::size_t m_pendingRequests = 0;
        TimePoint m_shutdownDeadline = TimePoint::max();
};
//---------------------------------------------------------------------------------------------------------------------
