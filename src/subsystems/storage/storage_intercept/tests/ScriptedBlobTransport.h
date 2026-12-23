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

#include <azure/core/http/transport.hpp>

#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

class ScriptedBlobTransport final : public Azure::Core::Http::HttpTransport
{
public:
    struct Reply
    {
        Azure::Core::Http::HttpStatusCode status;
        std::string errorCode;
        std::string body;
    };

    explicit ScriptedBlobTransport(std::vector<Reply> replies) : m_replies(std::move(replies)) {}

    std::unique_ptr<Azure::Core::Http::RawResponse> Send(
        Azure::Core::Http::Request& request, const Azure::Core::Context& context) override
    {
        ++sendCount;
        if (bodies.size() >= m_replies.size())
        {
            throw std::logic_error("Unexpected HTTP request after scripted replies were exhausted");
        }
        std::string body;
        if (auto* stream = request.GetBodyStream())
        {
            const auto bytes = stream->ReadToEnd(context);
            body.assign(bytes.begin(), bytes.end());
        }
        bodies.push_back(std::move(body));
        urls.push_back(request.GetUrl().GetAbsoluteUrl());
        headers.push_back(request.GetHeaders());
        if (onSend)
        {
            onSend();
        }

        const auto& reply = m_replies[bodies.size() - 1];
        auto response = std::make_unique<Azure::Core::Http::RawResponse>(1, 1, reply.status, "Scripted");
        response->SetHeader("x-ms-request-id", "request-" + std::to_string(bodies.size()));
        if (!reply.errorCode.empty())
        {
            response->SetHeader("X-Ms-Error-Code", reply.errorCode);
        }
        response->SetHeader("content-length", std::to_string(reply.body.size()));
        response->SetHeader("last-modified", "Wed, 21 Oct 2015 07:28:00 GMT");
        response->SetHeader("x-ms-creation-time", "Wed, 21 Oct 2015 07:28:00 GMT");
        response->SetHeader("etag", "\"test-etag\"");
        response->SetHeader("x-ms-blob-type", "BlockBlob");
        response->SetHeader("x-ms-request-server-encrypted", "true");
        response->SetHeader("x-ms-server-encrypted", "true");
        const auto structuredBody = headers.back().find("x-ms-structured-body");
        if (reply.status == Azure::Core::Http::HttpStatusCode::Created
            && structuredBody != headers.back().end())
        {
            response->SetHeader("x-ms-structured-body", structuredBody->second);
        }
        if (reply.status == Azure::Core::Http::HttpStatusCode::PartialContent)
        {
            response->SetHeader("content-range", "bytes 0-3/4");
        }
        response->SetBody(std::vector<uint8_t>(reply.body.begin(), reply.body.end()));
        response->SetBodyStream(std::make_unique<Azure::Core::IO::MemoryBodyStream>(
            reinterpret_cast<const uint8_t*>(reply.body.data()), reply.body.size()));
        return response;
    }

    std::vector<std::string> bodies;
    size_t sendCount = 0;
    std::vector<std::string> urls;
    std::vector<Azure::Core::CaseInsensitiveMap> headers;
    std::function<void()> onSend;

private:
    const std::vector<Reply> m_replies;
};
