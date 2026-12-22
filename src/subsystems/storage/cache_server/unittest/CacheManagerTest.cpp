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

#include <stdlib.h>
#include <algorithm>
#include <fstream>
#include <unistd.h>
#include "CacheManagerTest.h"
#include "CacheManager.h"
#include "DownloadRequest.h"
#include "MockConnection.h"
#include "ConnectionUtils.h"
#include "Constants.h"
#include "Utils.h"
#include "Logger.h"
#include <barrier>
#include <cerrno>
#include <fstream>
#include <thread>
#include <unistd.h>
#include <vector>
//---------------------------------------------------------------------------------------------------------------------
CacheManagerTest::CacheManagerTest()
{
    // Set environment variables
    ::setenv("CACHESERVER_HOSTNAME", "unittesthost", 1);
    ::setenv("CACHESERVER_METRICS_PORT", "9096", 1);
    ::setenv("CACHESERVER_EVICTION_ENABLED", "true", 1);
    ::setenv("CACHESERVER_EVICTION_LAST_ACCESS_THRESHOLD", "5s", 1);
    ::setenv("CACHESERVER_EVICTION_PASS_FREQUENCY", "1s", 1);
    ::setenv("CACHESERVER_EVICTION_SIZE_THRESHOLD", "0.5", 1);
    SetCacheRootPath("/tmp/cacheManagerUnitTest");
    InitializeUtils();
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManagerTest::SetUp()
{
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManagerTest::AddCacheEntry(
    const std::string& fileName,
    uint64_t fileSize,
    time_t expiryTime,
    const std::string& groupId)
{
    bool ret = CacheManager::GetInstance().InitCacheInfo(
        fileName,
        true /* ignore lock */,
        fileSize);
    ASSERT_TRUE(ret);

    google::protobuf::Map<std::string, std::string> emptyMetadata;
    const auto commitResult = CacheManager::GetInstance().CommitCacheFile(
        fileName,
        "",
        fileSize,
        emptyMetadata,
        static_cast<uint32_t>(expiryTime),
        groupId);
    ASSERT_EQ(commitResult, CacheManager::CommitResult::SUCCESS);
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManagerTest::ValidateCacheEntry(
    const std::string& fileName,
    uint64_t fileSize,
    time_t expiryTime,
    const std::string& groupId)
{
    CacheManager::CacheInfo cacheInfo = CacheManager::GetInstance().GetCacheInfo(fileName);
    ASSERT_EQ(cacheInfo.m_fileSize, fileSize);
    ASSERT_EQ(cacheInfo.m_status, CacheManager::CacheStatus::COMPLETED);
    ASSERT_EQ(cacheInfo.m_expiryTime, expiryTime);
    ASSERT_EQ(cacheInfo.m_groupId, groupId);
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManagerTest::ValidateCacheEntryNotExists(const std::string& fileName)
{
    CacheManager::CacheInfo cacheInfo = CacheManager::GetInstance().GetCacheInfo(fileName);
    ASSERT_EQ(cacheInfo.m_status, CacheManager::CacheStatus::NOTFOUND);
}
//---------------------------------------------------------------------------------------------------------------------
#define RESET_CACHE_MANAGER() \
    CacheManager::GetInstance().m_vCacheInfoMap.clear(); \
    CacheManager::GetInstance().m_vCacheInfoMap.resize(NUM_MAPS); \
    CacheManager::GetInstance().m_vCacheTTLMap.clear(); \
    CacheManager::GetInstance().m_vCacheTTLMap.resize(NUM_MAPS); \
    CacheManager::GetInstance().m_vCacheGroupIDMap.clear(); \
    CacheManager::GetInstance().m_vCacheGroupIDMap.resize(NUM_MAPS); \
    CacheManager::GetInstance().m_groupIdQueue = {}; \
    CacheManager::GetInstance().m_totalCachedSize = 0; \
    CacheManager::GetInstance().m_bDynamicEvictionEnabled = false; \
    CacheManager::GetInstance().m_dEvictionSizeThreshold = 0.5;
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, PutAndGetCacheEntry)
{
    std::string fileName = "/test/putAndGetCacheEntry";
    uint64_t fileSize = 100;
    time_t expiryTime = 0;
    std::string groupId = "testGroup";

    AddCacheEntry(fileName, fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileName, fileSize, expiryTime, groupId);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, DuplicateUploadCannotReplaceCommittedFile)
{
    RESET_CACHE_MANAGER();

    const std::string fileName = "/test/duplicateUploadCommit";
    const std::string firstTempFile = GetCacheTempPath(fileName);
    const std::string secondTempFile = GetCacheTempPath(fileName);
    const std::string firstPayload = "first payload";
    const std::string secondPayload = "second data!!";
    ASSERT_EQ(firstPayload.size(), secondPayload.size());

    std::ofstream(firstTempFile) << firstPayload;
    std::ofstream(secondTempFile) << secondPayload;

    ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, firstPayload.size()));
    ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, secondPayload.size()));

    google::protobuf::Map<std::string, std::string> firstMetadata;
    firstMetadata["checksum"] = "first-checksum";
    google::protobuf::Map<std::string, std::string> secondMetadata;
    secondMetadata["checksum"] = "second-checksum";

    EXPECT_EQ(CacheManager::GetInstance().CommitCacheFile(
        fileName, firstTempFile, firstPayload.size(), firstMetadata, 0, ""),
        CacheManager::CommitResult::SUCCESS);
    EXPECT_EQ(CacheManager::GetInstance().CommitCacheFile(
        fileName, secondTempFile, secondPayload.size(), secondMetadata, 0, ""),
        CacheManager::CommitResult::FILE_EXISTS);

    std::ifstream finalFile(GetCachePath(fileName));
    std::string finalPayload((std::istreambuf_iterator<char>(finalFile)), std::istreambuf_iterator<char>());
    EXPECT_EQ(finalPayload, firstPayload);
    EXPECT_EQ(CacheManager::GetInstance().GetCacheInfo(fileName).m_metadata.at("checksum"), "first-checksum");

    remove(secondTempFile.c_str());
    CacheManager::GetInstance().ResetCacheInfo(fileName, firstPayload.size());
    remove(GetCachePath(fileName).c_str());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, ExistingFileWithoutCompletedMetadataFailsCommit)
{
    RESET_CACHE_MANAGER();

    const std::string fileName = "/test/existingFileWithoutMetadata";
    const std::string destFile = GetCachePath(fileName);
    const std::string tempFile = GetCacheTempPath(fileName);
    const std::string existingPayload = "existing bytes";
    const std::string uploadPayload = "new upload bytes";
    ASSERT_FALSE(tempFile.empty());
    std::ofstream(destFile) << existingPayload;
    std::ofstream(tempFile) << uploadPayload;
    ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, uploadPayload.size()));

    google::protobuf::Map<std::string, std::string> metadata;
    metadata["checksum"] = "new-checksum";
    errno = 0;
    const auto result = CacheManager::GetInstance().CommitCacheFile(
        fileName, tempFile, uploadPayload.size(), metadata, 0, "");
    const int commitError = errno;
    EXPECT_EQ(result, CacheManager::CommitResult::FILE_EXISTS);
    EXPECT_EQ(commitError, EEXIST);

    const auto cacheInfo = CacheManager::GetInstance().GetCacheInfo(fileName);
    EXPECT_EQ(cacheInfo.m_status, CacheManager::CacheStatus::NOTFOUND);
    EXPECT_TRUE(cacheInfo.m_metadata.empty());
    std::ifstream finalFile(destFile);
    const std::string finalPayload((std::istreambuf_iterator<char>(finalFile)), std::istreambuf_iterator<char>());
    EXPECT_EQ(finalPayload, existingPayload);
    std::ifstream remainingTempFile(tempFile);
    const std::string remainingPayload((std::istreambuf_iterator<char>(remainingTempFile)), std::istreambuf_iterator<char>());
    EXPECT_EQ(remainingPayload, uploadPayload);

    EXPECT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 0U);
    remove(tempFile.c_str());
    remove(destFile.c_str());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, ConcurrentDuplicateUploadsPublishOneMatchingFile)
{
    RESET_CACHE_MANAGER();

    const std::string fileName = "/test/concurrentDuplicateUploadCommit";
    const std::vector<std::string> payloads = {
        "payload-A", "payload-B", "payload-C", "payload-D"
    };
    const uint64_t fileSize = payloads.front().size();
    std::vector<std::string> tempFiles;
    std::vector<google::protobuf::Map<std::string, std::string>> metadata(payloads.size());
    std::vector<CacheManager::CommitResult> results(payloads.size(), CacheManager::CommitResult::FILE_ERROR);

    for (size_t uploadIndex = 0; uploadIndex < payloads.size(); uploadIndex++)
    {
        ASSERT_EQ(payloads[uploadIndex].size(), fileSize);
        tempFiles.emplace_back(GetCacheTempPath(fileName));
        ASSERT_FALSE(tempFiles.back().empty());
        std::ofstream(tempFiles.back()) << payloads[uploadIndex];
        metadata[uploadIndex]["checksum"] = "checksum-" + std::to_string(uploadIndex);
        ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, fileSize));
    }

    std::barrier commitBarrier(static_cast<std::ptrdiff_t>(payloads.size()));
    std::vector<std::thread> uploadThreads;
    for (size_t uploadIndex = 0; uploadIndex < payloads.size(); uploadIndex++)
    {
        uploadThreads.emplace_back([&, uploadIndex]() {
            commitBarrier.arrive_and_wait();
            results[uploadIndex] = CacheManager::GetInstance().CommitCacheFile(
                fileName, tempFiles[uploadIndex], fileSize, metadata[uploadIndex], 0, "");
        });
    }
    for (auto& uploadThread : uploadThreads)
    {
        uploadThread.join();
    }

    size_t winnerIndex = payloads.size();
    size_t successCount = 0;
    for (size_t uploadIndex = 0; uploadIndex < results.size(); uploadIndex++)
    {
        if (results[uploadIndex] == CacheManager::CommitResult::SUCCESS)
        {
            winnerIndex = uploadIndex;
            successCount++;
        }
        else
        {
            EXPECT_EQ(results[uploadIndex], CacheManager::CommitResult::FILE_EXISTS);
        }
    }

    ASSERT_EQ(successCount, 1U);
    ASSERT_LT(winnerIndex, payloads.size());
    std::ifstream finalFile(GetCachePath(fileName));
    std::string finalPayload((std::istreambuf_iterator<char>(finalFile)), std::istreambuf_iterator<char>());
    const auto cacheInfo = CacheManager::GetInstance().GetCacheInfo(fileName);
    EXPECT_EQ(finalPayload, payloads[winnerIndex]);
    EXPECT_EQ(cacheInfo.m_metadata.at("checksum"), metadata[winnerIndex].at("checksum"));
    EXPECT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), fileSize);

    for (const auto& tempFile : tempFiles)
    {
        remove(tempFile.c_str());
    }
    CacheManager::GetInstance().ResetCacheInfo(fileName, fileSize);
    remove(GetCachePath(fileName).c_str());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, FailedDuplicateUploadCannotResetCommittedFile)
{
    RESET_CACHE_MANAGER();

    const std::string fileName = "/test/failedDuplicateUpload";
    const std::string tempFile = GetCacheTempPath(fileName);
    const std::string payload = "committed payload";
    std::ofstream(tempFile) << payload;

    ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, payload.size()));
    ASSERT_TRUE(CacheManager::GetInstance().InitCacheInfo(fileName, true, payload.size()));

    google::protobuf::Map<std::string, std::string> metadata;
    metadata["checksum"] = "committed-checksum";
    ASSERT_EQ(CacheManager::GetInstance().CommitCacheFile(
        fileName, tempFile, payload.size(), metadata, 0, ""), CacheManager::CommitResult::SUCCESS);

    CacheManager::GetInstance().AbortCacheUpload(fileName, payload.size());

    const auto cacheInfo = CacheManager::GetInstance().GetCacheInfo(fileName);
    EXPECT_EQ(cacheInfo.m_status, CacheManager::CacheStatus::COMPLETED);
    EXPECT_EQ(cacheInfo.m_metadata.at("checksum"), "committed-checksum");

    CacheManager::GetInstance().ResetCacheInfo(fileName, payload.size());
    remove(GetCachePath(fileName).c_str());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, CleanupWorkerStartsWithConfiguredInterval)
{
    CacheManager cacheManager;
    const std::string fileName = "/test/configuredCleanupInterval";
    const std::string groupId = "configuredCleanupIntervalGroup";

    ASSERT_FALSE(cacheManager.m_cleanupThread);
    cacheManager.StartCacheCleanupWorker(1);

    ASSERT_TRUE(cacheManager.InitCacheInfo(fileName, true, 100));
    ASSERT_EQ(cacheManager.CommitCacheFile(
        fileName, "", 100, google::protobuf::Map<std::string, std::string>(), 0, groupId),
        CacheManager::CommitResult::SUCCESS);
    ASSERT_TRUE(cacheManager.DeleteCacheEntryByGroupID(groupId));

    const auto startTime = std::chrono::steady_clock::now();
    const auto deadline = startTime + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           cacheManager.GetCacheInfo(fileName).m_status != CacheManager::CacheStatus::NOTFOUND)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    const auto elapsedMillis = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime).count();
    const bool deleted = cacheManager.GetCacheInfo(fileName).m_status == CacheManager::CacheStatus::NOTFOUND;

    EXPECT_TRUE(deleted) << "Cleanup worker did not use the configured startup interval";
    EXPECT_LT(elapsedMillis, 5000);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, TakeAndLoadSnapshot)
{
    std::string fileName = "/test/takeAndLoadSnapshot";
    uint64_t fileSize = 100;
    time_t expiryTime = 0;
    std::string groupId = "testGroup";

    // Add cache entry
    AddCacheEntry(fileName, fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileName, fileSize, expiryTime, groupId);
    ASSERT_GT(CacheManager::GetInstance().m_totalCachedSize.load(), 0ULL);

    // Take snapshot
    std::shared_ptr<snapshot::Snapshot> snapshot = CacheManager::GetInstance().TakeSnapshot();
    ASSERT_NE(snapshot, nullptr);

    // Reset cache manager data. The cache entry should be removed
    // Take the eviction thread mutex to prevent races
    {
        std::lock_guard<std::mutex> lock(CacheManager::GetInstance().m_mutexEviction);
        RESET_CACHE_MANAGER();
    }
    ValidateCacheEntryNotExists(fileName);
    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 0ULL);

    // Load snapshot
    CacheManager::GetInstance().InitializeFromSnapshot(*snapshot);

    // Validate cache entry added after load from snapshot
    ValidateCacheEntry(fileName, fileSize, expiryTime, groupId);
    ASSERT_GT(CacheManager::GetInstance().m_totalCachedSize.load(), 0ULL);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, RembemberPendingGroupIdDeletionAfterSnapshotLoad)
{
    // Take the eviction thread mutex to prevent races
    {
        std::lock_guard<std::mutex> lock(CacheManager::GetInstance().m_mutexEviction);
        RESET_CACHE_MANAGER();
    }
    CacheManager::GetInstance().m_groupIdQueue.push("testGroup1");
    CacheManager::GetInstance().m_groupIdQueue.push("testGroup2");
    ASSERT_EQ(CacheManager::GetInstance().m_groupIdQueue.size(), 2U);

    // Take snapshot
    std::shared_ptr<snapshot::Snapshot> snapshot = CacheManager::GetInstance().TakeSnapshot();
    ASSERT_NE(snapshot, nullptr);
    // Take the eviction thread mutex to prevent races
    {
        std::lock_guard<std::mutex> lock(CacheManager::GetInstance().m_mutexEviction);
        RESET_CACHE_MANAGER();
    }

    // Load snapshot
    CacheManager::GetInstance().InitializeFromSnapshot(*snapshot);

    // Validate pending group id deletion
    ASSERT_EQ(CacheManager::GetInstance().m_groupIdQueue.size(), 2U);
    ASSERT_EQ(CacheManager::GetInstance().m_groupIdQueue.front(), "testGroup1");
    CacheManager::GetInstance().m_groupIdQueue.pop();
    ASSERT_EQ(CacheManager::GetInstance().m_groupIdQueue.front(), "testGroup2");
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, ScanForSnapshotConsistencyDeletesFilesOfExpiredEntries)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string expiredFile = "/test/scanConsistency/expired";
    const std::string expiredLockedFile = "/test/scanConsistency/expiredLocked";
    const std::string validFile = "/test/scanConsistency/valid";
    const std::string payload = "cached bytes";
    const google::protobuf::Map<std::string, std::string> emptyMetadata;

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    const auto uploadFile = [&](const std::string& fileName, uint32_t expirySeconds)
    {
        const std::string tempFile = GetCacheTempPath(fileName);
        std::ofstream(tempFile) << payload;
        EXPECT_TRUE(cacheManager.InitCacheInfo(fileName, true /* ignore lock */, payload.size()));
        return cacheManager.CommitCacheFile(fileName, tempFile, payload.size(), emptyMetadata, expirySeconds, "");
    };
    ASSERT_EQ(uploadFile(expiredFile, 3600), CacheManager::CommitResult::SUCCESS);
    ASSERT_EQ(uploadFile(expiredLockedFile, 3600), CacheManager::CommitResult::SUCCESS);
    ASSERT_EQ(uploadFile(validFile, 3600), CacheManager::CommitResult::SUCCESS);

    std::shared_ptr<snapshot::Snapshot> snapshot = cacheManager.TakeSnapshot();
    ASSERT_NE(snapshot, nullptr);

    // Make two entries expire while the server is down, so InitializeFromSnapshot skips them
    int expiredEntries = 0;
    for (auto& bucket : *snapshot->mutable_buckets())
    {
        for (auto& entry : *bucket.mutable_entries())
        {
            if (entry.filename() == expiredFile || entry.filename() == expiredLockedFile)
            {
                entry.set_expirytimestamp(static_cast<uint64_t>(time(NULL) - 60));
                expiredEntries++;
            }
        }
    }
    ASSERT_EQ(expiredEntries, 2);

    RESET_CACHE_MANAGER();
    cacheManager.InitializeFromSnapshot(*snapshot);

    // When the scan runs in the background, a download can take the lock for a key before the scan reaches it
    cacheManager.GetAndInitCacheInfo(expiredLockedFile);
    cacheManager.ScanForSnapshotConsistency(*snapshot);

    // The files of the skipped entries are deleted, the loaded entry keeps its file
    ValidateCacheEntryNotExists(expiredFile);
    EXPECT_NE(access(GetCachePath(expiredFile).c_str(), F_OK), 0);
    EXPECT_NE(access(GetCachePath(expiredLockedFile).c_str(), F_OK), 0);
    EXPECT_EQ(access(GetCachePath(validFile).c_str(), F_OK), 0);
    EXPECT_EQ(cacheManager.GetCacheInfo(validFile).m_status, CacheManager::CacheStatus::COMPLETED);
    EXPECT_EQ(cacheManager.m_totalCachedSize.load(), payload.size());

    // The keys can be cached again
    EXPECT_EQ(uploadFile(expiredFile, 0), CacheManager::CommitResult::SUCCESS);
    EXPECT_EQ(uploadFile(expiredLockedFile, 0), CacheManager::CommitResult::SUCCESS);
    EXPECT_EQ(cacheManager.m_totalCachedSize.load(), 3 * payload.size());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, TestParseTimeIntervalString)
{
    uint64_t nValue = CacheManager::GetInstance().ParseTimeIntervalString("1s");
    ASSERT_EQ(1ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("3m15s");
    ASSERT_EQ(195ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("15s3m");
    ASSERT_EQ(195ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("20d15h2m19s");
    ASSERT_EQ(1782139ULL, nValue);

    // Test invalid strings
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("hdsm");
    ASSERT_EQ(0ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("20dh2m12s");
    ASSERT_EQ(0ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("2ms");
    ASSERT_EQ(0ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("hd15m2s");
    ASSERT_EQ(0ULL, nValue);
    nValue = CacheManager::GetInstance().ParseTimeIntervalString("2m?&16s");
    ASSERT_EQ(0ULL, nValue);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, TestAccessTimeUpdates)
{
    std::string fileName = "/test/access";
    uint64_t fileSize = 100;
    time_t expiryTime = 0;
    std::string groupId = "accessGroup";

    AddCacheEntry(fileName, fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileName, fileSize, expiryTime, groupId);

    time_t lastAccessTime = CacheManager::GetInstance().GetCacheInfo(fileName).m_accessTimestamp;
    std::this_thread::sleep_for(std::chrono::seconds(1));
    time_t newAccessTime = CacheManager::GetInstance().GetCacheInfo(fileName).m_accessTimestamp;
    ASSERT_NE(lastAccessTime, newAccessTime);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, TestEviction)
{
    // Take the eviction thread mutex to prevent races
    {
        std::lock_guard<std::mutex> lock(CacheManager::GetInstance().m_mutexEviction);
        RESET_CACHE_MANAGER();
    }

    std::string fileNamePrefix = "/test/eviction";
    uint64_t fileSize = 1024*1024*1024;
    time_t expiryTime = 0;
    std::string groupId = "evictionGroup";

    // Add 5 files to the cache
    for (int i = 0; i < 5; i++)
    {
        AddCacheEntry(fileNamePrefix + std::to_string(i), fileSize, expiryTime, groupId);
        ValidateCacheEntry(fileNamePrefix + std::to_string(i), fileSize, expiryTime, groupId);
        ASSERT_GT(CacheManager::GetInstance().m_totalCachedSize.load(), 0ULL);
    }

    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 5 * fileSize);

    // We have set eviction window=5s and interval=1s via env variables
    // Sleep for an interval < eviction window, and touch all files
    std::this_thread::sleep_for(std::chrono::seconds(3));
    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 5 * fileSize);
    for (int i = 0; i < 5; i++)
    {
        ValidateCacheEntry(fileNamePrefix + std::to_string(i), fileSize, expiryTime, groupId);
    }

    // Sleep for an interval < eviction window, and touch a subset of the files
    std::this_thread::sleep_for(std::chrono::seconds(4));
    ValidateCacheEntry(fileNamePrefix + "1", fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileNamePrefix + "2", fileSize, expiryTime, groupId);

    // Now sleep the remaining seconds left in the eviction window
    std::this_thread::sleep_for(std::chrono::seconds(2));

    //No Eviction should happen as cache size is below threshold
    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 5 * fileSize);

    // Add two more files to the cache, so that the total size exceeds the threshold
    for (int i = 5; i < 7; i++)
    {
        AddCacheEntry(fileNamePrefix + std::to_string(i), fileSize, expiryTime, groupId);
    }

    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 7 * fileSize);

    //Now sleep for another eviction pass to happen
    std::this_thread::sleep_for(std::chrono::seconds(2));

    //Older files should be evicted now as both the size and time threshold are met
    ValidateCacheEntryNotExists(fileNamePrefix + "0");
    ValidateCacheEntry(fileNamePrefix + "1", fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileNamePrefix + "2", fileSize, expiryTime, groupId);
    ValidateCacheEntryNotExists(fileNamePrefix + "3");
    ValidateCacheEntryNotExists(fileNamePrefix + "4");
    ValidateCacheEntry(fileNamePrefix + "5", fileSize, expiryTime, groupId);
    ValidateCacheEntry(fileNamePrefix + "6", fileSize, expiryTime, groupId);

    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 4 * fileSize);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, TestDynamicEviction)
{
    // This test validates the actual bucket iteration logic by directly manipulating
    // access timestamps to create multiple hour buckets
    
    // Take the eviction thread mutex to prevent races
    {
        std::lock_guard<std::mutex> lock(CacheManager::GetInstance().m_mutexEviction);
        RESET_CACHE_MANAGER();
    }

    // Enable dynamic eviction for this test only
    CacheManager::GetInstance().m_bDynamicEvictionEnabled = true;
    CacheManager::GetInstance().m_dEvictionSizeThreshold = 70;
    CacheManager::GetInstance().m_dEvictionSizeTarget = 40; // 40% of cache size limit

    // Configure eviction settings
    CacheManager::GetInstance().SetCacheSizeLimit(1000 * 1024 * 1024); // 1GB limit for this test
    uint64_t fileSize = 200 * 1024 * 1024; // 200MB files
        
    // Create files and directly manipulate their access timestamps to span multiple hours
    time_t baseTime = 1640995200; // Fixed base time
    std::vector<std::string> fileNames;
    
    // Create 4 files with access times in different hour buckets
    for (int i = 0; i < 4; i++)
    {
        std::string fileName = "multi_bucket_file_" + std::to_string(i);
        fileNames.push_back(fileName);
        
        // Add cache entry normally first
        AddCacheEntry(fileName, fileSize, 0, "testGroup");
        
        // Calculate hash bucket for this filename
        size_t bucket = std::hash<std::string>{}(fileName) % NUM_MAPS;
        LOG_INFO("Adding file '{}' to bucket {}", fileName, bucket);
        auto& cacheMap = CacheManager::GetInstance().m_vCacheInfoMap[bucket];
        auto iter = cacheMap.find(fileName);
        ASSERT_NE(iter, cacheMap.end()) << "File should exist in cache";
        
        // Set access time to different hours:
        // File 0: 4 hours ago (oldest) - will be in earliest bucket
        // File 1: 3 hours ago 
        // File 2: 2 hours ago
        // File 3: 1 hour ago (newest) - will be in latest bucket
        iter->second.m_accessTimestamp = baseTime - ((3 - i) * 3600) + 20;
    }
    

    // Now test the dynamic eviction threshold calculation iteration logic
    time_t threshold = CacheManager::GetInstance().CalculateDynamicEvictionThreshold();
    
    // Expected algorithm behavior:
    // Current: 800MB, Target: 40% of 1GB=400MB, Need to evict: 400MB
    // Bucket iteration should accumulate: 200MB + 200MB = 400MB (first 2 buckets)
    // Should stop at second bucket and set threshold = secondBucketTime + 3600
    
    ASSERT_GT(threshold, 0) << "Algorithm should return valid threshold";
    
    // Validate threshold is within reasonable range relative to our test data
    time_t minExpectedThreshold = baseTime - 2 * 3600; //
    time_t maxExpectedThreshold = baseTime - 3600; //
    
    ASSERT_GE(threshold, minExpectedThreshold) << "Threshold should not be older than min";
    ASSERT_LE(threshold, maxExpectedThreshold) << "Threshold should not be newer than max";
    
   
    //sleep for one eviction pass to allow eviction to happen
    std::this_thread::sleep_for(std::chrono::seconds(3));    
    // Validate that the first two files were evicted
    ValidateCacheEntryNotExists(fileNames[0]);
    ValidateCacheEntryNotExists(fileNames[1]);
    ValidateCacheEntry(fileNames[2], fileSize, 0, "testGroup");
    ValidateCacheEntry(fileNames[3], fileSize, 0, "testGroup");
    ASSERT_EQ(CacheManager::GetInstance().m_totalCachedSize.load(), 2 * fileSize);
}
//---------------------------------------------------------------------------------------------------------------------
namespace
{
    // Create the on-disk cache file for an entry, as a completed upload would.
    void WriteCacheFile(const std::string& fileName, uint64_t fileSize)
    {
        std::ofstream file(GetCachePath(fileName), std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(file.is_open());
        const std::string data(fileSize, 'x');
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        ASSERT_TRUE(file.good());
    }

    bool ListContains(const std::list<std::string>& entries, const std::string& fileName)
    {
        return std::find(entries.begin(), entries.end(), fileName) != entries.end();
    }
} // namespace
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, ScanForSnapshotConsistencyRemovesEntriesMissingOnDisk)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string missingTTLFile = "/test/scanConsistency/missingWithTTL";
    const std::string missingGroupFile = "/test/scanConsistency/missingWithGroup";
    const std::string presentFile = "/test/scanConsistency/present";
    const std::string emptyFile = "/test/scanConsistency/empty";
    const std::string groupId = "scanConsistencyGroup";

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    AddCacheEntry(missingTTLFile, 100, 3600, "");
    AddCacheEntry(missingGroupFile, 300, 0, groupId);
    AddCacheEntry(presentFile, 200, 0, groupId);
    AddCacheEntry(emptyFile, 0, 0, "");
    const time_t ttlBucket = cacheManager.GetCacheInfo(missingTTLFile).m_expiryTime;
    ASSERT_GT(ttlBucket, 0);

    // Only the non-empty present file exists on disk; zero-size entries never have a file
    WriteCacheFile(presentFile, 200);

    std::shared_ptr<snapshot::Snapshot> snapshot = cacheManager.TakeSnapshot();
    ASSERT_NE(snapshot, nullptr);
    RESET_CACHE_MANAGER();
    cacheManager.InitializeFromSnapshot(*snapshot);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 600ULL);

    cacheManager.ScanForSnapshotConsistency(*snapshot);

    // Entries whose files are missing are removed from the cache index
    ValidateCacheEntryNotExists(missingTTLFile);
    ValidateCacheEntryNotExists(missingGroupFile);
    // Entries with a file on disk, and zero-size entries, are kept
    ValidateCacheEntry(presentFile, 200, 0, groupId);
    ValidateCacheEntry(emptyFile, 0, 0, "");
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 200ULL);

    // ... and from the TTL and group ID indexes
    const auto& ttlMap = cacheManager.m_vCacheTTLMap[GetHashBucket(missingTTLFile)];
    const auto ttlIter = ttlMap.find(ttlBucket);
    if (ttlIter != ttlMap.end())
    {
        ASSERT_FALSE(ListContains(ttlIter->second, missingTTLFile));
    }

    const auto& groupMap = cacheManager.m_vCacheGroupIDMap[GetHashBucket(groupId)];
    const auto groupIter = groupMap.find(groupId);
    ASSERT_NE(groupIter, groupMap.end());
    ASSERT_FALSE(ListContains(groupIter->second, missingGroupFile));
    ASSERT_TRUE(ListContains(groupIter->second, presentFile));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, ScanForSnapshotConsistencyIgnoresEntriesNotInIndex)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string expiredFile = "/test/scanConsistency/expired";
    const std::string removedFile = "/test/scanConsistency/removed";
    const std::string presentFile = "/test/scanConsistency/present";

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    AddCacheEntry(expiredFile, 100, 3600, "");
    AddCacheEntry(removedFile, 300, 0, "");
    AddCacheEntry(presentFile, 200, 0, "");
    WriteCacheFile(presentFile, 200);

    std::shared_ptr<snapshot::Snapshot> snapshot = cacheManager.TakeSnapshot();
    ASSERT_NE(snapshot, nullptr);

    // Make one entry expired in the snapshot, so InitializeFromSnapshot skips it
    bool foundExpiredEntry = false;
    for (auto& bucket : *snapshot->mutable_buckets())
    {
        for (auto& entry : *bucket.mutable_entries())
        {
            if (entry.filename() == expiredFile)
            {
                entry.set_expirytimestamp(static_cast<uint64_t>(time(NULL) - 60));
                foundExpiredEntry = true;
            }
        }
    }
    ASSERT_TRUE(foundExpiredEntry);

    RESET_CACHE_MANAGER();
    cacheManager.InitializeFromSnapshot(*snapshot);
    ValidateCacheEntryNotExists(expiredFile);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 500ULL);

    // Remove another entry after load, as can happen while a background scan is pending
    ASSERT_TRUE(cacheManager.ResetCacheInfo(removedFile, 300));
    ValidateCacheEntryNotExists(removedFile);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 200ULL);

    cacheManager.ScanForSnapshotConsistency(*snapshot);

    // Entries that are not in the index must not be subtracted from the cached size again
    ValidateCacheEntry(presentFile, 200, 0, "");
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 200ULL);
}
//---------------------------------------------------------------------------------------------------------------------
namespace
{
    // Records what a download writes to the connection
    class RecordingConnection : public MockConnection
    {
    public:
        int Write(char* buffer, int size) override
        {
            m_writes.emplace_back(buffer, static_cast<size_t>(size));
            return size;
        }

