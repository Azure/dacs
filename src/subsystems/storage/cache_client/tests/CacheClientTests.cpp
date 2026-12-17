/// Copyright (c) Microsoft Corporation.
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

#include "CacheClientTests.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <chrono>  // For std::chrono::seconds
#include <cstring> // For memcmp function
#include <filesystem>
#include <functional>
#include <memory>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <thread> // For std::this_thread
#include <unordered_map>
#include <iomanip>
#include <sstream>
#include <ctime>

#include "CacheClient.h"
#include "CacheClientImpl.h"
#include "CacheUtils.h"
#include "ChecksumFactory.h"
#include "CommonLogger.h"
#include "hashing/ConsistentHasher.h"
#include "LogUtils.h"
//---------------------------------------------------------------------------------------------------------------------
using namespace std;
using namespace cacheutils;
//---------------------------------------------------------------------------------------------------------------------
namespace
{
TEST(ChecksumFactoryTests, SupportsAzureSdkCrc64)
{
    EXPECT_EQ(ChecksumAlgorithm::CRC64, ChecksumFactory::ParseAlgorithm("crc64"));
    EXPECT_EQ(ChecksumAlgorithm::CRC64, ChecksumFactory::ParseAlgorithm("CRC64"));
    EXPECT_EQ("crc64", ChecksumFactory::GetAlgorithmName(ChecksumAlgorithm::CRC64));

    auto* checksumStrategy = ChecksumFactory::GetChecksumStrategyInstance(ChecksumAlgorithm::CRC64);
    ASSERT_NE(nullptr, checksumStrategy);
    EXPECT_EQ(0xc7a37fbfa4d9d80eULL, checksumStrategy->CalculateChecksum("Hello Azure!", 12));
}

// Helper function to encode a filename into a hexadecimal string representation.
// We use it to find the disk path where cacheserver has stored the cache file.
std::string EncodeCacheFilename(const std::string& filename)
{
    std::ostringstream encoded;
    for(const char character : filename)
    {
        encoded << std::setfill('0') << std::setw(2) << std::hex
                << static_cast<int>(static_cast<unsigned char>(character));
    }
    return encoded.str();
}

// Helper function to find a cache file in the given root directory and its subdirectories.
std::filesystem::path FindCacheFile(const std::filesystem::path& root, const std::string& filename)
{
    const auto encodedFilename = EncodeCacheFilename(filename);
    for(const auto& entry : std::filesystem::recursive_directory_iterator(root))
    {
        if(entry.is_regular_file() && entry.path().filename() == encodedFilename)
        {
            return entry.path();
        }
    }
    return {};
}

// Helper class to temporarily truncate a file and restore it afterward.
// This is useful for testing scenarios where we want to simulate a file being partially written or corrupted on disk.
class ScopedTruncatedFile
{
  public:
    ScopedTruncatedFile(const std::filesystem::path& path, uint64_t clippedBytes)
        : m_path(path), m_originalSize(std::filesystem::file_size(path)), m_clippedTail(clippedBytes)
    {
        std::ifstream input(m_path, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(m_originalSize - clippedBytes));
        input.read(m_clippedTail.data(), static_cast<std::streamsize>(m_clippedTail.size()));
        std::filesystem::resize_file(m_path, m_originalSize - clippedBytes);
    }

    ~ScopedTruncatedFile()
    {
        std::ofstream output(m_path, std::ios::binary | std::ios::app);
        output.write(m_clippedTail.data(), static_cast<std::streamsize>(m_clippedTail.size()));
    }

  private:
    std::filesystem::path m_path;
    uint64_t m_originalSize;
    std::vector<char> m_clippedTail;
};

// Helper class to temporarily replace a directory with a regular file, and restore it afterward.
// This is useful for testing scenarios where we want to simulate cache directory being blocked or inaccessible to cacheserver
class ScopedBlockedDirectory
{
  public:
    explicit ScopedBlockedDirectory(const std::filesystem::path& path)
        : m_path(path), m_backupPath(path.string() + ".cache_client_test_backup")
    {
        std::filesystem::rename(m_path, m_backupPath);
        std::ofstream blockedPath(m_path);
        blockedPath.exceptions(std::ios::failbit | std::ios::badbit);
    }

    ~ScopedBlockedDirectory()
    {
        std::error_code error;
        std::filesystem::remove(m_path, error);
        std::filesystem::rename(m_backupPath, m_path, error);
    }

  private:
    std::filesystem::path m_path;
    std::filesystem::path m_backupPath;
};
}
//---------------------------------------------------------------------------------------------------------------------
/**
 * ### Key Features:
 * 1. **Parameterized Tests**:
 *    - The parameter `bIsDiscoveryEnabled` is passed to each test case, allowing the tests to run 
 *      with both `true` and `false` values.
 *    - This ensures that the behavior of CacheClientImpl is validated in both discovery-enabled 
 *      and discovery-disabled scenarios.
 *
 * 2. **Test Initialization**:
 *    - The `SetUp()` method initializes the CacheClientImpl instance based on the value of 
 *      `bIsDiscoveryEnabled`.
 *
 * 3. **Test Instantiation**:
 *    - The `INSTANTIATE_TEST_SUITE_P` macro is used to instantiate the test suite with two values 
 *      for `bIsDiscoveryEnabled`: `true` and `false`.
 *    - This ensures that all test cases are executed twice, once with discovery enabled and once 
 *      with discovery disabled.
 */
