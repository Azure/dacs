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
//---------------------------------------------------------------------------------------------------------------------
#include <gtest/gtest.h>

#include "ServerLocatorCache.h"
#include "FlatMapIndex.h"
#include "FlatRadixIndex.h"

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>
#include <utility>
//---------------------------------------------------------------------------------------------------------------------

namespace
{

uint64_t EpochNowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

} // namespace

class RegistrationGenerationPeer : public kvclient::ILocatorIndex
{
  public:
    using ILocatorIndex::NewRegistrationGeneration;
};

TEST(RegistrationGenerationTest, WrapsWithoutThrowingOrReturningZero)
{
    std::atomic<uint64_t> sequence{UINT64_MAX - 2};
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), UINT64_MAX - 1);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), UINT64_MAX);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), 1u);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), 2u);
}

//---------------------------------------------------------------------------------------------------------------------
class LocatorRequestTest : public ::testing::Test
{
  protected:
    // Start each test from a fresh flat-backed cache so state never leaks between tests. Prefix
    // tests override the backend with UseRadixBackend().
    void SetUp() override
    {
        kvclient::ResetServerLocatorCacheForTest(
            std::make_unique<kvclient::FlatMapIndex>(), /*nNodeId=*/0, /*nNumNodes=*/3);
    }

    static void UseRadixBackend()
    {
        kvclient::ResetServerLocatorCacheForTest(
            std::make_unique<kvclient::FlatRadixIndex>(), /*nNodeId=*/0, /*nNumNodes=*/3);
    }

    // Register a single block directly into the server cache (bypassing the RPC handler) so a
    // prefix-lookup test can set up chain state.
    static void RegisterBlock(const std::string& strKey, const std::string& strParent,
                              const std::string& strRoot, uint32_t nNodeId, uint64_t nContentSize,
                              uint64_t nExpiresAt = 0)
    {
        const uint64_t nNowMs = EpochNowMs();
        if (nExpiresAt == 0)
        {
            nExpiresAt = nNowMs + 60'000;
        }
        ContentReplica replica(nNodeId, nExpiresAt, nNowMs, nContentSize);
        kvclient::GetServerLocatorCache().Register(strKey, strParent, strRoot, replica);
    }
};