        int WriteFinal(char* buffer, int size) override
        {
            m_finalWrites.emplace_back(buffer, static_cast<size_t>(size));
            return size;
        }

        bool Sendfile(int, uint64_t offset, uint64_t length) override
        {
            m_sendfiles.emplace_back(offset, length);
            return true;
        }

        std::vector<std::string> m_writes;
        std::vector<std::string> m_finalWrites;
        std::vector<std::pair<uint64_t, uint64_t>> m_sendfiles;
    };

    // Parses a length-prefixed DownloadResponse written by the server
    cache::DownloadResponse ParseDownloadResponse(std::string message)
    {
        cache::DownloadResponse response;
        if (message.size() < static_cast<size_t>(REQUEST_METADATA_SIZE))
        {
            ADD_FAILURE() << "response too short: " << message.size();
            return response;
        }
        EXPECT_EQ(ConvertBytesToInt(message.data(), REQUEST_METADATA_SIZE), message.size() - REQUEST_METADATA_SIZE);
        EXPECT_TRUE(response.ParseFromString(message.substr(REQUEST_METADATA_SIZE)));
        return response;
    }

    cache::DownloadRequest MakeDownloadRequest(
        const std::string& fileName, uint64_t offset, uint64_t length, bool enableLock = false)
    {
        cache::DownloadRequest request;
        request.set_filename(fileName);
        request.set_offset(offset);
        request.set_length(length);
        request.set_enablelock(enableLock);
        return request;
    }
} // namespace
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, DownloadOfMissingCacheFileReleasesEntrySize)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string fileName = "/test/downloadMissingCacheFile/partial";
    const uint64_t fileSize = 4 * 1024 * 1024;

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    // A completed cache entry whose cache file is missing on disk
    AddCacheEntry(fileName, fileSize, 0, "");
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), fileSize);

    // Partial download of the first 1 MiB
    MockConnection connection;
    ResponseCode responseCode = ResponseCode::NOT_SET;
    std::size_t downloadedSize = 0;
    ASSERT_TRUE(DownloadFile(connection, MakeDownloadRequest(fileName, 0, 1024 * 1024), responseCode, downloadedSize));
    ASSERT_EQ(responseCode, ResponseCode::INVALID_TRANSITION);

    // The entry is removed and its full size is released, not just the requested length
    ValidateCacheEntryNotExists(fileName);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 0ULL);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, DownloadOfMissingCacheFileRepliesNotFound)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const uint64_t fileSize = 4 * 1024 * 1024;

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    for (bool enableLock : {false, true})
    {
        SCOPED_TRACE(enableLock ? "with lock" : "without lock");
        const std::string fileName =
            std::string("/test/downloadMissingCacheFile/notFound/") + (enableLock ? "lock" : "noLock");

        // A completed cache entry whose cache file is missing on disk
        AddCacheEntry(fileName, fileSize, 0, "");

        RecordingConnection connection;
        ResponseCode responseCode = ResponseCode::NOT_SET;
        std::size_t downloadedSize = 1;
        cache::DownloadRequest request = MakeDownloadRequest(fileName, 0, 0, enableLock);
        request.set_requestid("missing-cache-file");

        // The client gets a complete response, so the connection can be reused
        ASSERT_TRUE(DownloadFile(connection, request, responseCode, downloadedSize));
        ASSERT_EQ(responseCode, ResponseCode::INVALID_TRANSITION);
        ASSERT_EQ(downloadedSize, 0U);

        // A single final NOT_FOUND response, without a SUCCESS response before it or file data after it
        ASSERT_TRUE(connection.m_writes.empty());
        ASSERT_TRUE(connection.m_sendfiles.empty());
        ASSERT_EQ(connection.m_finalWrites.size(), 1U);
        const cache::DownloadResponse response = ParseDownloadResponse(connection.m_finalWrites[0]);
        ASSERT_EQ(response.result(), cache::DownloadResponse::NOT_FOUND);
        ASSERT_EQ(response.filesize(), 0U);
        ASSERT_EQ(response.requestid(), "missing-cache-file");

        ValidateCacheEntryNotExists(fileName);
    }
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 0ULL);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, DownloadOfUnopenableCacheFileRepliesInternalError)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string fileName = "/test/downloadUnopenableCacheFile";
    const uint64_t fileSize = 4096;

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    AddCacheEntry(fileName, fileSize, 0, "");

    // A symlink to itself makes open() fail with ELOOP rather than ENOENT, even as root
    const std::string cachePath = GetCachePath(fileName);
    ASSERT_EQ(symlink(cachePath.c_str(), cachePath.c_str()), 0);

    RecordingConnection connection;
    ResponseCode responseCode = ResponseCode::NOT_SET;
    std::size_t downloadedSize = 0;
    ASSERT_TRUE(DownloadFile(connection, MakeDownloadRequest(fileName, 0, 0), responseCode, downloadedSize));
    ASSERT_EQ(responseCode, ResponseCode::INTERNAL_ERROR);

    ASSERT_TRUE(connection.m_writes.empty());
    ASSERT_TRUE(connection.m_sendfiles.empty());
    ASSERT_EQ(connection.m_finalWrites.size(), 1U);
    const cache::DownloadResponse response = ParseDownloadResponse(connection.m_finalWrites[0]);
    ASSERT_EQ(response.result(), cache::DownloadResponse::INTERNAL_ERROR);
    ASSERT_EQ(response.filesize(), 0U);

    // Only a missing cache file removes the entry
    ValidateCacheEntry(fileName, fileSize, 0, "");
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), fileSize);

    unlink(cachePath.c_str());
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, DownloadOfCachedFileSendsResponseThenFile)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string fileName = "/test/downloadCachedFile";
    const uint64_t fileSize = 4096;
    const uint64_t offset = 1024;

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    AddCacheEntry(fileName, fileSize, 0, "");
    {
        std::ofstream cacheFile(GetCachePath(fileName), std::ios::binary);
        cacheFile << std::string(fileSize, 'x');
        ASSERT_TRUE(cacheFile.good());
    }

    RecordingConnection connection;
    ResponseCode responseCode = ResponseCode::NOT_SET;
    std::size_t downloadedSize = 0;
    ASSERT_TRUE(DownloadFile(connection, MakeDownloadRequest(fileName, offset, 0), responseCode, downloadedSize));
    ASSERT_EQ(responseCode, ResponseCode::SUCCESS);
    ASSERT_EQ(downloadedSize, fileSize - offset);

    // The SUCCESS response, then the file data from the requested offset
    ASSERT_TRUE(connection.m_finalWrites.empty());
    ASSERT_EQ(connection.m_writes.size(), 1U);
    const cache::DownloadResponse response = ParseDownloadResponse(connection.m_writes[0]);
    ASSERT_EQ(response.result(), cache::DownloadResponse::SUCCESS);
    ASSERT_EQ(response.filesize(), fileSize - offset);
    ASSERT_EQ(connection.m_sendfiles.size(), 1U);
    ASSERT_EQ(connection.m_sendfiles[0], std::make_pair(offset, fileSize - offset));
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, RemoveCompletedCacheInfoIgnoresMissingAndStartedEntries)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string completedFile = "/test/removeCompletedCacheInfo/completed";
    const std::string startedFile = "/test/removeCompletedCacheInfo/started";
    const std::string missingFile = "/test/removeCompletedCacheInfo/missing";
    const std::string groupId = "removeCompletedCacheInfoGroup";

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();

    AddCacheEntry(completedFile, 100, 0, groupId);
    ASSERT_TRUE(cacheManager.InitCacheInfo(startedFile, true /* ignore lock */, 200));
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 300ULL);

    // Entries that are not in the index or not completed are left alone
    ASSERT_FALSE(cacheManager.RemoveCompletedCacheInfo(missingFile));
    ASSERT_FALSE(cacheManager.RemoveCompletedCacheInfo(startedFile));
    ASSERT_EQ(cacheManager.GetCacheInfo(startedFile).m_status, CacheManager::CacheStatus::STARTED);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 300ULL);

    // A completed entry is removed from the index and the group ID map, and its size is released
    ASSERT_TRUE(cacheManager.RemoveCompletedCacheInfo(completedFile));
    ValidateCacheEntryNotExists(completedFile);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 200ULL);
    const auto& groupMap = cacheManager.m_vCacheGroupIDMap[GetHashBucket(groupId)];
    const auto groupIter = groupMap.find(groupId);
    if (groupIter != groupMap.end())
    {
        ASSERT_EQ(std::find(groupIter->second.begin(), groupIter->second.end(), completedFile),
                  groupIter->second.end());
    }

    // Removing it again is a no-op
    ASSERT_FALSE(cacheManager.RemoveCompletedCacheInfo(completedFile));
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 200ULL);
}
//---------------------------------------------------------------------------------------------------------------------
TEST_F(CacheManagerTest, RemoveCompletedCacheInfoKeepsEntryWithCacheFile)
{
    CacheManager& cacheManager = CacheManager::GetInstance();
    const std::string fileName = "/test/removeCompletedCacheInfo/uploadedAgain";
    const std::string cachePath = GetCachePath(fileName);

    // Hold the eviction thread mutex for the whole test so eviction cannot change the index
    std::lock_guard<std::mutex> evictionLock(cacheManager.m_mutexEviction);
    RESET_CACHE_MANAGER();
    ResetCacheFolder();

    // The file was uploaded again after a download found it missing
    AddCacheEntry(fileName, 100, 0, "");
    std::ofstream(cachePath) << std::string(100, 'x');

    ASSERT_FALSE(cacheManager.RemoveCompletedCacheInfo(fileName));
    ValidateCacheEntry(fileName, 100, 0, "");
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 100ULL);

    // Without the cache file, the entry is removed
    ASSERT_EQ(unlink(cachePath.c_str()), 0);
    ASSERT_TRUE(cacheManager.RemoveCompletedCacheInfo(fileName));
    ValidateCacheEntryNotExists(fileName);
    ASSERT_EQ(cacheManager.m_totalCachedSize.load(), 0ULL);
}
//---------------------------------------------------------------------------------------------------------------------
