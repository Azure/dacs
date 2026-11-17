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
#include "RequestCompletionGuard.h"
#include <gtest/gtest.h>
#include <chrono>
#include <thread>
//---------------------------------------------------------------------------------------------------------------------
using namespace std::chrono_literals;
//---------------------------------------------------------------------------------------------------------------------
class ServerLifecycleTest : public testing::Test
{
};
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, RejectsRequestsAfterShutdownStarts)
{
    ServerLifecycle lifecycle;

    ASSERT_TRUE(lifecycle.TryStartRequest());
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));
    EXPECT_FALSE(lifecycle.TryStartRequest());

    lifecycle.FinishRequest();
    EXPECT_TRUE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 100ms));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, IgnoresFinishRequestWhenNoRequestsArePending)
{
    ServerLifecycle lifecycle;

    lifecycle.FinishRequest();

    ASSERT_TRUE(lifecycle.TryStartRequest());
    lifecycle.FinishRequest();
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));
    EXPECT_TRUE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 100ms));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, WaitsForPendingRequestsToFinish)
{
    ServerLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.TryStartRequest());
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));

    std::thread request([&lifecycle]() {
        std::this_thread::sleep_for(50ms);
        lifecycle.FinishRequest();
    });

    EXPECT_TRUE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 500ms));
    request.join();
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, IncludesBackgroundWorkStartedByAdmittedRequest)
{
    ServerLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.TryStartRequest());
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));
    EXPECT_FALSE(lifecycle.TryStartRequest());
    lifecycle.StartWorkForAcceptedRequest();
    lifecycle.FinishRequest();

    EXPECT_FALSE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 20ms));
    lifecycle.FinishRequest();
    EXPECT_TRUE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 100ms));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, CompletionGuardAdoptsAlreadyCountedWork)
{
    ServerLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.TryStartRequest());
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));

    {
        RequestCompletionGuard guard(lifecycle);
        EXPECT_FALSE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 20ms));
    }

    EXPECT_TRUE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 100ms));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, StopsWaitingAtDeadline)
{
    ServerLifecycle lifecycle;
    ASSERT_TRUE(lifecycle.TryStartRequest());
    ASSERT_TRUE(lifecycle.RequestShutdown(1s));

    EXPECT_FALSE(lifecycle.WaitForRequestsUntil(ServerLifecycle::Clock::now() + 20ms));
    lifecycle.FinishRequest();
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, InterruptsBackgroundWaitOnShutdown)
{
    ServerLifecycle lifecycle;
    bool shutdownObserved = false;
    std::thread background([&lifecycle, &shutdownObserved]() {
        shutdownObserved = lifecycle.WaitForShutdownFor(5s);
    });

    ASSERT_TRUE(lifecycle.RequestShutdown(1s));
    background.join();
    EXPECT_TRUE(shutdownObserved);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, DuplicateShutdownRequestDoesNotChangeDeadline)
{
    ServerLifecycle lifecycle;

    ASSERT_TRUE(lifecycle.RequestShutdown(10s));
    const auto originalDeadline = lifecycle.GetShutdownDeadline();

    EXPECT_FALSE(lifecycle.RequestShutdown(30s));
    EXPECT_EQ(lifecycle.GetShutdownDeadline(), originalDeadline);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, WaitForShutdownCompletionReturnsTrueAfterCompletion)
{
    ServerLifecycle lifecycle;

    std::thread completer([&lifecycle]() {
        std::this_thread::sleep_for(50ms);
        lifecycle.CompleteShutdown();
    });

    EXPECT_TRUE(lifecycle.WaitForShutdownCompletionUntil(ServerLifecycle::Clock::now() + 500ms));
    completer.join();
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(ServerLifecycleTest, WaitForShutdownCompletionStopsAtDeadline)
{
    ServerLifecycle lifecycle;

    EXPECT_FALSE(lifecycle.WaitForShutdownCompletionUntil(ServerLifecycle::Clock::now() + 20ms));
}
//---------------------------------------------------------------------------------------------------------------------
