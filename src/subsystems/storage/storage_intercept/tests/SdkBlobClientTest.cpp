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

// Network-free unit tests for SdkBlobClient helpers and HTTP pipeline behavior.
//---------------------------------------------------------------------------------------------------------------------
#include "gtest/gtest.h"
#include <azure/core/base64.hpp>
#include <chrono>
#include <set>
#include <string>
#include <vector>

#include "SdkBlobClient.h"
#include "ScriptedBlobTransport.h"
#include "RemoteClientException.h"
#include "DirectoryEntry.h"
#include "FileAttributes.h"
#include "StorageInterceptConfig.h"
#include "StorageInterceptConstants.h"
#include "TestBase.h"
//---------------------------------------------------------------------------------------------------------------------
namespace
{
class TestBlobCredential final : public Azure::Core::Credentials::TokenCredential
{
public:
    TestBlobCredential() : TokenCredential("TestBlobCredential") {}

    Azure::Core::Credentials::AccessToken GetToken(
        const Azure::Core::Credentials::TokenRequestContext&, const Azure::Core::Context&) const override
    {
        Azure::Core::Credentials::AccessToken token;
        token.Token = "test-token";
        token.ExpiresOn = Azure::DateTime(std::chrono::system_clock::now() + std::chrono::hours(24));
        return token;
    }
};

using Azure::Core::Http::HttpStatusCode;

ScriptedBlobTransport::Reply AuthorizationDenied()
{
    return {HttpStatusCode::Forbidden, "AuthorizationPermissionMismatch", ""};
}
}
//---------------------------------------------------------------------------------------------------------------------
// Friend of SdkBlobClient (see the header). Friendship isn't inherited, so TEST_F bodies reach the
// privates through these accessors, which are members of this fixture.
class SdkBlobClientTest : public TestBase
{
    protected:
        static std::string CallGetUrlSafeBase64(const std::string& uuid, off64_t blockId)
        {
            return SdkBlobClient::GetUrlSafeBase64(uuid, blockId);
        }
        static bool CallIsChecksumMismatch(const std::string& message)
        {
            return SdkBlobClient::IsChecksumMismatch(message);
        }
        static std::string CallGetContainerName(const SdkBlobClient& client, const std::string& path)
        {
            return client.GetContainerName(path);
        }
        static std::string CallGetBlobName(const SdkBlobClient& client, const std::string& path)
        {
            return client.GetBlobName(path);
        }
        static Azure::Storage::Blobs::StageBlockOptions CallMakeStageBlockOptions(const SdkBlobClient& client)
        {
            return client.MakeStageBlockOptions();
        }
        static Azure::Storage::Blobs::BlobClientOptions CallMakeClientOptions(const SdkBlobClient& client)
        {
            return client.MakeClientOptions();
        }
        static bool CallHasRefreshableCredential(const SdkBlobClient& client)
        {
            return client.m_bRefreshableCredential;
        }
        static size_t AuthorizationPolicyCount(const SdkBlobClient& client)
        {
            return client.MakeClientOptions().PerOperationPolicies.size();
        }

        static void InstallTransport(SdkBlobClient& client, const std::shared_ptr<ScriptedBlobTransport>& transport)
        {
            auto options = client.MakeClientOptions();
            options.Transport.Transport = transport;
            client.m_mapServiceClients[""] = std::make_shared<Azure::Storage::Blobs::BlobServiceClient>(
                "https://myacct.blob.core.windows.net", std::make_shared<TestBlobCredential>(), options);
        }

