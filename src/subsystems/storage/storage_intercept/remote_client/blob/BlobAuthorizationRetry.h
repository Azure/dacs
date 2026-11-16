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
#include "Retry.h"
#include "StorageInterceptLogger.h"

#include <azure/core/http/http.hpp>
#include <azure/core/http/policies/policy.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string_view>
#include <thread>
//---------------------------------------------------------------------------------------------------------------------
namespace blobauthretry
{
inline bool IsAuthorizationPermissionMismatch(int statusCode, std::string_view errorCode)
{
    return statusCode == 403 && errorCode == "AuthorizationPermissionMismatch";
}

inline bool ShouldRetry(
    int statusCode,
    std::string_view errorCode,
    bool hasRefreshableCredential,
    uint32_t attempt,
    uint32_t maxAttempts)
{
    return hasRefreshableCredential
        && IsAuthorizationPermissionMismatch(statusCode, errorCode)
        && attempt < maxAttempts;
}

class AuthorizationRetryPolicy final : public Azure::Core::Http::Policies::HttpPolicy
{
public:
    AuthorizationRetryPolicy(
        uint32_t maxAttempts,
        std::chrono::seconds baseDelay,
        std::chrono::seconds maxDelay)
        : m_maxAttempts(std::max(1u, maxAttempts))
        , m_baseDelay(baseDelay)
        , m_maxDelay(maxDelay)
    {
    }

    std::unique_ptr<Azure::Core::Http::Policies::HttpPolicy> Clone() const override
    {
        return std::make_unique<AuthorizationRetryPolicy>(*this);
    }

    std::unique_ptr<Azure::Core::Http::RawResponse> Send(
        Azure::Core::Http::Request& request,
        Azure::Core::Http::Policies::NextHttpPolicy nextPolicy,
        const Azure::Core::Context& context) const override
    {
        std::chrono::steady_clock::time_point firstDenialTime;
        std::string lastDeniedRequestId;
        const auto host = request.GetUrl().GetHost();
        const auto path = request.GetUrl().GetPath();

        for (uint32_t attempt = 1; ; ++attempt)
        {
            context.ThrowIfCancelled();
            auto response = nextPolicy.Send(request, context);
            const int statusCode = static_cast<int>(response->GetStatusCode());
            const auto& headers = response->GetHeaders();
            const auto errorCode = headers.find("x-ms-error-code");
            const bool denied = errorCode != headers.end()
                && IsAuthorizationPermissionMismatch(statusCode, errorCode->second);

            if (denied)
            {
                if (attempt == 1)
                {
                    firstDenialTime = std::chrono::steady_clock::now();
                }
                const auto requestId = headers.find("x-ms-request-id");
                lastDeniedRequestId = requestId != headers.end() ? requestId->second : "";
            }

            if (!denied || attempt >= m_maxAttempts)
            {
                if (denied || attempt > 1)
                {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - firstDenialTime).count();
                    if (statusCode >= 200 && statusCode < 300)
                    {
                        LOG_INFO("SdkBlobClient operation recovered after AuthorizationPermissionMismatch. "
                            "method={} host={} path={} attempts={} elapsedSinceFirstDenialMs={} lastDeniedRequestId={}",
                            request.GetMethod().ToString(), host, path, attempt, elapsed, lastDeniedRequestId);
                    }
                    else
                    {
                        LOG_ERROR("SdkBlobClient AuthorizationPermissionMismatch retry ended without recovery. "
                            "method={} host={} path={} attempts={} status={} elapsedSinceFirstDenialMs={} lastDeniedRequestId={}",
                            request.GetMethod().ToString(), host, path, attempt, statusCode, elapsed, lastDeniedRequestId);
                    }
                }
                return response;
            }

            const auto delay = m_baseDelay.count() > 0 && m_maxDelay.count() > 0
                ? storageretry::GetRetryIntervalExpJitter(attempt, m_baseDelay, m_maxDelay)
                : std::chrono::seconds::zero();
            LOG_WARN("SdkBlobClient AuthorizationPermissionMismatch; retrying operation. "
                "method={} host={} path={} attempt={}/{} backoffSeconds={} requestId={}",
                request.GetMethod().ToString(), host, path, attempt, m_maxAttempts,
                delay.count(), lastDeniedRequestId);
            response.reset();
            context.ThrowIfCancelled();
            const auto deadline = std::chrono::steady_clock::now() + delay;
            for (auto now = std::chrono::steady_clock::now(); now < deadline;
                now = std::chrono::steady_clock::now())
            {
                std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(200)));
                context.ThrowIfCancelled();
            }
            context.ThrowIfCancelled();
            if (auto* body = request.GetBodyStream())
            {
                body->Rewind();
            }
        }
    }

private:
    const uint32_t m_maxAttempts;
    const std::chrono::seconds m_baseDelay;
    const std::chrono::seconds m_maxDelay;
};
}
//---------------------------------------------------------------------------------------------------------------------
