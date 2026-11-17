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
#include "ServerLifecycle.h"
#include "Logger.h"
//---------------------------------------------------------------------------------------------------------------------
ServerLifecycle& ServerLifecycle::GetInstance()
{
    static ServerLifecycle s_instance;
    return s_instance;
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::TryStartRequest()
{
    std::lock_guard lock(m_mutex);
    if (m_shutdownRequested)
    {
        return false;
    }

    ++m_pendingRequests;
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
void ServerLifecycle::StartWorkForAcceptedRequest()
{
    std::lock_guard lock(m_mutex);
    ++m_pendingRequests;
}
//---------------------------------------------------------------------------------------------------------------------
void ServerLifecycle::FinishRequest()
{
    std::lock_guard lock(m_mutex);
    if (m_pendingRequests == 0)
    {
        LOG_CRITICAL("Attempted to finish a request when no requests were pending");
        return;
    }

    --m_pendingRequests;
    if (m_pendingRequests == 0)
    {
        m_conditionVariable.notify_all();
    }
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::RequestShutdown(std::chrono::seconds timeout)
{
    std::lock_guard lock(m_mutex);
    if (m_shutdownRequested)
    {
        return false;
    }

    m_shutdownRequested = true;
    m_shutdownDeadline = Clock::now() + timeout;
    m_conditionVariable.notify_all();
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::IsShutdownRequested() const
{
    std::lock_guard lock(m_mutex);
    return m_shutdownRequested;
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::WaitForShutdownFor(std::chrono::seconds timeout)
{
    std::unique_lock lock(m_mutex);
    return m_conditionVariable.wait_for(lock, timeout, [this]() {
        return m_shutdownRequested;
    });
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::WaitForRequestsUntil(TimePoint deadline)
{
    std::unique_lock lock(m_mutex);
    return m_conditionVariable.wait_until(lock, deadline, [this]() {
        return m_pendingRequests == 0;
    });
}
//---------------------------------------------------------------------------------------------------------------------
ServerLifecycle::TimePoint ServerLifecycle::GetShutdownDeadline() const
{
    std::lock_guard lock(m_mutex);
    return m_shutdownDeadline;
}
//---------------------------------------------------------------------------------------------------------------------
void ServerLifecycle::CompleteShutdown()
{
    std::lock_guard lock(m_mutex);
    m_shutdownCompleted = true;
    m_conditionVariable.notify_all();
}
//---------------------------------------------------------------------------------------------------------------------
bool ServerLifecycle::WaitForShutdownCompletionUntil(TimePoint deadline)
{
    std::unique_lock lock(m_mutex);
    return m_conditionVariable.wait_until(lock, deadline, [this]() {
        return m_shutdownCompleted;
    });
}
//---------------------------------------------------------------------------------------------------------------------
