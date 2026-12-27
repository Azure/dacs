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
#include "BlobAuthorizationRetry.h"
#include "ScriptedBlobTransport.h"

#include <azure/core/internal/http/pipeline.hpp>
#include <algorithm>
#include <thread>
#include "gtest/gtest.h"
//---------------------------------------------------------------------------------------------------------------------
namespace
{
using Azure::Core::Http::HttpStatusCode;
using Azure::Core::Http::HttpMethod;
using Azure::Core::Http::Request;
using Azure::Core::Http::_internal::HttpPipeline;

HttpPipeline MakePipeline(const std::shared_ptr<ScriptedBlobTransport>& transport, uint32_t attempts = 3,
    int32_t transientRetries = 0, std::chrono::seconds authorizationDelay = std::chrono::seconds::zero())
{
    Azure::Core::_internal::ClientOptions options;
    options.Transport.Transport = transport;
    options.Retry.MaxRetries = transientRetries;
    options.Retry.RetryDelay = std::chrono::milliseconds::zero();
    options.Retry.MaxRetryDelay = std::chrono::milliseconds::zero();
    options.PerOperationPolicies.emplace_back(std::make_unique<blobauthretry::AuthorizationRetryPolicy>(
        attempts, authorizationDelay, authorizationDelay));
    return HttpPipeline(options, "authorization-retry-test", "1.0", {}, {});
}

ScriptedBlobTransport::Reply Denied()
{
    return {HttpStatusCode::Forbidden, "AuthorizationPermissionMismatch", ""};
}

class FailingRewindStream final : public Azure::Core::IO::BodyStream
{
public:
    int64_t Length() const override { return 0; }

    void Rewind() override
    {
        if (++m_rewinds > 1)
        {
            throw std::runtime_error("Body rewind failed");
        }
    }

private:
    size_t OnRead(uint8_t*, size_t, const Azure::Core::Context&) override { return 0; }
    size_t m_rewinds = 0;
};
}

TEST(BlobAuthorizationRetryTest, PipelineRecoversAfterZeroOneOrTwoDenials)
{
    for (size_t denials = 0; denials < 3; ++denials)
    {
        std::vector<ScriptedBlobTransport::Reply> replies(denials, Denied());
        replies.push_back({HttpStatusCode::Ok, "", ""});
        auto transport = std::make_shared<ScriptedBlobTransport>(std::move(replies));
        auto pipeline = MakePipeline(transport);
        Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

        EXPECT_EQ(pipeline.Send(request, Azure::Core::Context{})->GetStatusCode(), HttpStatusCode::Ok);
        EXPECT_EQ(transport->bodies.size(), denials + 1);
    }
}

TEST(BlobAuthorizationRetryTest, PipelineReturnsLastDenialAtAttemptLimit)
{
    for (uint32_t limit : {0u, 1u, 3u})
    {
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>(3, Denied()));
        auto pipeline = MakePipeline(transport, limit);
        Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

        auto response = pipeline.Send(request, Azure::Core::Context{});
        const auto attempts = std::max(1u, limit);
        EXPECT_EQ(response->GetStatusCode(), HttpStatusCode::Forbidden);
        EXPECT_EQ(transport->bodies.size(), attempts);
        EXPECT_EQ(response->GetHeaders().at("x-ms-error-code"), "AuthorizationPermissionMismatch");
        EXPECT_EQ(response->GetHeaders().at("x-ms-request-id"), "request-" + std::to_string(attempts));
    }
}

TEST(BlobAuthorizationRetryTest, PipelineDoesNotRetryOtherErrors)
{
    for (const auto& reply : std::vector<ScriptedBlobTransport::Reply>{
        {HttpStatusCode::Forbidden, "AuthenticationFailed", ""},
        {HttpStatusCode::Forbidden, "AccountIsDisabled", ""},
        {HttpStatusCode::Forbidden, "", ""},
        {HttpStatusCode::Unauthorized, "AuthorizationPermissionMismatch", ""},
        {HttpStatusCode::NotFound, "AuthorizationPermissionMismatch", ""},
        {HttpStatusCode::InternalServerError, "AuthorizationPermissionMismatch", ""}})
    {
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>{reply});
        auto pipeline = MakePipeline(transport);
        Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

        EXPECT_EQ(pipeline.Send(request, Azure::Core::Context{})->GetStatusCode(), reply.status);
        EXPECT_EQ(transport->bodies.size(), 1u);
    }
}

