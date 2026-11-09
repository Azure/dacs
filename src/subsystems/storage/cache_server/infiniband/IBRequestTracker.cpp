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
#include "IBRequestTracker.h"
#include "IBConstants.h"
#include "Metrics.h"
#include "Logger.h"
//---------------------------------------------------------------------------------------------------------------------
IBRequestTracker::IBRequestTracker()
{
    m_pending.reserve(static_cast<std::size_t>(DEFAULT_RECEIVE_BUFFERS));
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RequestState::RecordRequestEnqueue(Clock::time_point time)
{
    m_enqueueTime = time;
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RequestState::RecordRequestDequeue(Clock::time_point time)
{
    m_dequeueTime = time;
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RequestState::RecordRequestProcessingStart()
{
    m_processingStarted = true;
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RequestState::RecordRequestDiskReadDuration(Clock::duration duration)
{
    m_diskReadDuration = m_diskReadDuration.value_or(Clock::duration::zero()) + duration;
}
//---------------------------------------------------------------------------------------------------------------------
std::optional<IBRequestTracker::Clock::duration> IBRequestTracker::RequestState::GetRequestDiskReadDuration() const
{
    return m_diskReadDuration;
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RequestState::RecordRequestDiskWriteDuration(Clock::duration duration)
{
    m_diskWriteDuration = m_diskWriteDuration.value_or(Clock::duration::zero()) + duration;
}
//---------------------------------------------------------------------------------------------------------------------
std::optional<IBRequestTracker::Clock::duration> IBRequestTracker::RequestState::GetRequestDiskWriteDuration() const
{
    return m_diskWriteDuration;
}
//---------------------------------------------------------------------------------------------------------------------
bool IBRequestTracker::RecordRequestResponseSendStart(RequestState& request,
                                                      uint64_t bufferAddress,
                                                      Clock::time_point time)
{
    if (!request.m_processingStarted || request.m_finished)
    {
        LOG_WARN("Response SEND metrics outside processing addr={}", bufferAddress);
        return false;
    }
    if (request.m_sendStarted)
    {
        LOG_WARN("Response SEND already recorded for metrics addr={}", bufferAddress);
        return false;
    }
    request.m_sendStarted = true;
    request.m_bufferAddress = bufferAddress;
    request.m_sendPostTime = time;
    {
        std::lock_guard lock(m_mutex);
        request.m_pendingSend = m_pending.try_emplace(bufferAddress, request).second;
    }
    if (!request.m_pendingSend)
    {
        LOG_ERROR("Pending response SEND already exists for metrics addr={}", bufferAddress);
    }
    return request.m_pendingSend;
}
//---------------------------------------------------------------------------------------------------------------------
bool IBRequestTracker::RecordRequestResponseSendCompletion(uint64_t bufferAddress, bool succeeded, Clock::time_point time)
{
    RequestState request{};
    {
        std::lock_guard lock(m_mutex);
        auto requestIterator = m_pending.find(bufferAddress);
        if (requestIterator == m_pending.end())
        {
            LOG_WARN("No pending response SEND metrics for completion addr={}", bufferAddress);
            return false;
        }
        request = requestIterator->second;
        m_pending.erase(requestIterator);
    }

    ResponseCode responseCode = request.responseCode;
    if (!succeeded && responseCode == ResponseCode::SUCCESS)
    {
        responseCode = ResponseCode::NETWORK_ERROR;
    }
    RequestTiming timing;
    if (responseCode == ResponseCode::SUCCESS)
    {
        if (request.m_enqueueTime)
        {
            timing.totalMs = std::chrono::duration<double, std::milli>(time - *request.m_enqueueTime).count();
        }
        else
        {
            LOG_WARN("Missing enqueue timestamp for successful IB request addr={}", bufferAddress);
        }
        if (request.m_enqueueTime && request.m_dequeueTime)
        {
            timing.queuingMs =
                std::chrono::duration<double, std::milli>(*request.m_dequeueTime - *request.m_enqueueTime).count();
        }
        if (request.requestType == cache::Request::kDownloadrequest)
        {
            timing.transferMs = std::chrono::duration<double, std::milli>(time - request.m_sendPostTime).count();
            if (request.m_diskReadDuration && request.m_diskReadDuration->count() > 0)
            {
                timing.diskReadMs = std::chrono::duration<double, std::milli>(*request.m_diskReadDuration).count();
            }
        }
        else if (request.requestType == cache::Request::kUploadrequest && request.m_diskWriteDuration)
        {
            timing.diskWriteMs = std::chrono::duration<double, std::milli>(*request.m_diskWriteDuration).count();
        }
    }
    Metrics::RegisterRequest(Transport::Ib, request.requestType, responseCode, request.fileSize, timing);
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
void IBRequestTracker::RecordRequestProcessingCompletion(RequestState& request, bool responseSendPosted)
{
    if (!request.m_processingStarted || request.m_finished)
    {
        return;
    }
    request.m_finished = true;
    // Posted SEND metrics are handled by SEND completion, which may have already run.
    if (responseSendPosted)
    {
        return;
    }
    if (request.m_pendingSend)
    {
        std::lock_guard lock(m_mutex);
        if (m_pending.erase(request.m_bufferAddress) == 0)
        {
            LOG_ERROR("Missing unposted response SEND metrics addr={}", request.m_bufferAddress);
        }
    }
    const ResponseCode responseCode = request.responseCode == ResponseCode::SUCCESS
        ? ResponseCode::NETWORK_ERROR : request.responseCode;
    Metrics::RegisterRequest(Transport::Ib, request.requestType, responseCode, request.fileSize, {});
}
//---------------------------------------------------------------------------------------------------------------------