//---------------------------------------------------------------------------------------------------------------------
void CacheClientTests::InitializeClient(
    CacheClientImpl& client,
    bool bIsDiscoveryEnabled,
    bool bEnableCalculateChecksum,
    bool bEnableValidateChecksum,
    const char* strChecksumAlgorithm,
    bool bEnableConsistentHashing,
    ChecksumMetadataPolicy checksumMetadataPolicy)
{
    static uint32_t nPort = static_cast<uint32_t>(std::stoul(getenv("CACHE_SERVER_PORT")));

    const char* arrServers[] = {"127.0.0.1"};
    uint32_t nServers = 1;
    /* Always enable IB, if the test is running against a cache server without IB support,
     * the connection will fallback to ethernet automatically.*/
    bool enableIB = true;
    bool enableCalculateChecksum = bEnableCalculateChecksum;
    bool enableValidateChecksum = bEnableValidateChecksum;

    const CacheClientRetryConfig retryConfig{1, 0, 0};

    /**
     * The `nCacheServerDiscoveryIntervalInSeconds` is set to 2 seconds because
     * the destructor of `ConnectionManager` waits for the background thread
     * to finish its sleep cycle. Setting a larger value would increase the time
     * required for the test to complete.
     * Since each test creates a new instance of `CacheClientImpl`, this delay
     * impacts the execution time of every test in the suite.
     */
    client.Initialize(bIsDiscoveryEnabled ? nullptr : arrServers, /** arrServers*/
                      bIsDiscoveryEnabled ? 0 : nServers, /** nServers*/
                      nPort, /** nPort*/
                      enableIB, /** enableIB*/
                      enableCalculateChecksum, /** enableCalculateChecksum*/
                      enableValidateChecksum, /** enableValidateChecksum*/
                      strChecksumAlgorithm,   /** strChecksumAlgorithm*/
                      0, /** nConnectionPoolSize*/
                      false, /** bUseLocalServer*/
                      true, /** bReuseConnections*/
                      bIsDiscoveryEnabled, /** bIsCacheServerDiscoveryEnabled*/
                      2, /** nCacheServerDiscoveryIntervalInSeconds*/
                      arrServers[0], /** nCacheServerDiscoveryEndpoint*/
                      bEnableConsistentHashing, /** bEnableConsistentHashing*/
                      retryConfig,
                      checksumMetadataPolicy
                    );
}
//---------------------------------------------------------------------------------------------------------------------
void CacheClientTests::SetUp()
{
    bool bIsDiscoveryEnabled = GetParam(); // Get the parameter value
    LOG_INFO("CacheClientTests::SetUp() bIsDiscoveryEnabled={}", bIsDiscoveryEnabled);

    // Setting up the endpoint format for local server (testing purpose only)
    if (bIsDiscoveryEnabled) {
        SetCacheServerCount(1);

        ofstream configFile("/serverConfig/cache_server_endpoint_format");
        configFile << "127.0.{}.1"; // with one cacheservers, will be 127.0.0.1
        configFile.close();
    }

    if(!getenv("CACHE_SERVER_PORT"))
    {
        GTEST_SKIP();
    }

    if(!m_cacheClientImpl.IsInitialized())
    {
        InitializeClient(m_cacheClientImpl, bIsDiscoveryEnabled);
    }

    if(!m_cacheClientImplCRC.IsInitialized())
    {
        InitializeClient(m_cacheClientImplCRC, bIsDiscoveryEnabled, true, true);
    }

    if(!m_cacheClientImplCRCMetadataRequired.IsInitialized())
    {
        InitializeClient(
            m_cacheClientImplCRCMetadataRequired,
            bIsDiscoveryEnabled,
            true,
            true,
            nullptr,
            false,
            CHECKSUM_METADATA_REQUIRED);
    }
}
//---------------------------------------------------------------------------------------------------------------------
void CacheClientTests::TearDown()
{
}
//---------------------------------------------------------------------------------------------------------------------
const char* CacheClientTests::GetRandomBuffer(const uint64_t nLength) const
{
    char* pBuffer = (char*)malloc(nLength);
    for(uint64_t i = 0; i < min((uint64_t)50, nLength); i++)
    {
        pBuffer[i] = static_cast<char>(rand() % 256);
    }
    return (const char*)pBuffer;
}
//---------------------------------------------------------------------------------------------------------------------
/**
 * Set the cache server count in the configuration file.
 * This function creates a directory named "/serverConfig" if it doesn't exist,
 * and writes the specified count to a file named "cache_server_count" within that directory.
 */
