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
// Server-handler tests for locator RPCs. These exercise the request handlers over a
// capturing IConnection (no sockets) and verify both the serialized response and the resulting
// state in the server locator cache.
//
// Tests start with the default flat backend. Chain walks use FlatRadixIndex.
//---------------------------------------------------------------------------------------------------------------------
#include <gtest/gtest.h>

#include "LocatorRequest.h"
#include "ServerLocatorCache.h"
#include "FlatMapIndex.h"
#include "FlatRadixIndex.h"
#include "IConnection.h"
#include "Constants.h"
#include "cache.pb.h"
#include "MetricsStore.h"

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <vector>
#include <utility>
//---------------------------------------------------------------------------------------------------------------------
using namespace cache;

namespace
{

uint64_t EpochNowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// Minimal IConnection that captures everything written by the handler so the framed response can
// be decoded back into a protobuf message.
class CapturingConnection : public IConnection
{
  public:
    int Read(char*, int) override { return 0; }

    int Write(char* buffer, int size) override
    {
        m_written.append(buffer, static_cast<size_t>(size));
        return size;
    }

    int WriteFinal(char* buffer, int size) override
    {
        m_written.append(buffer, static_cast<size_t>(size));
        return size;
    }

    bool Sendfile(int, uint64_t, uint64_t) override { return true; }
    bool Recvfile(int, uint64_t) override { return true; }
    int GetId() override { return 4242; }

    // Decode the captured framed response (4-byte length prefix + serialized proto).
    template <typename TMessage>
    bool DecodeResponse(TMessage& message) const
    {
        if (m_written.size() < static_cast<size_t>(REQUEST_METADATA_SIZE))
        {
            return false;
        }
        return message.ParseFromArray(m_written.data() + REQUEST_METADATA_SIZE,
                                      static_cast<int>(m_written.size() - REQUEST_METADATA_SIZE));
    }