TEST_F(LocatorRequestTest, ConditionalRemovalDoesNotDeleteRecreatedRegistration)
{
    for (bool radix : {false, true})
    {
        SCOPED_TRACE(radix);
        if (radix) UseRadixBackend();
        else SetUp();
        auto& locator = kvclient::GetServerLocatorCache();
        const uint64_t now = EpochNowMs();
        const ContentReplica replica(1, now + 60'000, now, 100);
        const auto first = locator.Register("key", "", "", replica);
        const auto second = locator.Register("key", "", "", replica);
        ASSERT_NE(first, 0u);
        ASSERT_NE(first, second);
        EXPECT_FALSE(locator.Unregister("key", 1, first));
        EXPECT_EQ(locator.GetEntryCount(), 1u);
        EXPECT_EQ(locator.GetReplicaCount(), 1u);
        ASSERT_TRUE(locator.Refresh("key", 1, now + 120'000));
        EXPECT_TRUE(locator.Unregister("key", 1, second));
        EXPECT_EQ(locator.GetEntryCount(), 0u);
        EXPECT_EQ(locator.GetReplicaCount(), 0u);
        const auto recreated = locator.Register("key", "", "", replica);
        EXPECT_NE(recreated, second);
        EXPECT_FALSE(locator.Unregister("key", 1, second));
        const auto entry = locator.Lookup("key");
        ASSERT_TRUE(entry);
        EXPECT_EQ(entry->m_vReplicas.front().m_nRegistrationGeneration, recreated);
    }
}

TEST_F(LocatorRequestTest, ReregistrationReplacesSizeWithoutAddingASlot)
{
    for (bool radix : {false, true})
    {
        SCOPED_TRACE(radix);
        if (radix) UseRadixBackend();
        auto& locator = kvclient::GetServerLocatorCache();
        const uint64_t now = EpochNowMs();
        const auto first = locator.Register("key", ContentReplica(0, now + 60'000, now));
        const auto current = locator.Register("key", ContentReplica(0, now + 60'000, now, 4096));
        ASSERT_NE(current, 0u);
        EXPECT_NE(current, first);
        ASSERT_TRUE(locator.Refresh("key", 0, now + 120'000));

        const auto entry = locator.Lookup("key");
        ASSERT_TRUE(entry);
        ASSERT_EQ(entry->m_vReplicas.size(), 1u);
        EXPECT_EQ(entry->m_vReplicas.front().m_nContentSize, 4096u);
        EXPECT_EQ(entry->m_vReplicas.front().m_nRegistrationGeneration, current);
        if (radix)
        {
            const auto match = locator.PrefixLookup("", std::vector<std::string>{"key"}, now);
            ASSERT_EQ(match.selected.size(), 1u);
            EXPECT_EQ(match.selected.front().m_nContentSize, 4096u);
        }

        locator.Register("key", ContentReplica::MakeBlobReplica(now - 1, now));
        EXPECT_EQ(locator.GetReplicaCount(), 2u);
        EXPECT_EQ(locator.PurgeExpired(), 1u);
        EXPECT_EQ(locator.GetEntryCount(), 1u);
        EXPECT_EQ(locator.GetReplicaCount(), 1u);
        EXPECT_TRUE(locator.Unregister("key", 0, current));
    }
}

TEST_F(LocatorRequestTest, ExpiryKeepsLiveSuffixButExplicitRemovalCascades)
{
    UseRadixBackend();
    auto& locator = kvclient::GetServerLocatorCache();
    const uint64_t now = EpochNowMs();
    const ContentReplica live(0, now + 60'000, now);
    locator.Register("root", "", "", live);
    locator.Register("expired", "root", "root", ContentReplica(0, now - 1, now));
    const auto generation = locator.Register("child", "expired", "root", live);
    locator.Register("leaf", "child", "root", live);
    locator.Register("leaf", "child", "root", ContentReplica(1, now + 60'000, now));

    EXPECT_EQ(locator.PurgeExpired(), 1u);
    EXPECT_FALSE(locator.Lookup("expired"));
    const auto root = locator.Lookup("root");
    ASSERT_TRUE(root);
    EXPECT_TRUE(root->m_vChildren.empty());
    const std::vector<std::string> suffix{"child", "leaf"};
    EXPECT_EQ(locator.PrefixLookup("expired", suffix, now).matched_count, suffix.size());
    EXPECT_EQ(locator.GetEntryCount(), 3u);
    EXPECT_EQ(locator.GetReplicaCount(), 4u);

    EXPECT_TRUE(locator.Unregister("child", 0, generation));
    EXPECT_FALSE(locator.Lookup("leaf"));
    EXPECT_EQ(locator.GetEntryCount(), 1u);
    EXPECT_EQ(locator.GetReplicaCount(), 1u);
}

TEST_F(LocatorRequestTest, RegistrationAndConditionalRemovalHaveAnAtomicOrder)
{
    for (bool radix : {false, true})
    {
        SCOPED_TRACE(radix);
        if (radix) UseRadixBackend();
        else SetUp();
        auto& locator = kvclient::GetServerLocatorCache();
        const uint64_t now = EpochNowMs();
        for (int i = 0; i < 16; ++i)
        {
            const ContentReplica replica(1, now + 60'000, now, 100);
            const auto old = locator.Register("key", "", "", replica);
            std::promise<void> start;
            auto ready = start.get_future().share();
            auto registration = std::async(std::launch::async, [&] {
                ready.wait();
                return locator.Register("key", "", "", replica);
            });
            auto removal = std::async(std::launch::async, [&] {
                ready.wait();
                return locator.Unregister("key", 1, old);
            });
            start.set_value();
            const auto current = registration.get();
            removal.get();
            const auto entry = locator.Lookup("key");
            ASSERT_TRUE(entry);
            EXPECT_EQ(entry->m_vReplicas.front().m_nRegistrationGeneration, current);
        }
    }
}