void CacheClientTests::SetCacheServerCount(int count) const {
    string path = "/serverConfig";
    if (mkdir(path.c_str(), 0777) != 0 && errno != EEXIST)
    {
        LOG_ERROR("Failed to create directory: {}. Error: {}", path, strerror(errno));
        assert(false && "Directory creation failed");
    }
    ofstream configFile("/serverConfig/cache_server_count");
    configFile << count;
    configFile.close();
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheClientTests::WaitForServerCount(int expectedCount, int timeoutSeconds) const {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    size_t lastObservedCount = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        auto servers = m_cacheClientImpl.m_spConnectionManager->GetAllCacheServerHostnames();
        lastObservedCount = servers.size();
        if (lastObservedCount == static_cast<size_t>(expectedCount)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    // Final check to catch updates that occurred during the last sleep
    auto servers = m_cacheClientImpl.m_spConnectionManager->GetAllCacheServerHostnames();
    lastObservedCount = servers.size();
    if (lastObservedCount == static_cast<size_t>(expectedCount)) {
        return true;
    }
    LOG_ERROR("WaitForServerCount timed out after {}s: expected={}, actual={}",
              timeoutSeconds, expectedCount, lastObservedCount);
    return false;
}
//---------------------------------------------------------------------------------------------------------------------
std::vector<std::string> CacheClientTests::GetRingHostnames() const {
    return m_cacheClientImpl.m_spConnectionManager->GetAllCacheServerHostnames();
}
//---------------------------------------------------------------------------------------------------------------------
void CacheClientTests::AssertServersContain(const std::vector<std::string>& servers, const std::string& expectedServer) const {
    auto it = std::find(servers.begin(), servers.end(), expectedServer);
    ASSERT_NE(it, servers.end()) << "Expected server " << expectedServer << " not found in server list";
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, UploadSmallFiles)
{
    uint64_t nLength = 4 * 1024 * 1024;
    const char* pBuffer = GetRandomBuffer(nLength);

    // Without encryption
    auto status = m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // With encryption
    status = m_cacheClientImpl.Upload(
        GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, GetCorrelationId().c_str());
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // With metadata
    Metadata metadata;
    KeyValuePair kvPairs[5];
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 5;

    // Named local: the metadata stores these pointers, so a temporary's c_str() would dangle.
    auto metadataValue = GetCorrelationId();
    for(uint32_t i = 0; i < metadata.nKeyValuePairs; i++)
    {
        metadata.arrKeyValuePairs[i].strKey = metadataValue.data();
        metadata.arrKeyValuePairs[i].strValue = metadataValue.data();
    }
    status = m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // With group ID
    status = m_cacheClientImpl.Upload(
        GetCorrelationId().c_str(), pBuffer, nLength, 0, GetCorrelationId().c_str(), nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, UploadDuplicateFiles)
{
    uint64_t nLength = 4 * 1024 * 1024;
    const char* pBuffer = GetRandomBuffer(nLength);

    // Duplicate upload
    string filename = GetCorrelationId();
    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);

    ASSERT_EQ(CacheClientStatus::KEY_EXISTS, status);

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, UploadLargeFiles)
{
    uint64_t nLength = MAX_BUFFER_SIZE_BYTES + 1;
    const char* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, Initialization)
{
    const char* arrServers[] = {"127.0.0.1"};
    uint32_t nServers = 1;
    uint32_t nPort = 9065;
    bool enableIB = false;
    bool enableCalculateChecksum = false;
    bool enableValidateChecksum = false;
    const char* checksumAlgorithm = nullptr;

    const CacheClientRetryConfig retryConfig{1, 0, 0};

    // This test checks the behavior of CacheClientImpl initialization
    // with various parameters, including discovery enabled and disabled.
    // Repeated initialization should return INTERNAL_ERROR.
    {
        CacheClientImpl client;
        // First initialization
        ASSERT_EQ(CacheClientStatus::SUCCESS,
            client.Initialize(arrServers /**arrServers*/,
                                nServers /**nServers*/,
                                nPort /**nPort*/,
                                enableIB /**enableIB*/,
                                enableCalculateChecksum /**enableCalculateChecksum*/,
                                enableValidateChecksum /**enableValidateChecksum*/,
                                checksumAlgorithm /**strChecksumAlgorithm */,
                                0 /**nConnectionPoolSize*/,
                                false /**useLocalServer*/,
                                true /**bReuseConnections*/,
                                false /**bIsCacheServerDiscoveryEnabled*/,
                                5 /**nCacheServerDiscoveryIntervalInSeconds*/,
                                arrServers[0] /**nCacheServerDiscoveryEndpoint*/,
                                false /**bEnableConsistentHashing*/,
                                retryConfig));

        // Re-initialization
        ASSERT_EQ(CacheClientStatus::INTERNAL_ERROR,
            client.Initialize(arrServers /**arrServers*/,
                                nServers /**nServers*/,
                                nPort /**nPort*/,
                                enableIB /**enableIB*/,
                                enableCalculateChecksum /**enableCalculateChecksum*/,
                                enableValidateChecksum /**enableValidateChecksum*/,
                                checksumAlgorithm /**strChecksumAlgorithm */,
                                0 /**nConnectionPoolSize*/,
                                false /**useLocalServer*/,
                                true /**bReuseConnections*/,
                                false /**bIsCacheServerDiscoveryEnabled*/,
                                5 /**nCacheServerDiscoveryIntervalInSeconds*/,
                                arrServers[0] /**nCacheServerDiscoveryEndpoint*/,
                                false /**bEnableConsistentHashing*/,
                                retryConfig));

        // Re-initialization with discovery enabled
        ASSERT_EQ(CacheClientStatus::INTERNAL_ERROR,
            client.Initialize(arrServers /**arrServers*/,
                                nServers /**nServers*/,
                                nPort /**nPort*/,
                                enableIB /**enableIB*/,
                                enableCalculateChecksum /**enableCalculateChecksum*/,
                                enableValidateChecksum /**enableValidateChecksum*/,
                                checksumAlgorithm /**strChecksumAlgorithm */,
                                0 /**nConnectionPoolSize*/,
                                false /**useLocalServer*/,
                                true /**bReuseConnections*/,
                                true /**bIsCacheServerDiscoveryEnabled*/,
                                2 /**nCacheServerDiscoveryIntervalInSeconds*/,
                                arrServers[0] /**nCacheServerDiscoveryEndpoint*/,
                                false /**bEnableConsistentHashing*/,
                                retryConfig));
    }

    // This test checks the behavior of CacheClientImpl initialization
    // with an empty server list and discovery enabled.
    // Discovery endpoint is empty, so it should fail.
    // It should return INTERNAL_ERROR.
    {
        CacheClientImpl client;

        ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
            client.Initialize(nullptr, /**arrServers*/
                             0, /**nServers*/
                             nPort, /**nPort*/
                             false, /**enableIB*/
                             false, /**enableCalculateChecksum*/
                             false, /**enableValidateChecksum*/
                             nullptr, /**strChecksumAlgorithm */
                             0, /**nConnectionPoolSize*/
                             false, /**useLocalServer*/
                             true, /**bReuseConnections*/
                             true, /**bIsCacheServerDiscoveryEnabled*/
                             2, /**nCacheServerDiscoveryIntervalInSeconds*/
                             "" /**nCacheServerDiscoveryEndpoint - Empty endpoint*/,
                             false /**bEnableConsistentHashing*/,
                             retryConfig));
    }
}   
//---------------------------------------------------------------------------------------------------------------------
static void CheckTargetedIO(uint32_t port)
{
    // Only the non-owner is reachable. Falling back to hash routing must fail the test.
    const char* servers[] = {"owner.invalid", "127.0.0.1"};
    ConsistentHasher ring;
    ring.UpdateServers({servers[0], servers[1]});
    std::string key = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    while (key.size() < 127 && ring.GetServer(key) != servers[0])
    {
        key.push_back('x');
    }
    ASSERT_EQ(servers[0], ring.GetServer(key));
    ASSERT_EQ(CacheClientStatus::SUCCESS,
              Initialize(servers, 2, port, false, false, false, nullptr, nullptr, true,
                         CacheClientRetryConfig{1, 1, 1}, false, 0, nullptr, CHECKSUM_METADATA_OPTIONAL));

    const std::string value = "targeted payload";
    ASSERT_EQ(CacheClientStatus::SUCCESS,
              UploadToServer(servers[1], key.c_str(), value.data(), value.size(), 0, nullptr, nullptr, nullptr));
    std::string buffer(value.size(), '\0');
    uint64_t length = buffer.size();
    ASSERT_EQ(CacheClientStatus::SUCCESS,
              DownloadFromServer(servers[1], key.c_str(), buffer.data(), &length, nullptr, nullptr));
    EXPECT_EQ(value.size(), length);
    EXPECT_EQ(value, buffer);

    length = 4;
    ASSERT_EQ(CacheClientStatus::SUCCESS,
              DownloadRangeFromServer(servers[1], key.c_str(), buffer.data(), 3, &length, nullptr, nullptr));
    ASSERT_EQ(4u, length);
    EXPECT_EQ(value.substr(3, 4), buffer.substr(0, length));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, TargetedIOBypassesHashOwner)
{
    const char* port = getenv("CACHE_SERVER_PORT");
    if (!port)
    {
        GTEST_SKIP() << "CACHE_SERVER_PORT is not set";
    }

    // Initialize is process-wide and has no reset. Keep the other public API tests independent.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ASSERT_EXIT({
        CheckTargetedIO(static_cast<uint32_t>(std::stoul(port)));
        std::_Exit(HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, InitializeRejectsNonNullAuthCredentials)
{
    // Cache authentication has been removed. The public C API must reject any caller that
    // still supplies credentials rather than silently ignoring them.
    AuthCredentials authCredentials{const_cast<char*>("admin"), const_cast<char*>("1234")};
    const char* arrServers[] = {"127.0.0.1"};
    CacheClientRetryConfig retryConfig{1, 0, 0};

    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
        Initialize(arrServers, /**arrServers*/
                   1, /**nServers*/
                   9065, /**nPort*/
                   false, /**bEnableIB*/
                   false, /**bEnableCalculateChecksum*/
                   false, /**bEnableValidateChecksum*/
                   nullptr, /**strChecksumAlgorithm*/
                   &authCredentials, /**pAuthCredentials*/
                   false, /**bEnableConsistentHashing*/
                   retryConfig,
                   false, /**bEnableCacheServerDiscovery*/
                   0, /**nCacheServerDiscoveryIntervalInSeconds*/
                   nullptr, /**strCacheServerDiscoveryEndpoint*/
                   CHECKSUM_METADATA_OPTIONAL));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, InitializeRejectsDiscoveryWithoutEndpoint)
{
    // Discovery cannot work without an endpoint to query. The failure must be loud: if Initialize
    // substituted a placeholder it would return SUCCESS, discover nothing, and leave the caller
    // believing the cache is healthy while every operation fails against an empty ring.
    const char* arrServers[] = {"127.0.0.1"};
    const CacheClientRetryConfig retryConfig{1, 0, 0};

    const auto initializeWithEndpoint = [&](const char* strEndpoint) {
        return Initialize(arrServers, /**arrServers*/
                          1, /**nServers*/
                          9065, /**nPort*/
                          false, /**bEnableIB*/
                          false, /**bEnableCalculateChecksum*/
                          false, /**bEnableValidateChecksum*/
                          nullptr, /**strChecksumAlgorithm*/
                          nullptr, /**pAuthCredentials*/
                          false, /**bEnableConsistentHashing*/
                          retryConfig,
                          true, /**bEnableCacheServerDiscovery*/
                          30, /**nCacheServerDiscoveryIntervalInSeconds*/
                          strEndpoint,
                          CHECKSUM_METADATA_OPTIONAL);
    };

    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, initializeWithEndpoint(nullptr));
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, initializeWithEndpoint(""));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, InitializeRejectsZeroDiscoveryInterval)
{
    // A zero interval would leave the background refresher spinning without ever sleeping.
    const char* arrServers[] = {"127.0.0.1"};
    const CacheClientRetryConfig retryConfig{1, 0, 0};

    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
        Initialize(arrServers, /**arrServers*/
                   1, /**nServers*/
                   9065, /**nPort*/
                   false, /**bEnableIB*/
                   false, /**bEnableCalculateChecksum*/
                   false, /**bEnableValidateChecksum*/
                   nullptr, /**strChecksumAlgorithm*/
                   nullptr, /**pAuthCredentials*/
                   false, /**bEnableConsistentHashing*/
                   retryConfig,
                   true, /**bEnableCacheServerDiscovery*/
                   0, /**nCacheServerDiscoveryIntervalInSeconds*/
                   "127.0.0.1", /**strCacheServerDiscoveryEndpoint*/
                   CHECKSUM_METADATA_OPTIONAL));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, InitializeRejectsNullServerListWithNonzeroCount)
{
    const CacheClientRetryConfig retryConfig{1, 0, 0};

    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
        Initialize(nullptr, /**arrServers*/
                   1, /**nServers*/
                   9065, /**nPort*/
                   false, /**bEnableIB*/
                   false, /**bEnableCalculateChecksum*/
                   false, /**bEnableValidateChecksum*/
                   nullptr, /**strChecksumAlgorithm*/
                   nullptr, /**pAuthCredentials*/
                   false, /**bEnableConsistentHashing*/
                   retryConfig,
                   true, /**bEnableCacheServerDiscovery*/
                   30, /**nCacheServerDiscoveryIntervalInSeconds*/
                   "127.0.0.1", /**strCacheServerDiscoveryEndpoint*/
                   CHECKSUM_METADATA_OPTIONAL));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, ShutdownAllowsReinitialization)
{
    const char* servers[] = {"127.0.0.1"};
    EXPECT_EQ(CacheClientStatus::SUCCESS, Shutdown());
    for(int i = 0; i < 2; ++i)
    {
        EXPECT_EQ(CacheClientStatus::SUCCESS,
                  Initialize(servers, 1, 9065, false, false, false, nullptr, nullptr, false,
                             {1, 1, 1}, false, 0, nullptr, CHECKSUM_METADATA_OPTIONAL));
        EXPECT_EQ(CacheClientStatus::SUCCESS, Shutdown());
        uint64_t length = 0;
        EXPECT_EQ(CacheClientStatus::INTERNAL_ERROR, Download("key", nullptr, &length, nullptr, nullptr));
    }
    EXPECT_EQ(CacheClientStatus::SUCCESS, Shutdown());
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, GetCacheServerHostnamesRejectsNullLength)
{
    CacheClientImpl client;
    char buffer[8] = {};
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, client.GetCacheServerHostnames(buffer, nullptr));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheClientPublicApiTests, GetCacheServerHostnamesFailsBeforeInitialize)
{
    CacheClientImpl client;
    uint64_t nLength = 0;
    ASSERT_EQ(CacheClientStatus::INTERNAL_ERROR, client.GetCacheServerHostnames(nullptr, &nLength));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, GetCacheServerHostnamesMatchesTheRing)
{
    std::vector<std::string> expected = GetRingHostnames();
    std::sort(expected.begin(), expected.end());

    // A NULL buffer reports the size: every name plus its terminator, and the final terminator.
    uint64_t nRequired = 0;
    ASSERT_EQ(CacheClientStatus::SUCCESS, m_cacheClientImpl.GetCacheServerHostnames(nullptr, &nRequired));
    uint64_t nExpectedLength = 1;
    for (const auto& server : expected)
    {
        nExpectedLength += server.size() + 1;
    }
    ASSERT_EQ(nExpectedLength, nRequired);

    std::vector<char> buffer(nRequired);
    uint64_t nLength = nRequired;
    ASSERT_EQ(CacheClientStatus::SUCCESS, m_cacheClientImpl.GetCacheServerHostnames(buffer.data(), &nLength));
    ASSERT_EQ(nRequired, nLength);
    ASSERT_EQ('\0', buffer[nLength - 1]);

    std::vector<std::string> actual;
    for (const char* cursor = buffer.data(); *cursor != '\0'; cursor += actual.back().size() + 1)
    {
        actual.emplace_back(cursor);
    }
    std::sort(actual.begin(), actual.end());
    ASSERT_EQ(expected, actual);

    // A buffer that is too small is refused and the required size is reported.
    uint64_t nSmall = 1;
    std::vector<char> small(1);
    if (nRequired > 1)
    {
        ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
                  m_cacheClientImpl.GetCacheServerHostnames(small.data(), &nSmall));
        ASSERT_EQ(nRequired, nSmall);
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadNonExistent)
{
    uint64_t nLength = 1024;
    void* pBuffer = malloc(nLength);
    auto status = m_cacheClientImpl.Download(GetCorrelationId().c_str(), pBuffer, &nLength, nullptr, nullptr);
    ASSERT_EQ(status, CacheClientStatus::NOTFOUND_LOCKED);

    free(pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadFiles)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    void* pBuffer3 = malloc(nLength * 2);
    readLength = nLength * 2;
    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer3, &readLength, nullptr, nullptr);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pBuffer3, nLength), 0);

    free((void*)pBuffer);
    free((void*)pBuffer2);
    free((void*)pBuffer3);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, UploadInternalErrorTest)
{
    const char* cacheServerPath = getenv("CACHE_SERVER_PATH");
    if(cacheServerPath == nullptr)
    {
        GTEST_SKIP() << "CACHE_SERVER_PATH is not set";
    }

    const uint64_t nLength = 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    const string existingFilename = GetCorrelationId();
    const string newFilename = GetCorrelationId();

    auto status = m_cacheClientImpl.Upload(existingFilename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    {
        ScopedBlockedDirectory blockedTempUploads(std::filesystem::path(cacheServerPath) / "_cache/temp_upload");
        status = m_cacheClientImpl.Upload(newFilename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
        EXPECT_EQ(CacheClientStatus::INTERNAL_ERROR, status);
    }

    void* pDownloadBuffer = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(
        existingFilename.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
    EXPECT_EQ(CacheClientStatus::SUCCESS, status);
    EXPECT_EQ(nLength, readLength);
    EXPECT_EQ(0, memcmp(pBuffer, pDownloadBuffer, nLength));

    free((void*)pBuffer);
    free(pDownloadBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadInternalErrorTest)
{
    const char* cacheServerPath = getenv("CACHE_SERVER_PATH");
    if(cacheServerPath == nullptr)
    {
        GTEST_SKIP() << "CACHE_SERVER_PATH is not set";
    }

    const uint64_t nLength = 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    const string filename = GetCorrelationId();

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    const auto cacheFile = FindCacheFile(cacheServerPath, filename);
    ASSERT_FALSE(cacheFile.empty()) << "Could not find cached file for " << filename;

    void* pDownloadBuffer = malloc(nLength);
    uint64_t readLength = nLength;
    {
        constexpr uint64_t clippedBytes = 8;
        ScopedTruncatedFile truncatedCacheFile(cacheFile, clippedBytes);
        status = m_cacheClientImpl.Download(
            filename.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
        EXPECT_EQ(CacheClientStatus::INTERNAL_ERROR, status);
    }

    readLength = nLength;
    status = m_cacheClientImpl.Download(
        filename.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
    EXPECT_EQ(CacheClientStatus::SUCCESS, status);
    EXPECT_EQ(nLength, readLength);
    EXPECT_EQ(0, memcmp(pBuffer, pDownloadBuffer, nLength));

    free((void*)pBuffer);
    free(pDownloadBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadFilesWithKeyValuePairs)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = 1024;

    KeyValuePair kvPairs[5];
    string keys[5];
    string values[5];
    Metadata metadata;
    metadata.nKeyValuePairs = 5;
    metadata.arrKeyValuePairs = kvPairs;
    unordered_map<string, string> metadataMap;

    char dynStr[5] = {'a', 'b', 'c', 'd', '\0'};
    for(uint32_t i = 0; i < metadata.nKeyValuePairs; i++)
    {
        dynStr[0] = static_cast<char>(static_cast<uint32_t>('a') + i);
        keys[i] = dynStr;
        dynStr[0] = static_cast<char>(static_cast<uint32_t>('A') + i);
        values[i] = dynStr;
        kvPairs[i].strKey = keys[i].data();
        kvPairs[i].strValue = values[i].data();
        metadataMap[keys[i]] = values[i];
    }

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    Metadata downloadedMetadata;
    downloadedMetadata.nKeyValuePairs = 0;
    downloadedMetadata.arrKeyValuePairs = nullptr;
    unordered_map<string, string> downloadedMetadataMap;

    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer2, &readLength, &downloadedMetadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);
    ASSERT_EQ(downloadedMetadata.nKeyValuePairs, metadata.nKeyValuePairs);
    for(uint32_t i = 0; i < downloadedMetadata.nKeyValuePairs; i++)
    {
        downloadedMetadataMap[string(downloadedMetadata.arrKeyValuePairs[i].strKey)] =
            string(downloadedMetadata.arrKeyValuePairs[i].strValue);
    }
    ASSERT_EQ(metadataMap, downloadedMetadataMap);

    // arrKeyValuePairs and its strings are allocated by the library; the caller owns them.
    for(uint32_t i = 0; i < downloadedMetadata.nKeyValuePairs; i++)
    {
        free(downloadedMetadata.arrKeyValuePairs[i].strKey);
        free(downloadedMetadata.arrKeyValuePairs[i].strValue);
    }
    delete[] downloadedMetadata.arrKeyValuePairs;

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadFilesWithEncryption)
{
    string filename = GetCorrelationId();
    string encryptionKey = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status =
        m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, encryptionKey.c_str());
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer2, &readLength, nullptr, encryptionKey.c_str());
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationWithXXH32Default)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImplCRC.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationSkippedWhenMissingMetadata)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, RequiredChecksumMetadataRejectsMissingMetadata)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRCMetadataRequired.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);

    free((void*)pBuffer);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, RequiredChecksumMetadataRejectsMissingAlgorithmMetadata)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    KeyValuePair kvPair;
    kvPair.strKey = (char*)"CHUNK_CHECKSUM";
    kvPair.strValue = (char*)"123456789";
    Metadata metadata;
    metadata.arrKeyValuePairs = &kvPair;
    metadata.nKeyValuePairs = 1;

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRCMetadataRequired.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);

    free((void*)pBuffer);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, RequiredChecksumMetadataAcceptsZeroLengthEntry)
{
    string filename = GetCorrelationId();

    auto status = m_cacheClientImplCRC.Upload(filename.c_str(), nullptr, 0, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    uint64_t readLength = 0;
    status =
        m_cacheClientImplCRCMetadataRequired.Download(filename.c_str(), nullptr, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, 0U);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, UnknownChecksumMetadataPolicyDefaultsToOptional)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    CacheClientImpl cacheClientWithUnknownPolicy;
    InitializeClient(
        cacheClientWithUnknownPolicy,
        GetParam(),
        false,
        true,
        nullptr,
        false,
        static_cast<ChecksumMetadataPolicy>(99));
    ASSERT_TRUE(cacheClientWithUnknownPolicy.IsInitialized());

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = cacheClientWithUnknownPolicy.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    free((void*)pBuffer);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadPartialFileWithChecksumEnabled)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    auto status = m_cacheClientImplCRC.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength-10;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    const char* servers[] = {"127.0.0.1"};
    EXPECT_EQ(CacheClientStatus::SUCCESS,
              Initialize(servers, 1, static_cast<uint32_t>(std::stoul(getenv("CACHE_SERVER_PORT"))),
                         false, false, true, nullptr, nullptr, false,
                         {1, 1, 1}, false, 0, nullptr, CHECKSUM_METADATA_REQUIRED));
    readLength = nLength;
    EXPECT_EQ(CacheClientStatus::SUCCESS, Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr));
    EXPECT_EQ(nLength, readLength);
    EXPECT_EQ(0, memcmp(pBuffer, pBuffer2, readLength));
    readLength = nLength - 10;
    EXPECT_EQ(CacheClientStatus::SUCCESS, DownloadWithOffset(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr, 10));
    EXPECT_EQ(nLength - 10, readLength);
    EXPECT_EQ(0, memcmp(static_cast<const char*>(pBuffer) + 10, pBuffer2, readLength));
    EXPECT_EQ(CacheClientStatus::SUCCESS, Shutdown());

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DownloadFileWithChecksumMismatch)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    const std::string algoValue = std::to_string(static_cast<int>(ChecksumAlgorithm::XXHASH32));
    KeyValuePair kvPairs[2];
    kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
    kvPairs[0].strValue = (char*)"1234567890";
    kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
    kvPairs[1].strValue = (char*)algoValue.c_str();
    Metadata metadata;
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 2;

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
// Checksum Bit Flip Detection Test
// This test verifies that checksum validation detects actual bit corruption in data
// Simulates real-world scenario where data gets corrupted during storage/transmission
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationDetectsBitFlipCorruptionXXH32)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 32 * 1024 * 1024;  // 32 MB chunk
    char* pBuffer = (char*)GetRandomBuffer(nLength);
    // First, test successful upload/download with correct checksum
    string filenameSuccess = GetCorrelationId();

    // Upload uncorrupted data with correct checksum - should succeed
    auto status = m_cacheClientImplCRC.Upload(filenameSuccess.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // Download with checksum validation - should succeed
    char* pBufferSuccess = (char*)malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filenameSuccess.c_str(), pBufferSuccess, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(memcmp(pBuffer, pBufferSuccess, nLength), 0);

    // Calculate the checksum of the original (uncorrupted) data
    IChecksumStrategy* checksumStrategy = ChecksumFactory::GetChecksumStrategyInstance(ChecksumAlgorithm::XXHASH32);
    uint64_t originalChecksum = checksumStrategy->CalculateChecksum(pBuffer, nLength);

    // Now simulate a bit flip: corrupt one bit in the data
    size_t corruptPosition = nLength / 2;
    pBuffer[corruptPosition] ^= 0x01;  // Flip the least significant bit
    
    // Create metadata with the ORIGINAL checksum (calculated before bit flip)
    // This simulates the scenario where checksum was stored before corruption occurred
    const std::string checksumValue = std::to_string(originalChecksum);
    const std::string algoValue = std::to_string(static_cast<int>(ChecksumAlgorithm::XXHASH32));
    KeyValuePair kvPairs[2];
    kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
    kvPairs[0].strValue = (char*)checksumValue.c_str();
    kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
    kvPairs[1].strValue = (char*)algoValue.c_str();
    Metadata metadata;
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 2;

    // Upload the CORRUPTED data with the ORIGINAL (wrong) checksum
    // This simulates data that got corrupted after checksum was calculated
    status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // Try to download with checksum validation - should detect the bit flip
    char* pBuffer2 = (char*)malloc(nLength);
    readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);

    free(pBuffer);
    free(pBufferSuccess);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationWithCRC32Algorithm)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    // Calculate expected CRC32 checksum
    IChecksumStrategy* checksumCalculator = ChecksumFactory::GetChecksumStrategyInstance(ChecksumAlgorithm::CRC32);
    uint64_t expectedChecksum = checksumCalculator->CalculateChecksum(pBuffer, nLength);

    // Create metadata with CRC32 checksum and algorithm
    const std::string checksumValue = std::to_string(expectedChecksum);
    const std::string algoValue = std::to_string(static_cast<int>(ChecksumAlgorithm::CRC32));
    KeyValuePair kvPairs[2];
    kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
    kvPairs[0].strValue = (char*)checksumValue.c_str();
    kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
    kvPairs[1].strValue = (char*)algoValue.c_str();
    Metadata metadata;
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 2;


    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    free((void*)pBuffer);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationWithCRC64Algorithm)
{
    string filename = GetCorrelationId();
    const char pBuffer[] = "Hello Azure!";
    uint64_t nLength = sizeof(pBuffer) - 1;

    IChecksumStrategy* checksumCalculator =
        ChecksumFactory::GetChecksumStrategyInstance(ChecksumAlgorithm::CRC64);
    uint64_t expectedChecksum = checksumCalculator->CalculateChecksum(pBuffer, nLength);
    ASSERT_GT(expectedChecksum, UINT32_MAX);

    const std::string checksumValue = std::to_string(expectedChecksum);
    const std::string algoValue = std::to_string(static_cast<int>(ChecksumAlgorithm::CRC64));
    KeyValuePair kvPairs[2];
    kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
    kvPairs[0].strValue = (char*)checksumValue.c_str();
    kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
    kvPairs[1].strValue = (char*)algoValue.c_str();
    Metadata metadata;
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 2;

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    char pBuffer2[sizeof(pBuffer)] = {};
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

    const std::string mismatchedFilename = GetCorrelationId();
    const std::string incorrectChecksumValue = std::to_string(expectedChecksum ^ 1ULL);
    kvPairs[0].strValue = (char*)incorrectChecksumValue.c_str();

    status =
        m_cacheClientImpl.Upload(mismatchedFilename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    readLength = nLength;
    status = m_cacheClientImplCRC.Download(
        mismatchedFilename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationDetectsAlgorithmMismatch)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    // Calculate checksum with CRC32 but store metadata claiming it's xxhash32
    IChecksumStrategy* checksumStrategy = ChecksumFactory::GetChecksumStrategyInstance(ChecksumAlgorithm::CRC32);
    uint64_t crc32Checksum = checksumStrategy->CalculateChecksum(pBuffer, nLength);

    const std::string checksumValue = std::to_string(crc32Checksum);
    const std::string algoValue = std::to_string(static_cast<int>(ChecksumAlgorithm::XXHASH32));
    KeyValuePair kvPairs[2];
    kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
    kvPairs[0].strValue = (char*)checksumValue.c_str();
    kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
    kvPairs[1].strValue = (char*)algoValue.c_str();
    Metadata metadata;
    metadata.arrKeyValuePairs = kvPairs;
    metadata.nKeyValuePairs = 2;

    auto status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImplCRC.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);  // Should detect algorithm/checksum mismatch

    free((void*)pBuffer);
    free(pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationEdgeCases)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);

    // Test case 1: Algorithm key exists but value is empty string
    {
        KeyValuePair kvPairs[2];
        kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
        kvPairs[0].strValue = (char*)"123456789";
        kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
        kvPairs[1].strValue = (char*)"";  // Empty algorithm value
        Metadata metadata;
        metadata.arrKeyValuePairs = kvPairs;
        metadata.nKeyValuePairs = 2;

        string testFilename = filename + "_empty_algo";
        auto status = m_cacheClientImpl.Upload(testFilename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);

        void* pBuffer2 = malloc(nLength);
        uint64_t readLength = nLength;
        status = m_cacheClientImplCRC.Download(testFilename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);  // Should skip validation gracefully
        ASSERT_EQ(readLength, nLength);
        ASSERT_EQ(memcmp(pBuffer, pBuffer2, nLength), 0);

        free(pBuffer2);
    }

    // Test case 2: Checksum exists but algorithm key is missing entirely
    {
        KeyValuePair kvPairs[1];
        kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
        kvPairs[0].strValue = (char*)"987654321";
        // No algorithm key at all
        Metadata metadata;
        metadata.arrKeyValuePairs = kvPairs;
        metadata.nKeyValuePairs = 1;

        string testFilename = filename + "_missing_algo_key";
        auto status = m_cacheClientImpl.Upload(testFilename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);

        void* pBuffer3 = malloc(nLength);
        uint64_t readLength = nLength;
        status = m_cacheClientImplCRC.Download(testFilename.c_str(), pBuffer3, &readLength, nullptr, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);  // Should skip validation gracefully
        ASSERT_EQ(readLength, nLength);
        ASSERT_EQ(memcmp(pBuffer, pBuffer3, nLength), 0);

        free(pBuffer3);
    }

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ChecksumValidationRejectsInvalidMetadata)
{
    struct TestCase
    {
        const char* suffix;
        const char* algorithm;
        const char* checksum;
    };

    const TestCase testCases[] = {
        {"unsupported_algorithm", "2", "0"},
        {"checksum_overflow", "0", "4294967296"},
    };

    const uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    for(const auto& testCase : testCases)
    {
        KeyValuePair kvPairs[2];
        kvPairs[0].strKey = (char*)"CHUNK_CHECKSUM";
        kvPairs[0].strValue = (char*)testCase.checksum;
        kvPairs[1].strKey = (char*)"CHECKSUM_ALGORITHM";
        kvPairs[1].strValue = (char*)testCase.algorithm;
        Metadata metadata;
        metadata.arrKeyValuePairs = kvPairs;
        metadata.nKeyValuePairs = 2;

        const string filename = GetCorrelationId() + "_" + testCase.suffix;
        auto status = m_cacheClientImpl.Upload(
            filename.c_str(), pBuffer, nLength, 0, nullptr, &metadata, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);

        void* pDownloadBuffer = malloc(nLength);
        uint64_t readLength = nLength;
        status = m_cacheClientImplCRC.Download(
            filename.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
        ASSERT_EQ(CacheClientStatus::CHECKSUM_MISMATCH, status);
        free(pDownloadBuffer);
    }

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, FileExpiry)
{
    string filename = GetCorrelationId();
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    uint32_t nExpirySeconds = 5;

    auto status =
        m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, nExpirySeconds, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;

    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // Requirement: Server TTL window configured to be <= 5 seconds.
    std::this_thread::sleep_for(std::chrono::seconds(nExpirySeconds + 2));

    void* pBuffer3 = malloc(nLength);
    readLength = nLength;
    status = m_cacheClientImpl.Download(filename.c_str(), pBuffer3, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::NOTFOUND_LOCKED, status);

    free((void*)pBuffer);
    free((void*)pBuffer2);
    free((void*)pBuffer3);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, TestDeleteGroup)
{
    string groupId = "";

    // Empty group ID
    auto status = m_cacheClientImpl.DeleteGroup(groupId.c_str());
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    // Null group ID
    status = m_cacheClientImpl.DeleteGroup(nullptr);
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    // Valid group ID
    groupId = GetCorrelationId();
    status = m_cacheClientImpl.DeleteGroup(groupId.c_str());
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // Test deletion succeeds after upload
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    status =
        m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, groupId.c_str(), nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    status = m_cacheClientImpl.DeleteGroup(groupId.c_str());
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    std::this_thread::sleep_for(std::chrono::seconds(6));

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(GetCorrelationId().c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::NOTFOUND_LOCKED, status);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, TestGetLastAccessTimeDistribution)
{
    uint64_t distributionBucketSizeInHours;
    LastAccessTimeDistribution lastAccessTimeDistribution;
    lastAccessTimeDistribution.arrKeyValuePairs = nullptr;
    lastAccessTimeDistribution.nKeyValuePairs = 0;

    // distribution window <= 0
    distributionBucketSizeInHours = 0;
    auto status = m_cacheClientImpl.GetLastAccessTimeDistribution(distributionBucketSizeInHours, &lastAccessTimeDistribution, nullptr);
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    status =
        m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    // Valid correlation ID
    distributionBucketSizeInHours = 1;
    status = m_cacheClientImpl.GetLastAccessTimeDistribution(distributionBucketSizeInHours, &lastAccessTimeDistribution, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    // There can be > 1 buckets if the test uploads occured across UTC hour change
    ASSERT_TRUE(lastAccessTimeDistribution.nKeyValuePairs >= 1);

    // arrKeyValuePairs is allocated by the library; the caller owns it.
    delete[] lastAccessTimeDistribution.arrKeyValuePairs;
    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, TestDeleteByLastAccessTime)
{
    string lastAccessTimestamp = "";
    // Empty Timestamp
    auto status = m_cacheClientImpl.DeleteByLastAccessTime(lastAccessTimestamp.c_str());
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    // Null Timestamp
    status = m_cacheClientImpl.DeleteByLastAccessTime(nullptr);
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    //Invalid Timestamp
    lastAccessTimestamp = "4:00:00";
    status = m_cacheClientImpl.DeleteByLastAccessTime(lastAccessTimestamp.c_str());
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    //Invalid Timestamp
    lastAccessTimestamp = "2024-13-02T20:00:00.000Z";
    status = m_cacheClientImpl.DeleteByLastAccessTime(lastAccessTimestamp.c_str());
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    //Invalid Timestamp
    lastAccessTimestamp = "2024-12-02T20:00:00.000+05:30";
    status = m_cacheClientImpl.DeleteByLastAccessTime(lastAccessTimestamp.c_str());
    ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT, status);

    // Valid Timestamp
    uint64_t nLength = 1024;
    const void* pBuffer = GetRandomBuffer(nLength);
    status = m_cacheClientImpl.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    time_t timestamp = time(nullptr);
    std::ostringstream oss;
    std::tm* tm = gmtime(&timestamp); // Use gmtime to get UTC time    
    oss << std::put_time(tm, "%Y-%m-%dT%H:%M:%S") << ".456Z";
    lastAccessTimestamp = oss.str();
    status = m_cacheClientImpl.DeleteByLastAccessTime(lastAccessTimestamp.c_str());
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    this_thread::sleep_for(chrono::seconds(3));

    void* pBuffer2 = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(GetCorrelationId().c_str(), pBuffer2, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::NOTFOUND_LOCKED, status);

    free((void*)pBuffer);
    free((void*)pBuffer2);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ForceReuseConnections)
{
    CacheClientImpl::nDefaultConnectionPoolSize = 1;
    CacheClientImpl client;
    InitializeClient(client);

    uint64_t nLength = 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    CacheClientStatus status;

    for(size_t i = 0; i < 32; i++)
    {
        string filename = GetCorrelationId();
        status = m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
        ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    }

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ParallelUploadDownload)
{
    uint64_t nLength = 4 * 1024 * 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    std::vector<std::thread> threads;
    size_t num_threads = 32;
    atomic_uint_fast64_t counter = 0;

    for(size_t i = 0; i < num_threads; ++i)
    {
        threads.emplace_back(
            [this, &counter, pBuffer, nLength]()
            {
                string filename = to_string(counter.fetch_add(1)) + GetCorrelationId();
                LOG_INFO("Uploading file {}", filename);
                auto status =
                    this->m_cacheClientImpl.Upload(filename.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
                ASSERT_EQ(CacheClientStatus::SUCCESS, status);

                void* pBuffer2 = malloc(nLength);
                uint64_t readLength;
                status = this->m_cacheClientImpl.Download(filename.c_str(), pBuffer2, &readLength, nullptr, nullptr);
                ASSERT_EQ(CacheClientStatus::SUCCESS, status);
                ASSERT_EQ(readLength, nLength);

                free((void*)pBuffer2);
            });
    }

    // Wait for all threads to finish
    for(auto& thread : threads)
    {
        thread.join();
    }

    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, StaleItemExpiry)
{
    char* evictionEnabled = std::getenv("CACHESERVER_EVICTION_ENABLED");
    if (evictionEnabled == NULL || strcasecmp(evictionEnabled, "true") != 0)
    {
        LOG_INFO("Server does not have eviction enabled, skipping test...");
        GTEST_SKIP();
    }

    // Get the eviction last access threshold that the server was configured with
    // Skipping sanity checks
    char* strEvictionLastAccessThreshold = std::getenv("CACHESERVER_EVICTION_LAST_ACCESS_THRESHOLD");
    uint64_t evictionLastAccessThresholdSeconds = std::strtoull(strEvictionLastAccessThreshold, NULL, 10);

    // Upload a small file
    uint64_t nLength = 4 * 1024 * 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    std::string fileName = GetCorrelationId();

    auto status = m_cacheClientImpl.Upload(
        fileName.c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);

    // Download this file before eviction window elapses
    void* pDownloadBuffer = malloc(nLength);
    uint64_t readLength = nLength;
    status = m_cacheClientImpl.Download(fileName.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
    ASSERT_EQ(readLength, nLength);
    ASSERT_EQ(CacheClientStatus::SUCCESS, status);
    ASSERT_EQ(memcmp(pBuffer, pDownloadBuffer, nLength), 0);

    memset(pDownloadBuffer, 0, nLength);

    // Wait for the eviction last access threshold to pass
    std::this_thread::sleep_for(std::chrono::seconds(evictionLastAccessThresholdSeconds + 1));
    readLength = nLength;
    status = m_cacheClientImpl.Download(fileName.c_str(), pDownloadBuffer, &readLength, nullptr, nullptr);
    ASSERT_EQ(CacheClientStatus::NOTFOUND_LOCKED, status);

    free((void*)pBuffer);
    free(pDownloadBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, RefreshCacheServersWithDiscoveryEndpoint) {
    if (!IsDiscoveryTest()) {
        GTEST_SKIP();
    }
    
    // Test server count changes
    SetCacheServerCount(1);
    ASSERT_TRUE(WaitForServerCount(1, DEFAULT_DISCOVERY_TIMEOUT));
    
    SetCacheServerCount(2);
    ASSERT_TRUE(WaitForServerCount(2, DEFAULT_DISCOVERY_TIMEOUT));
    
    // Reset for other tests
    SetCacheServerCount(1);
    ASSERT_TRUE(WaitForServerCount(1, EXTENDED_DISCOVERY_TIMEOUT));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DiscoveryEndpointConfigurationValidation) {
    // Test invalid configurations
    {
        CacheClientImpl client;
        uint32_t nPort = static_cast<uint32_t>(std::stoul(getenv("CACHE_SERVER_PORT")));
        
        ASSERT_EQ(CacheClientStatus::INVALID_ARGUMENT,
            client.Initialize(nullptr, 0, nPort, false, false, false, nullptr, 0,
                             false, true, true, 2, "", false,
                             CacheClientRetryConfig{1, 0, 0}));  // Empty endpoint
    }
    
    // Test valid configuration
    {
        CacheClientImpl client;
        InitializeClient(client, true);
        ASSERT_TRUE(client.IsInitialized());
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, ResilientInitializationWithNetworkFailures) {
    if (!IsDiscoveryTest()) {
        GTEST_SKIP();
    }
    
    CacheClientImpl client;
    uint32_t nPort = static_cast<uint32_t>(std::stoul(getenv("CACHE_SERVER_PORT")));
    
    // Should succeed with unreachable endpoint (graceful degradation)
    ASSERT_EQ(CacheClientStatus::SUCCESS,
        client.Initialize(nullptr, 0, nPort, false, false, false, nullptr, 0,
                         false, true, true, 2, UNREACHABLE_ENDPOINT, false,
                         CacheClientRetryConfig{1, 0, 0}));
    
    // Verify graceful degradation
    auto servers = client.m_spConnectionManager->GetAllCacheServerHostnames();
    ASSERT_EQ(servers.size(), 0U);
    
    // Operations should fail gracefully
    uint64_t nLength = 1024;
    const char* pBuffer = GetRandomBuffer(nLength);
    auto status = client.Upload(GetCorrelationId().c_str(), pBuffer, nLength, 0, nullptr, nullptr, nullptr);
    ASSERT_NE(CacheClientStatus::SUCCESS, status);
    
    free((void*)pBuffer);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_P(CacheClientTests, DiscoveryResilience) {
    if (!IsDiscoveryTest()) GTEST_SKIP();
    
    // Setup initial state
    SetCacheServerCount(1);
    ASSERT_TRUE(WaitForServerCount(1, DEFAULT_DISCOVERY_TIMEOUT));
    
    // Test resilience to invalid API responses
    SetCacheServerCount(0);
    std::this_thread::sleep_for(std::chrono::seconds(DEFAULT_DISCOVERY_TIMEOUT));
    auto servers = m_cacheClientImpl.m_spConnectionManager->GetAllCacheServerHostnames();
    ASSERT_EQ(servers.size(), 1U);  // Should remain unchanged
    
    // Test recovery
    SetCacheServerCount(2);
    ASSERT_TRUE(WaitForServerCount(2, EXTENDED_DISCOVERY_TIMEOUT));
    
    // Reset
    SetCacheServerCount(1);
    ASSERT_TRUE(WaitForServerCount(1, DEFAULT_DISCOVERY_TIMEOUT));
}
//---------------------------------------------------------------------------------------------------------------------
// Instantiate the test suite with `bIsDiscoveryEnabled` values of `true` and `false`
INSTANTIATE_TEST_SUITE_P(
    DiscoveryEnabledTests, // Prefix for the test suite
    CacheClientTests,      // Test suite name
    ::testing::Values(true, false) // Values for `bIsDiscoveryEnabled` as true and false
);
//---------------------------------------------------------------------------------------------------------------------