TEST(BlobAuthorizationRetryTest, PipelineRewindsDataAndCommitBodiesAcrossMultipleDenials)
{
    for (const std::string body : {"block data", "<BlockList><Latest>block-id</Latest></BlockList>"})
    {
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>{Denied(), Denied(), {HttpStatusCode::Created, "", ""}});
        auto pipeline = MakePipeline(transport);
        Azure::Core::IO::MemoryBodyStream stream(
            reinterpret_cast<const uint8_t*>(body.data()), body.size());
        Request request(HttpMethod::Put,
            Azure::Core::Url("https://account.blob.core.windows.net/container/blob?sig=must-not-be-logged"), &stream);

        EXPECT_EQ(pipeline.Send(request, Azure::Core::Context{})->GetStatusCode(), HttpStatusCode::Created);
        EXPECT_EQ(transport->bodies, (std::vector<std::string>{body, body, body}));
    }
}

TEST(BlobAuthorizationRetryTest, PipelinePreservesTransientRetriesAndStopsOnDifferentTerminalError)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{
            {HttpStatusCode::InternalServerError, "", ""}, Denied(),
            {HttpStatusCode::InternalServerError, "", ""}, {HttpStatusCode::NotFound, "", ""}});
    auto pipeline = MakePipeline(transport, 3, 1);
    Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

    EXPECT_EQ(pipeline.Send(request, Azure::Core::Context{})->GetStatusCode(), HttpStatusCode::NotFound);
    EXPECT_EQ(transport->sendCount, 4u);
}

TEST(BlobAuthorizationRetryTest, PipelineKeepsAttemptStateLocalToEachSend)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied(), {HttpStatusCode::Ok, "", ""},
            Denied(), {HttpStatusCode::Ok, "", ""}});
    auto pipeline = MakePipeline(transport, 2);
    for (size_t call = 0; call < 2; ++call)
    {
        Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));
        EXPECT_EQ(pipeline.Send(request, Azure::Core::Context{})->GetStatusCode(), HttpStatusCode::Ok);
    }
    EXPECT_EQ(transport->bodies.size(), 4u);
}

TEST(BlobAuthorizationRetryTest, PipelineDoesNotResendAfterCancellation)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied()});
    auto pipeline = MakePipeline(transport);
    Azure::Core::Context context;
    transport->onSend = [&context]() { context.Cancel(); };
    Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

    EXPECT_THROW(pipeline.Send(request, context), Azure::Core::OperationCancelledException);
    EXPECT_EQ(transport->bodies.size(), 1u);
}

TEST(BlobAuthorizationRetryTest, PipelineCancelsDuringNonzeroBackoff)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied()});
    auto pipeline = MakePipeline(transport, 3, 0, std::chrono::seconds(10));
    Azure::Core::Context context;
    std::jthread canceller;
    transport->onSend = [&]()
    {
        canceller = std::jthread([&context]()
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            context.Cancel();
        });
    };
    Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(pipeline.Send(request, context), Azure::Core::OperationCancelledException);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(900));
    EXPECT_EQ(transport->sendCount, 1u);
}

TEST(BlobAuthorizationRetryTest, PipelineObservesDeadlineDuringNonzeroBackoff)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied()});
    auto pipeline = MakePipeline(transport, 3, 0, std::chrono::seconds(10));
    Azure::Core::Context context(Azure::DateTime(
        std::chrono::system_clock::now() + std::chrono::milliseconds(250)));
    Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(pipeline.Send(request, context), Azure::Core::OperationCancelledException);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(900));
    EXPECT_EQ(transport->sendCount, 1u);
}

TEST(BlobAuthorizationRetryTest, PipelinePropagatesUnexpectedFailureWithoutRetry)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied()});
    transport->onSend = []() { throw std::logic_error("scripted failure"); };
    auto pipeline = MakePipeline(transport);
    Request request(HttpMethod::Get, Azure::Core::Url("https://account.blob.core.windows.net/container/blob"));

    EXPECT_THROW(pipeline.Send(request, Azure::Core::Context{}), std::logic_error);
    EXPECT_EQ(transport->sendCount, 1u);
}

TEST(BlobAuthorizationRetryTest, PipelineDoesNotResendWhenBodyRewindFails)
{
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{Denied()});
    auto pipeline = MakePipeline(transport);
    FailingRewindStream stream;
    Request request(HttpMethod::Put,
        Azure::Core::Url("https://account.blob.core.windows.net/container/blob"), &stream);

    EXPECT_THROW(pipeline.Send(request, Azure::Core::Context{}), std::runtime_error);
    EXPECT_EQ(transport->sendCount, 1u);
}