        void ConfigureIdentity()
        {
            ConfigureStaticAccount();
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
            OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryMaxAttempts, "1");
            OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryBaseDelaySeconds, "0");
            OverrideConfig(StorageInterceptConstants::ConfigNameRemoteBlobChecksumEnabled, "false");
        }

        // Static-account mount with a fake token; SdkBlobClient construction is network-free.
        void ConfigureStaticAccount()
        {
            OverrideConfig(StorageInterceptConstants::ConfigNameRemoteType,
                StorageInterceptConstants::ConfigValRemoteTypeBlob);
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicAccount, "false");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicContainer, "false");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobStorageAccName, "myacct");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobStorageEndpointUrl,
                "https://myacct.blob.core.windows.net");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobContainerName, "mycontainer");
            OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "fake-access-token");
        }
};
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_DisabledForZeroOrOneAttempt)
{
    ConfigureIdentity();
    for (const std::string limit : {"0", "1"})
    {
        OverrideConfig(StorageInterceptConstants::ConfigNameBlobAuthorizationRetryMaxAttempts, limit);
        SdkBlobClient client("");
        EXPECT_EQ(AuthorizationPolicyCount(client), 0u);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_CoversFetchedIdentityModesAndDynamicAccounts)
{
    ConfigureIdentity();
    for (bool dynamic : {false, true})
    {
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicAccount, dynamic ? "true" : "false");
        SdkBlobClient sdkIdentity("");
        EXPECT_EQ(AuthorizationPolicyCount(sdkIdentity), 1u);

        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "false");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobMSIEndpoint, "http://mock-msi");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobMSISecret, "mock-secret");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobIdentityClientId, "mock-client");
        SdkBlobClient msiIdentity("");
        EXPECT_EQ(AuthorizationPolicyCount(msiIdentity), 1u);

        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobMSIEndpoint, "");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobMSISecret, "");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobFederatedTokenFile, "mock-token-file");
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobTenantId, "mock-tenant");
        SdkBlobClient workloadIdentity("");
        EXPECT_EQ(AuthorizationPolicyCount(workloadIdentity), 1u);
        OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_ExhaustsOnceForEveryOperation)
{
    ConfigureIdentity();
    const std::vector<std::function<void(SdkBlobClient&)>> operations = {
        [](SdkBlobClient& client) { char buffer[4]; client.ReadChunkSync("blob", buffer, sizeof(buffer), 0); },
        [](SdkBlobClient& client) { std::vector<DirectoryEntry> entries; client.ReadDirectory("dir", "", entries); },
        [](SdkBlobClient& client) { FileAttributes attr; client.GetProperties("blob", attr); },
        [](SdkBlobClient& client) {
            client.PrepareBlocksForUpload("blob", 1);
            client.StageBlocksForUpload("blob", "data", 4, 0);
        },
        [](SdkBlobClient& client) {
            client.PrepareBlocksForUpload("blob", 1);
            client.CommitBlocksForUpload("blob", "version");
        }};

    for (size_t operation = 0; operation < operations.size(); ++operation)
    {
        SCOPED_TRACE(operation);
        SdkBlobClient client("");
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>(9, AuthorizationDenied()));
        InstallTransport(client, transport);

        EXPECT_THROW(operations[operation](client), RemoteClientException);
        EXPECT_EQ(transport->sendCount, 3u);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_CoversContainerListing)
{
    ConfigureIdentity();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicContainer, "true");
    SdkBlobClient client("");
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{AuthorizationDenied(),
            {HttpStatusCode::Ok, "", "<EnumerationResults><Containers/><NextMarker/></EnumerationResults>"}});
    InstallTransport(client, transport);
    std::vector<DirectoryEntry> entries;

    EXPECT_EQ(client.ReadDirectory("", "", entries), "");
    EXPECT_TRUE(entries.empty());
    EXPECT_EQ(transport->sendCount, 2u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_ReadRecoversAndPreservesEof)
{
    ConfigureIdentity();
    for (const auto status : {HttpStatusCode::PartialContent, HttpStatusCode::RangeNotSatisfiable})
    {
        SdkBlobClient client("");
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>{AuthorizationDenied(),
                {status, "", status == HttpStatusCode::PartialContent ? "data" : ""}});
        InstallTransport(client, transport);
        char buffer[4] = {};
        ssize_t count = -1;
        testing::internal::CaptureStderr();
        EXPECT_NO_THROW(count = client.ReadChunkSync("blob", buffer, sizeof(buffer), 0));
        const auto errors = testing::internal::GetCapturedStderr();

        EXPECT_EQ(errors.find("AuthorizationPermissionMismatch"), std::string::npos) << errors;
        EXPECT_EQ(count, status == HttpStatusCode::PartialContent ? 4 : 0);
        if (count == 4)
        {
            EXPECT_EQ(std::string(buffer, sizeof(buffer)), "data");
        }
        EXPECT_EQ(transport->sendCount, 2u);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_StageReplaysBodyWithAndWithoutChecksum)
{
    ConfigureIdentity();
    for (bool checksum : {false, true})
    {
        OverrideConfig(StorageInterceptConstants::ConfigNameRemoteBlobUploadChecksumEnabled, checksum ? "true" : "false");
        SdkBlobClient client("");
        auto transport = std::make_shared<ScriptedBlobTransport>(
            std::vector<ScriptedBlobTransport::Reply>{AuthorizationDenied(), AuthorizationDenied(),
                {HttpStatusCode::Created, "", ""}});
        InstallTransport(client, transport);
        client.PrepareBlocksForUpload("blob", 1);

        EXPECT_EQ(client.StageBlocksForUpload("blob", "data", 4, 0), 0);
        ASSERT_EQ(transport->bodies.size(), 3u);
        EXPECT_FALSE(transport->bodies[0].empty());
        EXPECT_EQ(transport->bodies[0], transport->bodies[1]);
        EXPECT_EQ(transport->bodies[0], transport->bodies[2]);
        EXPECT_EQ(transport->urls[0], transport->urls[2]);
        if (!checksum)
        {
            EXPECT_EQ(transport->bodies[0], "data");
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_CommitReplaysBlockListAndMetadata)
{
    ConfigureIdentity();
    SdkBlobClient client("");
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{AuthorizationDenied(), {HttpStatusCode::Created, "", ""}});
    InstallTransport(client, transport);
    client.PrepareBlocksForUpload("blob", 1);

    EXPECT_EQ(client.CommitBlocksForUpload("blob", "version"), 0);
    ASSERT_EQ(transport->bodies.size(), 2u);
    EXPECT_NE(transport->bodies[0].find("<Latest>"), std::string::npos);
    EXPECT_EQ(transport->bodies[0], transport->bodies[1]);
    EXPECT_EQ(transport->headers[0].at("x-ms-meta-dacsfileversion"), "version");
    EXPECT_EQ(transport->headers[1].at("x-ms-meta-dacsfileversion"), "version");
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, AuthorizationPolicy_StatRecoversAcrossListingPages)
{
    ConfigureIdentity();
    SdkBlobClient client("");
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{AuthorizationDenied(),
            {HttpStatusCode::Ok, "", "<EnumerationResults><Blobs/><NextMarker>next</NextMarker></EnumerationResults>"},
            AuthorizationDenied(),
            {HttpStatusCode::Ok, "",
                "<EnumerationResults><Blobs><Blob><Name>blob</Name><Properties>"
                "<Last-Modified>Wed, 21 Oct 2015 07:28:00 GMT</Last-Modified>"
                "<Etag>&quot;test-etag&quot;</Etag><Content-Length>4</Content-Length>"
                "<BlobType>BlockBlob</BlobType></Properties>"
                "<Metadata><dacsfileversion>version</dacsfileversion></Metadata>"
                "</Blob></Blobs><NextMarker/></EnumerationResults>"}});
    InstallTransport(client, transport);
    FileAttributes attr;

    EXPECT_EQ(client.GetProperties("blob", attr), 0);
    EXPECT_FALSE(attr.isDir);
    EXPECT_EQ(attr.size, 4u);
    EXPECT_EQ(attr.version, "version");
    EXPECT_EQ(transport->sendCount, 4u);
    EXPECT_NE(transport->urls[2].find("marker=next"), std::string::npos);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, GetUrlSafeBase64_IsFixedLengthDeterministicAndReversible)
{
    const std::string uuid = "12345678-1234-1234-1234-123456789012"; // 36 chars, like a real UUID

    const std::string id0 = CallGetUrlSafeBase64(uuid, 0);
    const std::string id1 = CallGetUrlSafeBase64(uuid, 1);
    const std::string id10 = CallGetUrlSafeBase64(uuid, 10);

    EXPECT_EQ(id0, CallGetUrlSafeBase64(uuid, 0));
    EXPECT_NE(id0, id1);
    EXPECT_NE(id1, id10);
    // Equal-length block ids across a blob: a 48-byte pre-image -> 64-char base64.
    EXPECT_EQ(id0.size(), id1.size());
    EXPECT_EQ(id1.size(), id10.size());

    // Pre-image is exactly 48 bytes: uuid + '-' padding + decimal block id.
    const std::vector<uint8_t> decoded = Azure::Core::Convert::Base64Decode(id0);
    const std::string decodedStr(decoded.begin(), decoded.end());
    EXPECT_EQ(decodedStr.size(), 48u);
    EXPECT_EQ(decodedStr.substr(0, uuid.size()), uuid);
    EXPECT_EQ(decodedStr.back(), '0');
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, IsChecksumMismatch_OnlyTrueForChecksumMessages)
{
    // Genuine CRC64 integrity failures from the structured-message decoder.
    EXPECT_TRUE(CallIsChecksumMismatch("Segment checksum mismatch at offset 0"));
    EXPECT_TRUE(CallIsChecksumMismatch("Stream checksum mismatch"));
    EXPECT_TRUE(CallIsChecksumMismatch("crc64 checksum mismatch detected"));

    // Every other error must NOT be mislabelled as corruption.
    EXPECT_FALSE(CallIsChecksumMismatch("The specified blob does not exist."));
    EXPECT_FALSE(CallIsChecksumMismatch("AuthenticationFailed"));
    EXPECT_FALSE(CallIsChecksumMismatch("The server is busy."));
    EXPECT_FALSE(CallIsChecksumMismatch(""));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RetryOptions_IncludeThrottlingAndExistingTransientStatuses)
{
    ConfigureStaticAccount();
    SdkBlobClient client("");

    using Azure::Core::Http::HttpStatusCode;
    const std::set<HttpStatusCode> expectedStatusCodes{HttpStatusCode::RequestTimeout,
                                                       HttpStatusCode::TooManyRequests,
                                                       HttpStatusCode::InternalServerError,
                                                       HttpStatusCode::BadGateway,
                                                       HttpStatusCode::ServiceUnavailable,
                                                       HttpStatusCode::GatewayTimeout,
                                                       HttpStatusCode::VariantAlsoNegotiates,
                                                       HttpStatusCode::InsufficientStorage};
    EXPECT_EQ(CallMakeClientOptions(client).Retry.StatusCodes, expectedStatusCodes);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RetryOptions_RetryThrottledContainerListing)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicContainer, "true");
    OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryMaxAttempts, "2");
    OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryBaseDelaySeconds, "0");
    SdkBlobClient client("");
    auto transport = std::make_shared<ScriptedBlobTransport>(
        std::vector<ScriptedBlobTransport::Reply>{{HttpStatusCode::TooManyRequests, "", ""},
            {HttpStatusCode::Ok, "", "<EnumerationResults><Containers/><NextMarker/></EnumerationResults>"}});
    InstallTransport(client, transport);
    std::vector<DirectoryEntry> entries;

    EXPECT_EQ(client.ReadDirectory("", "", entries), "");
    EXPECT_TRUE(entries.empty());
    EXPECT_EQ(transport->sendCount, 2u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RetryOptions_UseConfiguredAttemptsAndDelays)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryMaxAttempts, "5");
    OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryBaseDelaySeconds, "2");
    OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryMaxDelaySeconds, "7");
    SdkBlobClient client("");

    const auto options = CallMakeClientOptions(client);
    EXPECT_EQ(options.Retry.MaxRetries, 4);
    EXPECT_EQ(options.Retry.RetryDelay, std::chrono::seconds(2));
    EXPECT_EQ(options.Retry.MaxRetryDelay, std::chrono::seconds(7));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RetryOptions_DisableRetriesForZeroOrOneConfiguredAttempt)
{
    ConfigureStaticAccount();
    for (const std::string attempts : {"0", "1"})
    {
        SCOPED_TRACE(attempts);
        OverrideConfig(StorageInterceptConstants::ConfigNameBlobRetryMaxAttempts, attempts);
        SdkBlobClient client("");

        EXPECT_EQ(CallMakeClientOptions(client).Retry.MaxRetries, 0);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, UploadChecksum_DefaultsToCrc64)
{
    ConfigureStaticAccount();
    SdkBlobClient client("");

    const Azure::Storage::Blobs::StageBlockOptions options = CallMakeStageBlockOptions(client);
    ASSERT_TRUE(options.ValidationOptions.HasValue());
    EXPECT_EQ(options.ValidationOptions.Value().Algorithm,
        Azure::Storage::StorageChecksumAlgorithm::Crc64);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, UploadChecksum_CanBeDisabled)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameRemoteBlobUploadChecksumEnabled, "false");
    SdkBlobClient client("");

    EXPECT_FALSE(CallMakeStageBlockOptions(client).ValidationOptions.HasValue());
}
//---------------------------------------------------------------------------------------------------------------------
// The authorization-mismatch retry applies only to credentials that go through Azure RBAC (a fetched identity token).
TEST_F(SdkBlobClientTest, RefreshableCredential_TrueForFetchedIdentityToken)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
    SdkBlobClient client("");

    EXPECT_TRUE(CallHasRefreshableCredential(client));
    EXPECT_EQ(AuthorizationPolicyCount(client), 1u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RefreshableCredential_FalseForStaticAccessToken)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
    SdkBlobClient client("");

    EXPECT_FALSE(CallHasRefreshableCredential(client));
    EXPECT_EQ(AuthorizationPolicyCount(client), 0u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RefreshableCredential_FalseForSharedKey)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobStorageAccKey, "ZmFrZS1rZXk=");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
    SdkBlobClient client("");

    EXPECT_FALSE(CallHasRefreshableCredential(client));
    EXPECT_EQ(AuthorizationPolicyCount(client), 0u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, RefreshableCredential_FalseForSas)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobSASToken, "sv=2024-01-01&sig=fake");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobUseAzureIdentitySDK, "true");
    SdkBlobClient client("");

    EXPECT_FALSE(CallHasRefreshableCredential(client));
    EXPECT_EQ(AuthorizationPolicyCount(client), 0u);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, PathParsing_StaticAccount)
{
    ConfigureStaticAccount();
    SdkBlobClient client("");

    // Static account + static container: container comes from config, blob = full path.
    EXPECT_EQ(CallGetContainerName(client, "dir/sub/file.bin"), "mycontainer");
    EXPECT_EQ(CallGetBlobName(client, "dir/sub/file.bin"), "dir/sub/file.bin");
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, PathParsing_DynamicContainer)
{
    ConfigureStaticAccount();
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicContainer, "true");
    SdkBlobClient client("");

    // First path component is the container; the remainder is the blob.
    EXPECT_EQ(CallGetContainerName(client, "cont/dir/file.bin"), "cont");
    EXPECT_EQ(CallGetBlobName(client, "cont/dir/file.bin"), "dir/file.bin");
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(SdkBlobClientTest, PathParsing_DynamicAccount)
{
    OverrideConfig(StorageInterceptConstants::ConfigNameRemoteType,
        StorageInterceptConstants::ConfigValRemoteTypeBlob);
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobDynamicAccount, "true");
    OverrideConfig(StorageInterceptConstants::ConfigNameAzBlobAccessToken, "fake-access-token");
    SdkBlobClient client("");

    // Path is <accountHost>/<container>/<blob...>: strip the host, then the first component is the
    // container and the rest is the blob.
    const std::string path = "myacct.blob.core.windows.net/cont/dir/file.bin";
    EXPECT_EQ(CallGetContainerName(client, path), "cont");
    EXPECT_EQ(CallGetBlobName(client, path), "dir/file.bin");
}
//---------------------------------------------------------------------------------------------------------------------
