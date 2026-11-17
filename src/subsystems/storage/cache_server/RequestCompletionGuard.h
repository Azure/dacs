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
class ServerLifecycle;
//---------------------------------------------------------------------------------------------------------------------
class RequestCompletionGuard
{
    public:
        // Caller must have already counted this work in the lifecycle.
        // Calls FinishRequest() on destruction; does not increment the count.
        explicit RequestCompletionGuard(ServerLifecycle& lifecycle);
        ~RequestCompletionGuard();

        RequestCompletionGuard(const RequestCompletionGuard&) = delete;
        RequestCompletionGuard& operator=(const RequestCompletionGuard&) = delete;

    private:
        ServerLifecycle& m_lifecycle;
};
//---------------------------------------------------------------------------------------------------------------------