  private:
    std::string m_written;
};

LocatorContentReplica MakeReplica(uint32_t nNodeId, uint64_t nContentSize)
{
    const uint64_t nNowMs = EpochNowMs();
    LocatorContentReplica replica;
    replica.set_nodeid(nNodeId);
    replica.set_expiresat(nNowMs + 60'000);
    replica.set_lastrefreshed(nNowMs);
    replica.set_contentsize(nContentSize);
    return replica;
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

class LocatorRequestMetricsTest : public LocatorRequestTest
{
  protected:
    void SetUp() override
    {
        LocatorRequestTest::SetUp();
        auto& store = MetricsStore::s_instance;
        m_oldMissing = std::exchange(store.m_pLocatorUnregisterMissingGeneration, &m_missing);
        m_oldNotFound = std::exchange(store.m_pLocatorUnregisterNotFound, &m_notFound);
        m_oldEntries = std::exchange(store.m_pLocatorEntryCount, &m_entries);
        m_oldReplicas = std::exchange(store.m_pLocatorReplicaCount, &m_replicas);
    }

    void TearDown() override
    {
        auto& store = MetricsStore::s_instance;
        store.m_pLocatorUnregisterMissingGeneration = m_oldMissing;
        store.m_pLocatorUnregisterNotFound = m_oldNotFound;
        store.m_pLocatorEntryCount = m_oldEntries;
        store.m_pLocatorReplicaCount = m_oldReplicas;
    }

    prometheus::Counter m_missing, m_notFound;
    prometheus::Gauge m_entries, m_replicas;
    prometheus::Counter* m_oldMissing = nullptr;
    prometheus::Counter* m_oldNotFound = nullptr;
    prometheus::Gauge* m_oldEntries = nullptr;
    prometheus::Gauge* m_oldReplicas = nullptr;
};

TEST_F(LocatorRequestTest, LookupOmitsExpiredReplicasBeforeCleanup)
{
    LocatorLookupRequest request;
    request.set_key("key");
    request.set_requestid("lookup-expiry");
    RegisterBlock("key", "", "", 1, 100, EpochNowMs() - 1);

    CapturingConnection missing;
    ASSERT_TRUE(HandleLocatorLookup(missing, request));
    LocatorLookupResponse response;
    ASSERT_TRUE(missing.DecodeResponse(response));
    EXPECT_EQ(response.requestid(), request.requestid());
    EXPECT_EQ(response.result(), LocatorLookupResponse::NOT_FOUND);
    EXPECT_EQ(response.replicas_size(), 0);

    RegisterBlock("key", "", "", 2, 100);
    CapturingConnection found;
    ASSERT_TRUE(HandleLocatorLookup(found, request));
    ASSERT_TRUE(found.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorLookupResponse::SUCCESS);
    ASSERT_EQ(response.replicas_size(), 1);
    EXPECT_EQ(response.replicas(0).nodeid(), 2u);
}

TEST_F(LocatorRequestTest, EveryHandlerEchoesTheRequestId)
{
    UseRadixBackend();
    for (const std::string id : {"request-1", "request-2", ""})
    {
        SCOPED_TRACE(id);
        const std::string key = "correlation-" + id;
        LocatorRegisterRequest reg;
        reg.set_requestid(id);
        reg.set_key(key);
        *reg.mutable_replica() = MakeReplica(1, 100);
        CapturingConnection registerConn;
        ASSERT_TRUE(HandleLocatorRegister(registerConn, reg));
        LocatorRegisterResponse registered;
        ASSERT_TRUE(registerConn.DecodeResponse(registered));
        EXPECT_EQ(registered.requestid(), id);
        EXPECT_EQ(registered.result(), LocatorRegisterResponse::SUCCESS);

        LocatorRegisterChainRequest chain;
        chain.set_requestid(id);
        CapturingConnection chainConn;
        ASSERT_TRUE(HandleLocatorRegisterChain(chainConn, chain));
        LocatorRegisterChainResponse chained;
        ASSERT_TRUE(chainConn.DecodeResponse(chained));
        EXPECT_EQ(chained.requestid(), id);
        EXPECT_EQ(chained.result(), LocatorRegisterChainResponse::SUCCESS);

        for (bool present : {true, false})
        {
            SCOPED_TRACE(present);
            const std::string lookupKey = present ? key : key + "-missing";
            LocatorLookupRequest lookup;
            lookup.set_requestid(id);
            lookup.set_key(lookupKey);
            CapturingConnection lookupConn;
            ASSERT_TRUE(HandleLocatorLookup(lookupConn, lookup));
            LocatorLookupResponse found;
            ASSERT_TRUE(lookupConn.DecodeResponse(found));
            EXPECT_EQ(found.requestid(), id);
            EXPECT_EQ(found.result(), present ? LocatorLookupResponse::SUCCESS
                                             : LocatorLookupResponse::NOT_FOUND);

            LocatorPrefixLookupRequest prefix;
            prefix.set_requestid(id);
            prefix.add_keys(lookupKey);
            CapturingConnection prefixConn;
            ASSERT_TRUE(HandleLocatorPrefixLookup(prefixConn, prefix));
            LocatorPrefixLookupResponse matched;
            ASSERT_TRUE(prefixConn.DecodeResponse(matched));
            EXPECT_EQ(matched.requestid(), id);
            EXPECT_EQ(matched.matched_count(), present ? 1u : 0u);

            LocatorRefreshRequest refresh;
            refresh.set_requestid(id);
            refresh.set_key(lookupKey);
            refresh.set_nodeid(1);
            refresh.set_newexpiresat(EpochNowMs() + 120'000);
            CapturingConnection refreshConn;
            ASSERT_TRUE(HandleLocatorRefresh(refreshConn, refresh));
            LocatorRefreshResponse refreshed;
            ASSERT_TRUE(refreshConn.DecodeResponse(refreshed));
            EXPECT_EQ(refreshed.requestid(), id);
            EXPECT_EQ(refreshed.result(), present ? LocatorRefreshResponse::SUCCESS
                                                 : LocatorRefreshResponse::NOT_FOUND);

            LocatorUnregisterRequest unregister;
            unregister.set_requestid(id);
            unregister.set_key(lookupKey);
            unregister.set_nodeid(1);
            unregister.set_expectedregistrationgeneration(registered.registrationgeneration());
            CapturingConnection unregisterConn;
            ASSERT_TRUE(HandleLocatorUnregister(unregisterConn, unregister));
            LocatorUnregisterResponse removed;
            ASSERT_TRUE(unregisterConn.DecodeResponse(removed));
            EXPECT_EQ(removed.requestid(), id);
            EXPECT_EQ(removed.result(), present ? LocatorUnregisterResponse::SUCCESS
                                               : LocatorUnregisterResponse::NOT_FOUND);
        }
    }
}

//---------------------------------------------------------------------------------------------------------------------
// Single registration forwards the new parentHash/rootHash fields into the locator entry.
TEST_F(LocatorRequestTest, RegisterForwardsParentAndRoot)
{
    const std::string strKey = "b:0000000000000101";
    const std::string strParent = "b:0000000000000100";
    const std::string strRoot = "b:0000000000000100";

    LocatorRegisterRequest request;
    request.set_key(strKey);
    request.set_requestid("req-reg-1");
    request.set_parenthash(strParent);
    request.set_roothash(strRoot);
    *request.mutable_replica() = MakeReplica(/*nNodeId=*/7, /*nContentSize=*/1024);

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorRegister(conn, request));

    LocatorRegisterResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorRegisterResponse::SUCCESS);

    auto entry = kvclient::GetServerLocatorCache().Lookup(strKey);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->m_strParentKey, strParent);
    EXPECT_EQ(entry->m_strRootKey, strRoot);
    ASSERT_EQ(entry->m_vReplicas.size(), 1u);
    EXPECT_EQ(entry->m_vReplicas[0].m_nNodeId, 7u);
    EXPECT_EQ(entry->m_vReplicas[0].m_nContentSize, 1024u);
    EXPECT_NE(response.registrationgeneration(), 0u);
    EXPECT_EQ(entry->m_vReplicas[0].m_nRegistrationGeneration, response.registrationgeneration());

    LocatorLookupRequest lookup;
    lookup.set_key(strKey);
    CapturingConnection lookupConn;
    ASSERT_TRUE(HandleLocatorLookup(lookupConn, lookup));
    LocatorLookupResponse found;
    ASSERT_TRUE(lookupConn.DecodeResponse(found));
    ASSERT_EQ(found.replicas_size(), 1);
    EXPECT_EQ(found.replicas(0).registrationgeneration(), response.registrationgeneration());
}

//---------------------------------------------------------------------------------------------------------------------
// The batch chain-registration handler registers every block of the chain in a single RPC, and
// records each block's place in the prefix tree.
TEST_F(LocatorRequestTest, RegisterChainPopulatesEveryBlock)
{
    const std::string strRoot = "b:0000000000000200";
    const std::string strMid = "b:0000000000000201";
    const std::string strLeaf = "b:0000000000000202";

    LocatorRegisterChainRequest request;
    request.set_requestid("req-chain-1");

    struct Spec
    {
        std::string strKey;
        std::string strParent;
        std::string strRoot;
        uint32_t nNodeId;
        uint64_t nContentSize;
    };
    const std::vector<Spec> specs = {
        {strRoot, "", "", 1, 100},
        {strMid, strRoot, strRoot, 2, 200},
        {strLeaf, strMid, strRoot, 3, 300},
    };

    for (const auto& spec : specs)
    {
        auto* entry = request.add_entries();
        entry->set_key(spec.strKey);
        entry->set_parenthash(spec.strParent);
        entry->set_roothash(spec.strRoot);
        *entry->mutable_replica() = MakeReplica(spec.nNodeId, spec.nContentSize);
    }

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorRegisterChain(conn, request));

    LocatorRegisterChainResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorRegisterChainResponse::SUCCESS);

    for (const auto& spec : specs)
    {
        auto entry = kvclient::GetServerLocatorCache().Lookup(spec.strKey);
        ASSERT_TRUE(entry.has_value()) << "missing key " << spec.strKey;
        EXPECT_EQ(entry->m_strParentKey, spec.strParent);
        EXPECT_EQ(entry->m_strRootKey, spec.strRoot);
        ASSERT_EQ(entry->m_vReplicas.size(), 1u);
        EXPECT_EQ(entry->m_vReplicas[0].m_nNodeId, spec.nNodeId);
        EXPECT_EQ(entry->m_vReplicas[0].m_nContentSize, spec.nContentSize);
    }
}

//---------------------------------------------------------------------------------------------------------------------
// An empty chain is a well-formed no-op that still returns SUCCESS.
TEST_F(LocatorRequestTest, RegisterChainEmptyIsSuccess)
{
    LocatorRegisterChainRequest request;
    request.set_requestid("req-chain-empty");

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorRegisterChain(conn, request));

    LocatorRegisterChainResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorRegisterChainResponse::SUCCESS);
}

//---------------------------------------------------------------------------------------------------------------------
// Prefix-lookup handler tests. These run against a FlatRadixIndex backend, which supports the
// chain walk (the default flat backend does not).
//---------------------------------------------------------------------------------------------------------------------

// Register a full chain via the batch handler, then resolve it via the prefix-lookup handler:
// every block matches and the per-entry node_ids/content_sizes line up in chain order.
TEST_F(LocatorRequestTest, RegisterChainThenPrefixLookupReturnsWholeChain)
{
    UseRadixBackend();

    const std::string strRoot = "b:0000000000000300";
    const std::string strMid = "b:0000000000000301";
    const std::string strLeaf = "b:0000000000000302";

    LocatorRegisterChainRequest registerRequest;
    registerRequest.set_requestid("req-chain-2");
    struct Spec { std::string strKey, strParent, strRoot; uint32_t nNodeId; uint64_t nContentSize; };
    const std::vector<Spec> specs = {
        {strRoot, "", "", 1, 100},
        {strMid, strRoot, strRoot, 2, 200},
        {strLeaf, strMid, strRoot, 3, 300},
    };
    for (const auto& spec : specs)
    {
        auto* entry = registerRequest.add_entries();
        entry->set_key(spec.strKey);
        entry->set_parenthash(spec.strParent);
        entry->set_roothash(spec.strRoot);
        *entry->mutable_replica() = MakeReplica(spec.nNodeId, spec.nContentSize);
    }

    CapturingConnection registerConn;
    ASSERT_TRUE(HandleLocatorRegisterChain(registerConn, registerRequest));
    LocatorRegisterChainResponse registered;
    ASSERT_TRUE(registerConn.DecodeResponse(registered));
    ASSERT_EQ(registered.registrationgenerations_size(), 3);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-full");
    lookupRequest.add_keys(strRoot);
    lookupRequest.add_keys(strMid);
    lookupRequest.add_keys(strLeaf);
    // Chain roots at the caller, so the parent of the first block is empty.
    lookupRequest.set_baseparenthash("");

    CapturingConnection lookupConn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(lookupConn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(lookupConn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    ASSERT_EQ(response.matched_count(), 3u);
    ASSERT_EQ(response.matched_size(), 3);
    EXPECT_EQ(response.matched(0).node_replica().node_id(), 1u);
    EXPECT_EQ(response.matched(1).node_replica().node_id(), 2u);
    EXPECT_EQ(response.matched(2).node_replica().node_id(), 3u);
    EXPECT_EQ(response.matched(0).content_size(), 100u);
    EXPECT_EQ(response.matched(1).content_size(), 200u);
    EXPECT_EQ(response.matched(2).content_size(), 300u);
    for (int i = 0; i < response.matched_size(); ++i)
    {
        EXPECT_NE(registered.registrationgenerations(i), 0u);
        EXPECT_EQ(response.matched(i).node_replica().registrationgeneration(), registered.registrationgenerations(i));
    }
}

TEST_F(LocatorRequestMetricsTest, ConditionalUnregisterPreservesNewRegistrationsAndOtherReplicas)
{
    for (bool radix : {false, true})
    {
        SCOPED_TRACE(radix);
        if (radix)
            UseRadixBackend();
        else
            LocatorRequestTest::SetUp();
        const auto missingBefore = m_missing.Value();
        const auto notFoundBefore = m_notFound.Value();
        auto& locator = kvclient::GetServerLocatorCache();
        LocatorRegisterRequest reg;
        reg.set_key("root");
        *reg.mutable_replica() = MakeReplica(1, 100);
        const auto registerReplica = [&] {
            CapturingConnection conn;
            EXPECT_TRUE(HandleLocatorRegister(conn, reg));
            LocatorRegisterResponse response;
            EXPECT_TRUE(conn.DecodeResponse(response));
            EXPECT_EQ(response.result(), LocatorRegisterResponse::SUCCESS);
            return response.registrationgeneration();
        };
        const auto first = registerReplica();
        reg.mutable_replica()->set_registrationgeneration(first); // Caller cannot retain an old identity.
        const auto second = registerReplica();
        ASSERT_NE(first, second);
        EXPECT_EQ(m_entries.Value(), 1);
        EXPECT_EQ(m_replicas.Value(), 1);
        RegisterBlock("child", "root", "root", 2, 200);

        LocatorUnregisterRequest request;
        request.set_key("root");
        request.set_nodeid(1);
        request.set_requestid("conditional-remove");
        const auto remove = [&](uint64_t generation) {
            request.set_expectedregistrationgeneration(generation);
            CapturingConnection conn;
            EXPECT_TRUE(HandleLocatorUnregister(conn, request));
            LocatorUnregisterResponse response;
            EXPECT_TRUE(conn.DecodeResponse(response));
            EXPECT_EQ(response.requestid(), request.requestid());
            return response.result();
        };
        EXPECT_EQ(remove(0), LocatorUnregisterResponse::INVALID_ARGUMENT);
        EXPECT_EQ(remove(first), LocatorUnregisterResponse::NOT_FOUND);
        EXPECT_EQ(m_missing.Value(), missingBefore + 1);
        EXPECT_EQ(m_notFound.Value(), notFoundBefore + 1);
        ASSERT_TRUE(locator.Lookup("root"));
        EXPECT_TRUE(locator.Lookup("child")); // No cascade on a stale request.

        const uint64_t now = EpochNowMs();
        ASSERT_TRUE(locator.Refresh("root", 1, now + 120'000));
        EXPECT_EQ(locator.Lookup("root")->m_vReplicas[0].m_nRegistrationGeneration, second);
        locator.Register("root", ContentReplica(3, now + 60'000, now, 100));
        locator.Register("root", ContentReplica::MakeBlobReplica(now + 60'000, now, 100));
        EXPECT_EQ(remove(second), LocatorUnregisterResponse::SUCCESS);
        EXPECT_EQ(m_entries.Value(), 2);
        EXPECT_EQ(m_replicas.Value(), 3);
        EXPECT_EQ(remove(second), LocatorUnregisterResponse::NOT_FOUND); // Idempotent retry.
        ASSERT_TRUE(locator.Lookup("root"));
        EXPECT_EQ(locator.Lookup("root")->m_vReplicas.size(), 2u);
        EXPECT_TRUE(locator.Lookup("child"));

        // A matched last-replica removal still uses the existing index's deletion semantics.
        const auto oldChild = locator.Lookup("child")->m_vReplicas.front().m_nRegistrationGeneration;
        request.set_key("child");
        request.set_nodeid(2);
        EXPECT_EQ(remove(oldChild), LocatorUnregisterResponse::SUCCESS);
        RegisterBlock("child", "root", "root", 2, 200);
        EXPECT_EQ(remove(oldChild), LocatorUnregisterResponse::NOT_FOUND);
        EXPECT_TRUE(locator.Lookup("child"));
        EXPECT_EQ(m_notFound.Value(), notFoundBefore + 3);
    }
}

TEST_F(LocatorRequestMetricsTest, RejectedChainKeepsAppliedPrefixAndUpdatesGauges)
{
    UseRadixBackend();
    RegisterBlock("conflict", "", "", 1, 100);
    LocatorRegisterChainRequest request;
    request.set_requestid("partly-applied");
    const std::vector<std::string> keys{"first", "conflict", "after"};
    for (size_t i = 0; i < keys.size(); ++i)
    {
        auto* entry = request.add_entries();
        entry->set_key(keys[i]);
        if (i > 0)
        {
            entry->set_parenthash(keys[i - 1]);
            entry->set_roothash(keys[0]);
        }
        *entry->mutable_replica() = MakeReplica(1, 100);
    }
    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorRegisterChain(conn, request));
    LocatorRegisterChainResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorRegisterChainResponse::CONFLICT);
    EXPECT_EQ(response.requestid(), request.requestid());
    EXPECT_EQ(response.registrationgenerations_size(), 0);
    auto& locator = kvclient::GetServerLocatorCache();
    EXPECT_TRUE(locator.Lookup("first"));
    EXPECT_FALSE(locator.Lookup("after"));
    const auto conflict = locator.Lookup("conflict");
    ASSERT_TRUE(conflict);
    EXPECT_TRUE(conflict->m_strParentKey.empty());
    EXPECT_TRUE(conflict->m_strRootKey.empty());
    EXPECT_EQ(m_entries.Value(), 2);
    EXPECT_EQ(m_replicas.Value(), 2);
}

TEST_F(LocatorRequestTest, ConflictingPerKeyRegistrationPreservesExistingEntry)
{
    UseRadixBackend();
    RegisterBlock("key", "parent", "root", 1, 100);
    auto& locator = kvclient::GetServerLocatorCache();
    const auto original = locator.Lookup("key");
    ASSERT_TRUE(original);
    LocatorRegisterRequest request;
    request.set_key("key");
    request.set_requestid("conflicting-register");
    request.set_parenthash("different-parent");
    request.set_roothash("root");
    *request.mutable_replica() = MakeReplica(2, 200);
    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorRegister(conn, request));
    LocatorRegisterResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorRegisterResponse::CONFLICT);
    EXPECT_EQ(response.requestid(), request.requestid());
    EXPECT_EQ(response.registrationgeneration(), 0u);
    const auto current = locator.Lookup("key");
    ASSERT_TRUE(current);
    EXPECT_EQ(current->m_strParentKey, "parent");
    ASSERT_EQ(current->m_vReplicas.size(), 1u);
    EXPECT_EQ(current->m_vReplicas.front().m_nRegistrationGeneration,
              original->m_vReplicas.front().m_nRegistrationGeneration);
}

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

//---------------------------------------------------------------------------------------------------------------------
TEST_F(LocatorRequestTest, DefaultBackendReturnsPrefixMissEvenForRegisteredKey)
{
    kvclient::InitServerLocatorCache("", 0, 1);
    RegisterBlock("root", "", "", 0, 4096);
    LocatorPrefixLookupRequest request;
    request.set_requestid("flat-prefix");
    request.add_keys("root");

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, request));
    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.requestid(), request.requestid());
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    EXPECT_EQ(response.matched_count(), 0u);
    EXPECT_EQ(response.matched_size(), 0);
}

//---------------------------------------------------------------------------------------------------------------------
// Only the registered prefix matches; the walk stops at the first absent block.
TEST_F(LocatorRequestTest, PrefixLookupPartialMatchStopsAtGap)
{
    UseRadixBackend();

    const std::string strRoot = "b:0000000000000400";
    const std::string strMid = "b:0000000000000401";
    const std::string strLeaf = "b:0000000000000402"; // intentionally NOT registered

    RegisterBlock(strRoot, "", "", /*nNodeId=*/1, /*nContentSize=*/100);
    RegisterBlock(strMid, strRoot, strRoot, /*nNodeId=*/2, /*nContentSize=*/200);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-partial");
    lookupRequest.add_keys(strRoot);
    lookupRequest.add_keys(strMid);
    lookupRequest.add_keys(strLeaf);
    lookupRequest.set_baseparenthash("");

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    ASSERT_EQ(response.matched_count(), 2u);
    ASSERT_EQ(response.matched_size(), 2);
    EXPECT_EQ(response.matched(1).node_replica().node_id(), 2u);
    EXPECT_EQ(response.matched(1).content_size(), 200u);
}

//---------------------------------------------------------------------------------------------------------------------
// No block of the chain is registered: nothing matches.
TEST_F(LocatorRequestTest, PrefixLookupTotalMiss)
{
    UseRadixBackend();

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-miss");
    lookupRequest.add_keys("b:0000000000000500");
    lookupRequest.add_keys("b:0000000000000501");
    lookupRequest.set_baseparenthash("");

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    EXPECT_EQ(response.matched_count(), 0u);
    EXPECT_EQ(response.matched_size(), 0);
}

//---------------------------------------------------------------------------------------------------------------------
// The base parent hash is honored: a chain whose first block descends from an unlisted root
// still matches when baseParentHash names that root.
TEST_F(LocatorRequestTest, PrefixLookupHonorsBaseParentHash)
{
    UseRadixBackend();

    const std::string strRoot = "b:0000000000000600"; // parent only; not part of the query keys
    const std::string strMid = "b:0000000000000601";
    const std::string strLeaf = "b:0000000000000602";

    RegisterBlock(strMid, strRoot, strRoot, /*nNodeId=*/2, /*nContentSize=*/200);
    RegisterBlock(strLeaf, strMid, strRoot, /*nNodeId=*/3, /*nContentSize=*/300);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-baseparent");
    lookupRequest.add_keys(strMid);
    lookupRequest.add_keys(strLeaf);
    lookupRequest.set_baseparenthash(strRoot);

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    EXPECT_EQ(response.matched_count(), 2u);

    // A wrong base parent breaks the chain at the very first block.
    LocatorPrefixLookupRequest wrongBase;
    wrongBase.set_requestid("req-prefix-wrongbase");
    wrongBase.add_keys(strMid);
    wrongBase.add_keys(strLeaf);
    wrongBase.set_baseparenthash("b:000000000000dead");

    CapturingConnection wrongConn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(wrongConn, wrongBase));

    LocatorPrefixLookupResponse wrongResponse;
    ASSERT_TRUE(wrongConn.DecodeResponse(wrongResponse));
    EXPECT_EQ(wrongResponse.matched_count(), 0u);
}

//---------------------------------------------------------------------------------------------------------------------
// Per matched entry, the response reports the best non-expired replica (skipping expired ones).
TEST_F(LocatorRequestTest, PrefixLookupReportsBestNonExpiredReplica)
{
    UseRadixBackend();

    const std::string strKey = "b:0000000000000700";

    // A recently expired UNIX timestamp is still much larger than a typical steady-clock value,
    // so this specifically verifies that the handler compares expiry using the UNIX epoch.
    RegisterBlock(strKey, "", "", /*nNodeId=*/9, /*nContentSize=*/111,
                  /*nExpiresAt=*/EpochNowMs() - 60'000);
    RegisterBlock(strKey, "", "", /*nNodeId=*/8, /*nContentSize=*/222);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-replica");
    lookupRequest.add_keys(strKey);
    lookupRequest.set_baseparenthash("");

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    ASSERT_EQ(response.matched_count(), 1u);
    ASSERT_EQ(response.matched_size(), 1);
    EXPECT_EQ(response.matched(0).node_replica().node_id(), 8u);
    EXPECT_EQ(response.matched(0).content_size(), 222u);
}

//---------------------------------------------------------------------------------------------------------------------
// Mid-chain resolution: with a full chain A-B-C-D-E registered, a lookup rooted at an interior
// block (baseParent = C) matches the requested suffix D, E.
TEST_F(LocatorRequestTest, PrefixLookupMidChainMatchesSuffix)
{
    UseRadixBackend();

    const std::string strA = "b:0000000000000800";
    const std::string strB = "b:0000000000000801";
    const std::string strC = "b:0000000000000802";
    const std::string strD = "b:0000000000000803";
    const std::string strE = "b:0000000000000804";

    RegisterBlock(strA, "", "", /*nNodeId=*/1, /*nContentSize=*/100);
    RegisterBlock(strB, strA, strA, /*nNodeId=*/2, /*nContentSize=*/200);
    RegisterBlock(strC, strB, strA, /*nNodeId=*/3, /*nContentSize=*/300);
    RegisterBlock(strD, strC, strA, /*nNodeId=*/4, /*nContentSize=*/400);
    RegisterBlock(strE, strD, strA, /*nNodeId=*/5, /*nContentSize=*/500);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-midchain");
    lookupRequest.add_keys(strD);
    lookupRequest.add_keys(strE);
    lookupRequest.set_baseparenthash(strC);

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    ASSERT_EQ(response.matched_count(), 2u);
    ASSERT_EQ(response.matched_size(), 2);
    EXPECT_EQ(response.matched(0).node_replica().node_id(), 4u);
    EXPECT_EQ(response.matched(1).node_replica().node_id(), 5u);
    EXPECT_EQ(response.matched(0).content_size(), 400u);
    EXPECT_EQ(response.matched(1).content_size(), 500u);
}

//---------------------------------------------------------------------------------------------------------------------
// Mid-chain resolution stops at the first unregistered block: with A-B-C-D-E registered, a lookup
// (baseParent = C) for [D, F] matches only D because F is not part of the chain.
TEST_F(LocatorRequestTest, PrefixLookupMidChainStopsAtUnregisteredBlock)
{
    UseRadixBackend();

    const std::string strA = "b:0000000000000810";
    const std::string strB = "b:0000000000000811";
    const std::string strC = "b:0000000000000812";
    const std::string strD = "b:0000000000000813";
    const std::string strE = "b:0000000000000814";
    const std::string strF = "b:0000000000000815"; // intentionally NOT registered

    RegisterBlock(strA, "", "", /*nNodeId=*/1, /*nContentSize=*/100);
    RegisterBlock(strB, strA, strA, /*nNodeId=*/2, /*nContentSize=*/200);
    RegisterBlock(strC, strB, strA, /*nNodeId=*/3, /*nContentSize=*/300);
    RegisterBlock(strD, strC, strA, /*nNodeId=*/4, /*nContentSize=*/400);
    RegisterBlock(strE, strD, strA, /*nNodeId=*/5, /*nContentSize=*/500);

    LocatorPrefixLookupRequest lookupRequest;
    lookupRequest.set_requestid("req-prefix-midchain-gap");
    lookupRequest.add_keys(strD);
    lookupRequest.add_keys(strF);
    lookupRequest.set_baseparenthash(strC);

    CapturingConnection conn;
    ASSERT_TRUE(HandleLocatorPrefixLookup(conn, lookupRequest));

    LocatorPrefixLookupResponse response;
    ASSERT_TRUE(conn.DecodeResponse(response));
    EXPECT_EQ(response.result(), LocatorPrefixLookupResponse::SUCCESS);
    ASSERT_EQ(response.matched_count(), 1u);
    ASSERT_EQ(response.matched_size(), 1);
    EXPECT_EQ(response.matched(0).node_replica().node_id(), 4u);
    EXPECT_EQ(response.matched(0).content_size(), 400u);
}
