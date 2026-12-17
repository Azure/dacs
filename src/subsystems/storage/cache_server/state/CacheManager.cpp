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

#include "CacheManager.h"
#include "Constants.h"
#include "Utils.h"
#include "ConfigUtils.h"
#include "Logger.h"
#include "RequestCompletionGuard.h"
#include "ServerLifecycle.h"
#include <cerrno>
#include "Metrics.h"
#include "ServerLocatorCache.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sstream>
#include <iomanip>
#include <ctime>
//---------------------------------------------------------------------------------------------------------------------
using namespace cache;
using namespace snapshot;
using namespace std;
using namespace std::chrono_literals;
//---------------------------------------------------------------------------------------------------------------------
CacheManager::CacheManager()
: m_cacheSizeLimitBytes(DefaultCacheSizeLimitBytes),
  m_totalCachedSize(0),
  m_vCacheInfoMap(NUM_MAPS),
  m_vCacheInfoMapMutex(NUM_MAPS),
  m_vCacheCommitMutex(NUM_MAPS),
  m_vCacheTTLMap(NUM_MAPS),
  m_ttlWindowSizeSeconds(DefaultCacheTTLWindowSizeSeconds),
  m_bEvictionEnabled(false),
  m_bDynamicEvictionEnabled(false),
  m_bStopEvictionThread(false),
  m_vCacheGroupIDMap(NUM_MAPS),
  m_vCacheGroupIDMapMutex(NUM_MAPS),
  m_stopCleanupThread(false)
{
    InitializeEviction();

    if (m_bEvictionEnabled)
    {
        m_evictionThread = make_unique<thread>([this]() {
            this->EvictionWorker();
        });
    }
}
//---------------------------------------------------------------------------------------------------------------------
CacheManager::~CacheManager()
{
    StopBackgroundWorkers();
}
//---------------------------------------------------------------------------------------------------------------------
CacheManager& CacheManager::GetInstance()
{
    static CacheManager s_instance;
    return s_instance;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::SetCacheSizeLimit(const uint64_t limitCacheSizeBytes)
{
    m_cacheSizeLimitBytes = limitCacheSizeBytes;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::StartCacheCleanupWorker(const uint32_t cacheTTLWindowSizeSeconds)
{
    m_ttlWindowSizeSeconds = cacheTTLWindowSizeSeconds;
    m_cleanupThread = make_unique<thread>([this]() {
        this->CacheCleanupWorker();
    });
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::StopBackgroundWorkers()
{
    std::lock_guard lock(m_backgroundWorkersMutex);
    if (m_backgroundWorkersStopped)
    {
        return;
    }

    if (m_cleanupThread)
    {
        {
            std::lock_guard queueLock(m_mutexQueue);
            m_stopCleanupThread = true;
        }
        m_cvQueue.notify_all();
        m_cleanupThread->join();
    }

    if (m_bEvictionEnabled)
    {
        {
            std::lock_guard evictionLock(m_mutexEviction);
            m_bStopEvictionThread.store(true);
        }
        m_cvEviction.notify_all();
        m_evictionThread->join();
    }

    m_backgroundWorkersStopped = true;
}
//---------------------------------------------------------------------------------------------------------------------
CacheManager::CacheInfo CacheManager::GetAndInitCacheInfo(const std::string& fileName)
{
    CacheInfo prevCacheStatus(CacheStatus::NOTFOUND);
    auto index = GetHashBucket(fileName);

    lock_guard lockGuard(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter == m_vCacheInfoMap[index].end())
    {
        m_vCacheInfoMap[index].insert(make_pair(fileName,
            CacheInfo(0, ::google::protobuf::Map<std::string, std::string>(), CacheStatus::INITIATED, 0, "")));
    }
    else
    {
        // Update access time
        time_t now = time(NULL);
        iter->second.m_accessTimestamp = now;

        // If the previous init happened a while ago, we can reset it for new uploads to proceed
        if (iter->second.m_status == CacheStatus::INITIATED &&
            iter->second.m_initTimestamp + CACHE_INIT_EXPIRY_SECONDS < time(NULL))
        {
            iter->second.m_initTimestamp = now;
            return prevCacheStatus;
        }

        prevCacheStatus = iter->second;
    }

    return prevCacheStatus;
}
//---------------------------------------------------------------------------------------------------------------------
CacheManager::CacheInfo CacheManager::GetCacheInfo(const std::string& fileName)
{
    CacheInfo prevCacheStatus(CacheStatus::NOTFOUND);
    auto index = GetHashBucket(fileName);

    lock_guard lockGuard(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter != m_vCacheInfoMap[index].end())
    {
        iter->second.m_accessTimestamp = time(NULL);
        prevCacheStatus = iter->second;
    }

    return prevCacheStatus;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::InitCacheInfo(const std::string& fileName, bool ignoreLock, uint64_t fileSize)
{
    if (fileSize > 0 && m_totalCachedSize.fetch_add(fileSize) > m_cacheSizeLimitBytes)
    {
        LOG_RARELY(30, WARN, "TotalCachedSize: {}, exceeds limit: {}", m_totalCachedSize, m_cacheSizeLimitBytes);
        m_totalCachedSize.fetch_sub(fileSize);
        return false;
    }

    auto index = GetHashBucket(fileName);
    unique_lock lockCache(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter != m_vCacheInfoMap[index].end())
    {
        if (iter->second.m_status == CacheStatus::COMPLETED)
        {
            // Some other upload for same file has already succeeded, ignore this one.
            LOG_WARN("File already uploaded by another thread: {}", fileName);
            m_totalCachedSize.fetch_sub(fileSize);
            // Update access time
            iter->second.m_accessTimestamp = time(NULL);
            return false;
        }
        iter->second = CacheInfo(CacheStatus::STARTED);
    }
    else
    {
        if (ignoreLock)
        {
            m_vCacheInfoMap[index].insert(make_pair(fileName, CacheInfo(CacheStatus::STARTED)));
        }
        else
        {
            LOG_WARN("Cache not initiated for file: {}", fileName);
            m_totalCachedSize.fetch_sub(fileSize);
            return false;
        }
    }

    return true;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::ResetCacheInfo(const std::string& fileName, uint64_t fileSize)
{
    m_totalCachedSize.fetch_sub(fileSize);

    auto index = GetHashBucket(fileName);
    unique_lock lockCache(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter != m_vCacheInfoMap[index].end())
    {
        if (iter->second.m_status == CacheStatus::COMPLETED)
        {
            // Clear TTLMap entry
            if (iter->second.m_expiryTime != 0)
            {
                auto ttlMapIter = m_vCacheTTLMap[index].find(iter->second.m_expiryTime);
                if (ttlMapIter != m_vCacheTTLMap[index].end())
                {
                    ttlMapIter->second.remove(iter->first);
                }
            }

            // Clear groupIdMap entry
            if (!iter->second.m_groupId.empty())
            {
                auto groupIndex = GetHashBucket(iter->second.m_groupId);
                lock_guard groupIdBucketLock(m_vCacheGroupIDMapMutex[groupIndex]);
                auto groupIdMapIter = m_vCacheGroupIDMap[groupIndex].find(iter->second.m_groupId);
                if (groupIdMapIter != m_vCacheGroupIDMap[groupIndex].end())
                {
                    groupIdMapIter->second.remove(iter->first);
                }
            }
        }

        m_vCacheInfoMap[index].erase(iter);
    }
    
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::AbortCacheUpload(const std::string& fileName, uint64_t fileSize)
{
    m_totalCachedSize.fetch_sub(fileSize);

    auto index = GetHashBucket(fileName);
    lock_guard cacheLock(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter != m_vCacheInfoMap[index].end() && iter->second.m_status != CacheStatus::COMPLETED)
    {
        m_vCacheInfoMap[index].erase(iter);
    }
    else if (iter != m_vCacheInfoMap[index].end())
    {
        LOG_INFO("Skipping cache entry removal for aborted upload '{}': another upload already completed; released {} bytes of upload reservation",
            fileName, fileSize);
    }
}
//---------------------------------------------------------------------------------------------------------------------
CacheManager::CommitResult CacheManager::CommitCacheFile(const std::string& fileName,
    const std::string& tempFilePath, uint64_t fileSize,
    const ::google::protobuf::Map<std::string, std::string>& metadata, uint32_t cacheExpirySeconds,
    const string& groupId)
{
    auto index = GetHashBucket(fileName);
    lock_guard commitLock(m_vCacheCommitMutex[index]);

    {
        lock_guard cacheLock(m_vCacheInfoMapMutex[index]);
        auto iter = m_vCacheInfoMap[index].find(fileName);
        if (iter != m_vCacheInfoMap[index].end() && iter->second.m_status == CacheStatus::COMPLETED)
        {
            m_totalCachedSize.fetch_sub(fileSize);
            iter->second.m_accessTimestamp = time(NULL);
            return CommitResult::FILE_EXISTS;
        }
    }

    if (!tempFilePath.empty())
    {
        const string destFilePath = GetCachePath(fileName);
        const int renameResult = renameat2(
            AT_FDCWD, tempFilePath.c_str(), AT_FDCWD, destFilePath.c_str(), RENAME_NOREPLACE);
        if (renameResult != 0)
        {
            const int renameError = errno;
            LOG_WARN("renameat2(RENAME_NOREPLACE) failed: key='{}', source='{}', destination='{}', return={}, errno={}:{}",
                fileName, tempFilePath, destFilePath, renameResult, renameError, strerror(renameError));
            if (renameError == EEXIST)
            {
                // The FILE_EXISTS response path does not perform abort cleanup.
                AbortCacheUpload(fileName, fileSize);
            }
            // Preserve the syscall error across logging and cleanup.
            errno = renameError;
            return renameError == EEXIST ? CommitResult::FILE_EXISTS : CommitResult::FILE_ERROR;
        }
    }

    if (!UpdateCacheInfoInternal(fileName, fileSize, metadata, cacheExpirySeconds, groupId))
    {
        return CommitResult::FILE_EXISTS;
    }

    return CommitResult::SUCCESS;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::UpdateCacheInfoInternal(const std::string& fileName, uint64_t fileSize,
    const ::google::protobuf::Map<std::string, std::string>& metadata, uint32_t cacheExpirySeconds,
    const string& groupId)
{
    if (cacheExpirySeconds > 0 && !groupId.empty())
    {
        LOG_WARN("Both expiry and groupid should not be set, ignoring expiry. "
                 "filename: {}, expiry: {}, groupid: {}",
                 fileName, cacheExpirySeconds, groupId);
        cacheExpirySeconds = 0;
    }

    time_t expiryTimeBucket = GetExpiryTimeBucket(cacheExpirySeconds);

    auto index = GetHashBucket(fileName);
    unique_lock lockCache(m_vCacheInfoMapMutex[index]);
    auto iter = m_vCacheInfoMap[index].find(fileName);
    if (iter != m_vCacheInfoMap[index].end())
    {
        if (iter->second.m_status == CacheStatus::COMPLETED)
        {
            // Some other upload for same file has already succeeded, ignore this one.
            LOG_WARN("File already uploaded by another thread: {}", fileName);
            m_totalCachedSize.fetch_sub(fileSize);
            iter->second.m_accessTimestamp = time(NULL);
            return false;
        }

        iter->second = CacheInfo(fileSize, metadata, CacheStatus::COMPLETED, expiryTimeBucket, groupId);
    }
    else
    {
        m_vCacheInfoMap[index].insert(make_pair(
            fileName,
            CacheInfo(fileSize, metadata, CacheStatus::COMPLETED, expiryTimeBucket, groupId)));
    }

    if (expiryTimeBucket > 0)
    {
        m_vCacheTTLMap[index][expiryTimeBucket].emplace_back(fileName);
        return true;
    }
    lockCache.unlock();

    if (!groupId.empty())
    {
        auto groupIndex = GetHashBucket(groupId);
        lock_guard groupLockGuard(m_vCacheGroupIDMapMutex[groupIndex]);
        m_vCacheGroupIDMap[groupIndex][groupId].emplace_back(fileName);
    }
   
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
time_t CacheManager::GetExpiryTimeBucket(uint32_t cacheExpirySeconds) const
{
    time_t expiryTimeBucket = 0;
    if (cacheExpirySeconds > 0)
    {
        time_t now = time(NULL);

        // Treat very large expiry values as no expiry, also avoids integer overflow
        if (cacheExpirySeconds >= (UINT32_MAX - now - m_ttlWindowSizeSeconds))
        {
            return 0;
        }

        expiryTimeBucket = now + cacheExpirySeconds;
        expiryTimeBucket = expiryTimeBucket - (expiryTimeBucket % m_ttlWindowSizeSeconds) + m_ttlWindowSizeSeconds;
    }

    return expiryTimeBucket;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::DeleteCacheEntryByGroupID(const std::string& groupId)
{
    if (groupId.empty())
    {
        LOG_WARN("groupid is empty");
        return false;
    }

    // Add groupid entry to the delete queue
    std::lock_guard lockGuard(m_mutexQueue);
    m_groupIdQueue.push(groupId);
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::DeleteCacheEntryByLastAccessTime(const std::string& strLastAccessTime)
{
    time_t lastAccessTime = ParseAndConvertToTime(strLastAccessTime);
    if (lastAccessTime <= 0)
    {
        LOG_WARN("Invalid lastAccessTime: {}", strLastAccessTime);
        return false;
    }
    ServerLifecycle& lifecycle = ServerLifecycle::GetInstance();
    lifecycle.StartWorkForAcceptedRequest();
    try
    {
        std::thread([this, lastAccessTime, &lifecycle]() {
            RequestCompletionGuard requestCompletionGuard(lifecycle);
            EvictByAccessTime(lastAccessTime);
        }).detach();
    }
    catch (const std::system_error& error)
    {
        lifecycle.FinishRequest();
        LOG_ERROR("Failed to start delete-by-last-access worker: {}", error.what());
        return false;
    }
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::DeleteFile(const std::string& filename)
{
    const string filepath = GetCachePath(filename);
    if (remove(filepath.c_str()) == 0)
    {
        LOG_DEBUG("Deleted filename: {}, path: {}", filename, filepath);
    }
    else
    {
        // errno = 2 (file not found) is expected for 0 sized files as we don't create files on disk for them.
        // We can avoid this but requires extra processing for something which is not common. 
        // Will keep this log as WARN to understand how often this happens.
        LOG_WARN("Failed to delete filename: {}, path: {}, errno: {}:{}", filename, filepath, errno, strerror(errno));
    }
}
//---------------------------------------------------------------------------------------------------------------------
shared_ptr<Snapshot> CacheManager::TakeSnapshot() const
{
    LOG_INFO("Taking a snapshot");
    TIMER_START(takeSnapshot);

    shared_ptr<Snapshot> snapshot = make_shared<Snapshot>();
    snapshot->set_version(SNAPSHOT_VERSION);
    snapshot->set_hostname(GetServerHostName());
    int nEntries = 0;

    for (size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
    {
        auto snapshotBucket = snapshot->add_buckets();
        lock_guard lock(m_vCacheInfoMapMutex[bucket]);
        for (auto iter = m_vCacheInfoMap[bucket].begin(); iter != m_vCacheInfoMap[bucket].end(); iter++)
        {
            if (iter->second.m_status != CacheStatus::COMPLETED)
            {
                continue; // Only considering completed uploads for snapshot.
            }

            nEntries++;
            auto fileEntry = snapshotBucket->add_entries();
            fileEntry->set_filename(iter->first);
            fileEntry->set_filesize(iter->second.m_fileSize);
            for (auto metadataIter = iter->second.m_metadata.begin(); metadataIter != iter->second.m_metadata.end(); metadataIter++)
            {
                (*fileEntry->mutable_metadata())[metadataIter->first] = metadataIter->second;
            }

            fileEntry->set_expirytimestamp(static_cast<uint64_t>(iter->second.m_expiryTime));
            fileEntry->set_groupid(iter->second.m_groupId);
            fileEntry->set_accesstimestamp(static_cast<uint64_t>(iter->second.m_accessTimestamp));
        }
    }

    std::unique_lock<std::mutex> groupIDLock(m_mutexQueue);
    std::queue<string> groupIDQueueCopy = m_groupIdQueue;
    groupIDLock.unlock();
    while (!groupIDQueueCopy.empty())
    {
        const string& groupId = groupIDQueueCopy.front();
        groupIDQueueCopy.pop();

        snapshot->add_todeletegroups(groupId);
    }

    // Set save timestamp at the end, this is to ensure that 
    // savetimestamp > accesstimestamp for all files in snapshot
    snapshot->set_savetimestamp(static_cast<uint64_t>(time(NULL)));
    LOG_INFO("Completed taking a snapshot. num entries: {}. toDeleteGroups: {} Snapshot size: {}",
                 nEntries,
                 snapshot->todeletegroups_size(),
                 snapshot->ByteSizeLong());
    TIMER_STOP_AND_LOG(takeSnapshot);
    return snapshot;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::InitializeFromSnapshot(const Snapshot& snapshot)
{
    LOG_INFO("Initializing cache from snapshot");
    TIMER_START(initFromSnapshot);

    int nEntries = 0;
    time_t now = time(NULL);
    unordered_map<string, list<string>> groupIDMapEntries;
    for (int bucket = 0; bucket < snapshot.buckets_size(); bucket++)
    {
        const size_t bucketIndex = static_cast<size_t>(bucket);
        lock_guard lock(m_vCacheInfoMapMutex[bucketIndex]);
        const SnapshotBucket& snapshotBucket = snapshot.buckets(bucket);
        for (int fileIndex = 0; fileIndex < snapshotBucket.entries_size(); fileIndex++)
        {
            if (snapshotBucket.entries(fileIndex).expirytimestamp() > 0 &&
                snapshotBucket.entries(fileIndex).expirytimestamp() < static_cast<uint64_t>(now))
            {
                LOG_INFO("Skipping expired file from snapshot. bucket: {}, filename: {}",
                    bucket,
                    snapshotBucket.entries(fileIndex).filename());
                continue;
            }

            nEntries++;
            const auto& fileEntry = snapshotBucket.entries(fileIndex);

           auto insertedItemIter = m_vCacheInfoMap[bucketIndex].insert(make_pair(fileEntry.filename(),
                CacheInfo(
                    fileEntry.filesize(),
                    fileEntry.metadata(),
                    CacheStatus::COMPLETED,
                    static_cast<time_t>(fileEntry.expirytimestamp()),
                    fileEntry.groupid()))).first;

            time_t accessTimestamp = static_cast<time_t>(fileEntry.accesstimestamp());
            // Backwards compatibility with older snapshots
            // If access timestamp was not available, then all
            // files in the snapshot are given the current time as access time
            // This is not ideal, but better than giving them all 0 as access time
            if (accessTimestamp == 0)
            {
                accessTimestamp = now;
            }

            insertedItemIter->second.m_accessTimestamp = accessTimestamp;

            if (fileEntry.expirytimestamp() > 0)
            {
                m_vCacheTTLMap[bucketIndex][static_cast<time_t>(fileEntry.expirytimestamp())].emplace_back(fileEntry.filename());
            }

            if (!fileEntry.groupid().empty())
            {
                groupIDMapEntries[fileEntry.groupid()].emplace_back(fileEntry.filename());
            }

            m_totalCachedSize.fetch_add(fileEntry.filesize());
        }

        LOG_INFO("Loaded snapshot entries into cache and TTL map for bucket: {}, num bucket entries: {}",
            bucket,
            m_vCacheInfoMap[bucketIndex].size());
    }

    LOG_INFO("Loaded snapshot entries into cache and TTL map. Now Loading into groupID map. num entries: {}, cacheSize: {}",
        nEntries,
        m_totalCachedSize.load());
    for (auto& groupIDMapEntry : groupIDMapEntries)
    {
        auto groupIndex = GetHashBucket(groupIDMapEntry.first);
        lock_guard groupLockGuard(m_vCacheGroupIDMapMutex[groupIndex]);
        m_vCacheGroupIDMap[groupIndex][groupIDMapEntry.first].splice(
            m_vCacheGroupIDMap[groupIndex][groupIDMapEntry.first].end(), groupIDMapEntry.second);
    }

    if (snapshot.todeletegroups_size() > 0)
    {
        std::unique_lock<std::mutex> groupIDLock(m_mutexQueue);
        for (int i = 0; i < snapshot.todeletegroups_size(); i++)
        {
            m_groupIdQueue.push(snapshot.todeletegroups(i));
        }

        LOG_INFO("Loaded snapshot toDeleteGroups into queue. num groups: {}", snapshot.todeletegroups_size());
    }
  
    LOG_INFO("Completed initializing cache from snapshot. num entries: {}", nEntries);
    TIMER_STOP_AND_LOG(initFromSnapshot);
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::ScanForSnapshotConsistency(const Snapshot& snapshot)
{
    LOG_INFO("Started scanning for snapshot consistency");
    TIMER_START(scanForSnapshotConsistency);

    for (int bucket = 0; bucket < snapshot.buckets_size(); bucket++)
    {
        const size_t bucketIndex = static_cast<size_t>(bucket);
        LOG_INFO("Scanning for snapshot consistency bucket: {} started", bucket);

        // Do a readdir to get all files in the cache folder for this bucket on disk
        unordered_set<string> filesOnDisk;
        const std::string& cacheFolderPath = GetCacheFolderPath() + "/" + to_string(bucket);
        DIR* dir = opendir(cacheFolderPath.c_str());
        STORAGE_ASSERT_NOTHROW(dir != NULL, "Failed to open cache folder: {}", cacheFolderPath);

        struct dirent* entry;
        while ((entry = readdir(dir)) != NULL)
        {
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            {
                STORAGE_ASSERT_NOTHROW(
                    entry->d_type == DT_REG,
                    "Unexpected entry type in cache folder: {} name: {}", entry->d_type, entry->d_name);
                filesOnDisk.insert(entry->d_name);
            }
        }

        closedir(dir);
        LOG_INFO("Found {} files on disk for bucket: {}", filesOnDisk.size(), bucket);

        // Get all non-zero size files for this bucket in the snapshot that are in the cache index.
        // Entries that expired before the snapshot was loaded are not in the index, so nothing else would
        // delete their files, and a file left on disk makes every new upload of its key fail with FILE_EXISTS.
        unordered_set<string> filesInSnapshot;
        const SnapshotBucket& snapshotBucket = snapshot.buckets(bucket);
        {
            lock_guard cacheLock(m_vCacheInfoMapMutex[bucketIndex]);
            for (int fileIndex = 0; fileIndex < snapshotBucket.entries_size(); fileIndex++)
            {
                const auto& snapshotEntry = snapshotBucket.entries(fileIndex);
                auto iter = m_vCacheInfoMap[bucketIndex].find(snapshotEntry.filename());
                if (snapshotEntry.filesize() > 0 && iter != m_vCacheInfoMap[bucketIndex].end() &&
                    iter->second.m_status == CacheStatus::COMPLETED)
                {
                    filesInSnapshot.insert(FileNameEncode(snapshotEntry.filename()));
                }
            }
        }

        LOG_INFO("Found {} files in snapshot for bucket: {}", filesInSnapshot.size(), bucket);

        // Delete files on disk not found in snapshot
        int nDeletedFromDisk = 0;
        for (auto& fileOnDisk : filesOnDisk)
        {
            if (filesInSnapshot.find(fileOnDisk) == filesInSnapshot.end())
            {
                LOG_INFO("File on disk not found in snapshot. bucket: {}, filename: {}", bucket, fileOnDisk);
                nDeletedFromDisk++;
                int ret = remove((cacheFolderPath + "/" + fileOnDisk).c_str());
                if (ret != 0)
                {
                    LOG_WARN("Failed to delete file on disk. bucket: {}, filename: {}, errno: {}:{}",
                        bucket,
                        fileOnDisk,
                        errno,
                        strerror(errno));
                }
            }
        }

        LOG_INFO("Deleted {} files on disk not found in snapshot. bucket: {}", nDeletedFromDisk, bucket);

        // Delete from cache index the files present in snapshot but not found on disk.
        // Files on disk are named with the encoded file name, but the cache index, TTL map and
        // group ID map are keyed by the original file name.
        int nDeletedFromCacheIndex = 0;
        unordered_map<string, unordered_set<string>> groupIDMapEntriesToCleanup;
        std::unique_lock lock(m_vCacheInfoMapMutex[bucketIndex]);
        for (int fileIndex = 0; fileIndex < snapshotBucket.entries_size(); fileIndex++)
        {
            const auto& snapshotEntry = snapshotBucket.entries(fileIndex);

            // Zero-size entries are cached without a file on disk
            if (snapshotEntry.filesize() == 0 ||
                filesOnDisk.find(FileNameEncode(snapshotEntry.filename())) != filesOnDisk.end())
            {
                continue;
            }

            // The entry may not be in the index: expired entries are skipped when loading the snapshot,
            // and when this scan runs in the background the entry may have been removed or re-uploaded
            // since. Only remove and account for a completed entry that is still in the index.
            auto cacheInfoIter = m_vCacheInfoMap[bucketIndex].find(snapshotEntry.filename());
            if (cacheInfoIter == m_vCacheInfoMap[bucketIndex].end() ||
                cacheInfoIter->second.m_status != CacheStatus::COMPLETED)
            {
                continue;
            }

            LOG_INFO("File in snapshot not found on disk. bucket: {}, filename: {}", bucket, snapshotEntry.filename());
            nDeletedFromCacheIndex++;

            const CacheInfo& cacheInfo = cacheInfoIter->second;
            if (cacheInfo.m_expiryTime != 0)
            {
                auto ttlMapIter = m_vCacheTTLMap[bucketIndex].find(cacheInfo.m_expiryTime);
                if (ttlMapIter != m_vCacheTTLMap[bucketIndex].end())
                {
                    ttlMapIter->second.remove(cacheInfoIter->first);
                }
            }

            if (!cacheInfo.m_groupId.empty())
            {
                groupIDMapEntriesToCleanup[cacheInfo.m_groupId].insert(cacheInfoIter->first);
            }

            m_totalCachedSize.fetch_sub(cacheInfo.m_fileSize);
            m_vCacheInfoMap[bucketIndex].erase(cacheInfoIter);
        }

        lock.unlock();
        LOG_INFO("Deleted {} files from cache and TTL index not found on disk. bucket: {}", nDeletedFromCacheIndex, bucket);

        int nDeletedFromGroupIDIndex = 0;
        for (auto& groupIDMapEntryToCleanup : groupIDMapEntriesToCleanup)
        {
            auto groupIndex = GetHashBucket(groupIDMapEntryToCleanup.first);
            lock_guard groupLockGuard(m_vCacheGroupIDMapMutex[groupIndex]);
            if (m_vCacheGroupIDMap[groupIndex].find(groupIDMapEntryToCleanup.first) != m_vCacheGroupIDMap[groupIndex].end())
            {
                auto& groupIdMap = m_vCacheGroupIDMap[groupIndex][groupIDMapEntryToCleanup.first];
                auto iter = groupIdMap.begin();
                while (iter != groupIdMap.end())
                {
                    if (groupIDMapEntryToCleanup.second.find(*iter) != groupIDMapEntryToCleanup.second.end())
                    {
                        nDeletedFromGroupIDIndex++;
                        iter = groupIdMap.erase(iter);
                    }
                    else
                    {
                        iter++;
                    }
                }
            }
        }

        LOG_INFO("Deleted {} files from groupID index not found on disk. bucket: {}", nDeletedFromGroupIDIndex, bucket);
        LOG_INFO("Scanning for snapshot consistency bucket: {} completed", bucket);
    }
  
    LOG_INFO("Completed scanning for snapshot consistency");
    TIMER_STOP_AND_LOG(scanForSnapshotConsistency);
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::CacheCleanupWorker()
{
    LOG_INFO("Started CacheCleanupWorker. Sleep timer in seconds: {}", m_ttlWindowSizeSeconds);
    while (!m_stopCleanupThread)
    {
        // wait until timeout or shutdown notification
        std::unique_lock<std::mutex> groupIDLock(m_mutexQueue);
        if (m_cvQueue.wait_for(
            groupIDLock,
            m_ttlWindowSizeSeconds.load() * 1s,
            [this]
            {
                return (this->m_stopCleanupThread == true);
            }) == true)
        {
            break;
        }

        // unlock the mutex for now. We will delete groupIds from queue later after cleaning them up from m_vCacheInfoMap
        // so that they get included in snapshot in case server crashes during metadata cleanup.
        queue<string> groupIDsToCleanup = m_groupIdQueue;
        size_t nGroupIdsToCleanup = m_groupIdQueue.size();
        groupIDLock.unlock();

        // Locator leases are independent of the files stored on this node.
        kvclient::GetServerLocatorCache().PurgeExpired();
        Metrics::UpdateLocatorCounts();

        // Get all the keys to be deleted
        vector<list<string>> filesToDelete(NUM_MAPS);

        // Get all expired keys
        time_t currentTime = time(NULL);
        for (size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
        {
            lock_guard lock(m_vCacheInfoMapMutex[bucket]);
            auto iter = m_vCacheTTLMap[bucket].begin();            
            while (iter != m_vCacheTTLMap[bucket].end())
            {
                if (iter->first <= currentTime)
                {
                    filesToDelete[bucket].splice(filesToDelete[bucket].end(), iter->second);
                    iter = m_vCacheTTLMap[bucket].erase(iter);
                }
                else
                {
                    break;
                }
            }
        }

        // Now include all keys from the groupid map
        while (!groupIDsToCleanup.empty())
        {
            string groupId = groupIDsToCleanup.front();
            groupIDsToCleanup.pop();

            const auto bucket = GetHashBucket(groupId);
            lock_guard lock(m_vCacheGroupIDMapMutex[bucket]);
            auto iter = m_vCacheGroupIDMap[bucket].find(groupId);
            if (iter != m_vCacheGroupIDMap[bucket].end())
            {
                for (auto filename : iter->second)
                {
                    filesToDelete[GetHashBucket(filename)].emplace_back(filename);
                }
                m_vCacheGroupIDMap[bucket].erase(iter);
            }
        }

        // total size of files that will get deleted
        uint64_t deleteFileSize = 0;
        int numFilesDeleted = 0;

        // remove the keys from the main cache map
        for (size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
        {
            lock_guard lock(m_vCacheInfoMapMutex[bucket]);
            for (auto filename : filesToDelete[bucket])
            {
                auto iter = m_vCacheInfoMap[bucket].find(filename);
                if (iter != m_vCacheInfoMap[bucket].end())
                {
                    numFilesDeleted++;
                    deleteFileSize += iter->second.m_fileSize;
                    m_vCacheInfoMap[bucket].erase(iter);
                }
            }
        }

        // Cleanup the deleted groupIds from the queue
        groupIDLock.lock();
        while (nGroupIdsToCleanup > 0)
        {
            nGroupIdsToCleanup--;
            m_groupIdQueue.pop();
        }
        groupIDLock.unlock();

        // updating here before actual deletes to avoid failing new uploads
        m_totalCachedSize.fetch_sub(deleteFileSize);
        LOG_INFO("Delete files. num files: {}, size: {}", numFilesDeleted, deleteFileSize);

        // Now start deleting the files from disk
        for (size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
        {
            for (auto filename : filesToDelete[bucket])
            {
                // In the download path, we gracefully handle the case where cache entry
                // is present in the map, but absent on disk
                DeleteFile(filename);
            }
        }
    }

    LOG_INFO("Shutdown CacheCleanupWorker");
}
//---------------------------------------------------------------------------------------------------------------------
uint64_t CacheManager::ParseTimeIntervalString(const char* timeInterval)
{
    if(timeInterval == nullptr)
    {
        LOG_WARN("Expected non-null time interval string");
        return 0;
    }

    // Time interval string in the format [[0-9]+[d|h|m|s]]+
    char* ptr = (char*)timeInterval;
    uint64_t totalSeconds = 0;
    while(*ptr != '\0')
    {
        char* pEndPtr = nullptr;
        uint64_t nValue = std::strtoul(ptr, &pEndPtr, 10);
        if (pEndPtr == ptr || nValue < 0 )
        {
            LOG_WARN("Invalid time interval string: {}", timeInterval);
            return 0;
        }

        // pEndPtr points to the character after the number
        ptr = pEndPtr;
        switch(*ptr)
        {
            case 'd':
                totalSeconds += (nValue * 86400);
                break;
            case 'h':
                totalSeconds += (nValue * 3600);
                break;
            case 'm':
                totalSeconds += (nValue * 60);
                break;
            case 's':
                totalSeconds += nValue;
                break;
            default:
                LOG_WARN("Invalid time interval string: {}", timeInterval);
                return 0;
        }

        ptr++;
    }

    // Not checking for overflow, uint64_t should be large enough
    return totalSeconds;
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::InitializeEviction()
{
    m_bEvictionEnabled = GetConfigEnvVar("CACHESERVER_EVICTION_ENABLED", false);
    if (m_bEvictionEnabled)
    {
        LOG_INFO("Cache stale items eviction enabled");
    }

    m_bDynamicEvictionEnabled = GetConfigEnvVar("CACHESERVER_EVICTION_MAINTAIN_FREE_SPACE", false);
    if (m_bDynamicEvictionEnabled)
    {
        LOG_INFO("Eviction maintain free space mode enabled");
    }

    const string evictionLastAccessThreshold = GetConfigEnvVar("CACHESERVER_EVICTION_LAST_ACCESS_THRESHOLD", "");
    if (!evictionLastAccessThreshold.empty())
    {
        uint64_t nValue = ParseTimeIntervalString(evictionLastAccessThreshold.c_str());
        if (nValue == 0)
        {
            m_nEvictionLastAccessThresholdSeconds = DefaultEvictionLastAccessThresholdSeconds;
            LOG_WARN("Invalid eviction last access threshold set, using default: {}", m_nEvictionLastAccessThresholdSeconds);
        }
        else
        {
            m_nEvictionLastAccessThresholdSeconds = nValue;
            LOG_INFO("Eviction last access threshold seconds: {}", m_nEvictionLastAccessThresholdSeconds);
        }
    }
    else
    {
        m_nEvictionLastAccessThresholdSeconds = DefaultEvictionLastAccessThresholdSeconds;
        LOG_INFO("Eviction last access threshold seconds not set, using default: {}", m_nEvictionLastAccessThresholdSeconds);
    }

    const string evictionPassFrequency = GetConfigEnvVar("CACHESERVER_EVICTION_PASS_FREQUENCY", "");
    if (!evictionPassFrequency.empty())
    {
        uint64_t nValue = ParseTimeIntervalString(evictionPassFrequency.c_str());
        if (nValue == 0)
        {
            m_nEvictionPassFrequencySeconds = DefaultEvictionPassFrequencySeconds;
            LOG_WARN("Invalid eviction pass frequency set, using default: {}", m_nEvictionPassFrequencySeconds);
        }
        else if (nValue <= std::numeric_limits<uint32_t>::max())
        {
            m_nEvictionPassFrequencySeconds = static_cast<uint32_t>(nValue);
            LOG_INFO("Eviction pass frequency seconds: {}", m_nEvictionPassFrequencySeconds);
        }
        else
        {
            m_nEvictionPassFrequencySeconds = DefaultEvictionPassFrequencySeconds;
            LOG_WARN("Eviction pass frequency exceeds supported range, using default: {}", m_nEvictionPassFrequencySeconds);
        }
    }
    else
    {
        m_nEvictionPassFrequencySeconds = DefaultEvictionPassFrequencySeconds;
        LOG_INFO("Eviction pass frequency seconds not set, using default: {}", m_nEvictionPassFrequencySeconds);
    }

    const string evictionSizeThreshold = GetConfigEnvVar("CACHESERVER_EVICTION_SIZE_THRESHOLD", "");
    if (!evictionSizeThreshold.empty())
    {
        double dValue = std::stod(evictionSizeThreshold);
        if (dValue >= 0 && dValue <= 100)
        {
            m_dEvictionSizeThreshold = dValue;
            LOG_INFO("Eviction size threshold: {} Percent", m_dEvictionSizeThreshold);
        }
        else
        {
            m_dEvictionSizeThreshold = DefaultEvictionSizeThresholdPecentage;
            LOG_WARN("Invalid eviction size threshold set, using default: {} Percent", m_dEvictionSizeThreshold);
        }
    }
    else
    {
        m_dEvictionSizeThreshold = DefaultEvictionSizeThresholdPecentage;
        LOG_INFO("Eviction size threshold not set, using default: {} Percent", m_dEvictionSizeThreshold);
    }

    const string evictionSizeTarget = GetConfigEnvVar("CACHESERVER_EVICTION_SIZE_TARGET", "");
    double defaultEvictionSizeTarget = 0.9 * m_dEvictionSizeThreshold; // Default target is 90% of the threshold
    if (!evictionSizeTarget.empty())
    {
        double dValue = std::stod(evictionSizeTarget);
        if (dValue >= 0.0 && dValue <= 100.0 && (dValue < m_dEvictionSizeThreshold))
        {
            m_dEvictionSizeTarget = dValue;
            LOG_INFO("Eviction size target: {}%", m_dEvictionSizeTarget);
        }
        else
        {
            m_dEvictionSizeTarget = defaultEvictionSizeTarget;   ;
            LOG_WARN("Invalid eviction size target set, using default: {}%", m_dEvictionSizeTarget);
        }
    }
    else
    {
        m_dEvictionSizeTarget = defaultEvictionSizeTarget;
        LOG_INFO("Eviction size target not set, using default: {}%", m_dEvictionSizeTarget);
    }

    const string evictionBucketInterval = GetConfigEnvVar("CACHESERVER_EVICTION_BUCKET_INTERVAL", "");
    if (!evictionBucketInterval.empty())
    {
        uint64_t nValue = ParseTimeIntervalString(evictionBucketInterval.c_str());


        if (nValue == 0 || nValue > MaxEvictionBucketIntervalSeconds)
        {
            m_nEvictionBucketIntervalSeconds = DefaultEvictionBucketIntervalSeconds;
            LOG_WARN("Invalid/too-large eviction bucket interval set ({}), using default: {}s",
                     evictionBucketInterval,
                     m_nEvictionBucketIntervalSeconds);
        }
        else
        {
            m_nEvictionBucketIntervalSeconds = nValue;
            LOG_INFO("Eviction bucket interval seconds: {}", m_nEvictionBucketIntervalSeconds);
        }
    }
    else
    {
        m_nEvictionBucketIntervalSeconds = DefaultEvictionBucketIntervalSeconds;
        LOG_INFO("Eviction bucket interval not set, using default: {}s", m_nEvictionBucketIntervalSeconds);
    }
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::EvictionWorker()
{
    LOG_INFO("Started EvictionWorker. Sleep timer in seconds: {}", m_nEvictionPassFrequencySeconds);
    while (!m_bStopEvictionThread.load())
    {
        // wait until timeout or shutdown notification
        std::unique_lock<std::mutex> evictionLock(m_mutexEviction);
        if (m_cvEviction.wait_for(
            evictionLock,
            m_nEvictionPassFrequencySeconds * 1s,
            [this]
            {
                return (this->m_bStopEvictionThread.load() == true);
            }) == true)
        {
            break;
        }

        //Check if the cache server utilization is below the threshold
        double dCacheServerUtilization = GetCacheServerUtilizationPercentage();
        if(dCacheServerUtilization < m_dEvictionSizeThreshold)
        {
            LOG_INFO("Skipping Eviction, Cache server utilization:{} is below eviction threshold: {}",
                     dCacheServerUtilization,
                     m_dEvictionSizeThreshold);
            continue;
        }

        LOG_INFO("Starting eviction, Cache server utilization:{} is above eviction threshold: {}",
                 dCacheServerUtilization,
                 m_dEvictionSizeThreshold);
        
        time_t evictionThreshold;
        if (m_bDynamicEvictionEnabled)
        {
            // Use dynamic eviction threshold that adapts based on cache size and access patterns
            evictionThreshold = CalculateDynamicEvictionThreshold();
            LOG_INFO("Using dynamic eviction threshold: {}",
                     fmt::streamed(LOG_READABLE_TIME_UTC(evictionThreshold)));
        }
        else
        {
            // Use fixed threshold based on last access time
            time_t now = time(NULL);
            evictionThreshold = m_nEvictionLastAccessThresholdSeconds > static_cast<uint64_t>(now)
                ? 0
                : now - static_cast<time_t>(m_nEvictionLastAccessThresholdSeconds);
            LOG_INFO("Using fixed eviction threshold: {}", 
                     fmt::streamed(LOG_READABLE_TIME_UTC(evictionThreshold)));
        }
        if(evictionThreshold <= 0)
        {
            LOG_WARN("Not a valid eviction threshold, skipping eviction");
            continue;
        }
        EvictByAccessTime(evictionThreshold);
    }
    LOG_INFO("Shutdown EvictionWorker");
}
//---------------------------------------------------------------------------------------------------------------------
void CacheManager::EvictByAccessTime(time_t nEvictionLastAccessTime)
{
    uint64_t nDeleteFileSize = 0;
    int nNumFilesDeleted = 0;
    vector<string> vecFilesToDelete;
    vector<string> vecKVKeysToUnregister; // KV entries to unregister from locator cache
    LOG_INFO("Started evict by access time, Eviction last access time: {}", 
             fmt::streamed(LOG_READABLE_TIME_UTC(nEvictionLastAccessTime)));

    for(size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
    {
        // Each entry in each map points from GroupId -> list of filenames
        vector<unordered_map<string, list<string>>> vecGroupIdFilesToDelete(NUM_MAPS);
        lock_guard lock(m_vCacheInfoMapMutex[bucket]);

        // iter points to a [fileName, CacheInfo] entry
        auto iter = m_vCacheInfoMap[bucket].begin();
        while (iter != m_vCacheInfoMap[bucket].end())
        {
            if(iter->second.m_status == CacheStatus::COMPLETED &&
                ((iter->second.m_accessTimestamp) <= nEvictionLastAccessTime))
            {
                // Need to make sure TTL map and GroupID map are consistent
                // Clear TTL map entry first
                if (iter->second.m_expiryTime != 0)
                {
                    auto ttlMapIter = m_vCacheTTLMap[bucket].find(iter->second.m_expiryTime);
                    if (ttlMapIter != m_vCacheTTLMap[bucket].end())
                    {
                        ttlMapIter->second.remove(iter->first);
                    }
                }

                // Remember this entry for deleting from the groupId map
                if (!iter->second.m_groupId.empty())
                {
                    vecGroupIdFilesToDelete[GetHashBucket(iter->second.m_groupId)]\
                    [iter->second.m_groupId].emplace_back(iter->first);
                }

                // Remove the cache entry
                nNumFilesDeleted++;
                nDeleteFileSize += iter->second.m_fileSize;
                vecFilesToDelete.emplace_back(iter->first);

                // Track KV entries for locator cache unregistration
                if (IsKVCacheEntry(iter->second.m_metadata))
                {
                    vecKVKeysToUnregister.emplace_back(iter->first);
                }

                iter = m_vCacheInfoMap[bucket].erase(iter);
            }
            else
            {
                iter++;
            }
        }

        // Before releasing the cacheInfoMap bucket lock, remove entries
        // from the groupId map buckets, these are two different sets of locks
        // so to minimize the number of times we acquire the GroupIdMapBucketLocks
        // we do it this way, and this also lets us avoid race conditions with
        // request processing threads
        for(size_t groupIdMapBucket = 0; groupIdMapBucket < static_cast<size_t>(NUM_MAPS); groupIdMapBucket++)
        {
            if (vecGroupIdFilesToDelete[groupIdMapBucket].empty())
            {
                continue;
            }

            lock_guard groupIdBucketLock(m_vCacheGroupIDMapMutex[groupIdMapBucket]);
            for (auto& [groupId, filesToDelete] : vecGroupIdFilesToDelete[groupIdMapBucket])
            {
                auto groupIdIter = m_vCacheGroupIDMap[groupIdMapBucket].find(groupId);
                if (groupIdIter != m_vCacheGroupIDMap[groupIdMapBucket].end())
                {
                    for (auto& fileName : filesToDelete)
                    {
                        groupIdIter->second.remove(fileName);
                    }
                }
            }
        }
    }

    m_totalCachedSize.fetch_sub(nDeleteFileSize);
    LOG_INFO("Delete files by access time: {}, num files: {}, size: {}", 
             fmt::streamed(LOG_READABLE_TIME_UTC(nEvictionLastAccessTime)),
             nNumFilesDeleted, 
             nDeleteFileSize);
    for (auto& filename : vecFilesToDelete)
    {
        // In the download path, we gracefully handle the case where cache entry
        // is present in the map, but absent on disk
        DeleteFile(filename);
    }

    // Unregister evicted KV entries from locator cache (fire-and-forget)
    if (!vecKVKeysToUnregister.empty())
    {
        uint32_t nLocalNodeId = kvclient::GetServerLocatorCache().GetNodeId();
        for (const auto& key : vecKVKeysToUnregister)
        {
            kvclient::GetServerLocatorCache().Unregister(key, nLocalNodeId, /*nExpectedGeneration=*/0);
        }
        LOG_INFO("Unregistered {} KV entries from locator cache after eviction",
                 vecKVKeysToUnregister.size());
    }
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::IsKVCacheEntry(const ::google::protobuf::Map<std::string, std::string>& metadata)
{
    return metadata.find("dacs_kv") != metadata.end();
}
//---------------------------------------------------------------------------------------------------------------------
time_t CacheManager::ParseAndConvertToTime(const std::string& dateTimeString) {

    std::stringstream ss(dateTimeString);
    std::tm tm_struct = {};  
    std::locale loc;
    ss.imbue(loc);
    ss >> std::get_time(&tm_struct, "%Y-%m-%dT%H:%M:%S");
    time_t time = std::mktime(&tm_struct);

    return time;
}
//---------------------------------------------------------------------------------------------------------------------
bool CacheManager::GetLastAccessTimeDistribution(
    uint64_t distributionBucketIntervalInSeconds,
    ::google::protobuf::Map<int64_t, uint64_t>& lastAccessTimeDistribution) const
{
    TIMER_START(GetLastAccessTimeDistribution);

    // Initialize the distribution vector
    for (size_t bucket = 0; bucket < static_cast<size_t>(NUM_MAPS); bucket++)
    {
        lock_guard lock(m_vCacheInfoMapMutex[bucket]);
        for (auto& [filename, cacheInfo] : m_vCacheInfoMap[bucket])
        {
            if (cacheInfo.m_status == CacheStatus::COMPLETED)
            {
                long intervalInSeconds = (long)distributionBucketIntervalInSeconds;
                int64_t lastAccessTimeBucket = (cacheInfo.m_accessTimestamp / intervalInSeconds) * intervalInSeconds;
                lastAccessTimeDistribution[lastAccessTimeBucket] += cacheInfo.m_fileSize;
            }
        }
    }

    for (auto it = lastAccessTimeDistribution.begin(); it != lastAccessTimeDistribution.end(); ++it)
    {
        LOG_DEBUG("Last access time: {}, size: {}", 
                  fmt::streamed(LOG_READABLE_TIME_UTC(it->first)),
                  it->second);
    }

    TIMER_STOP_AND_LOG(GetLastAccessTimeDistribution);
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
time_t CacheManager::CalculateDynamicEvictionThreshold()
{
    // Calculate target size to evict: bring utilization down to target percentage
    double currentUtilization = GetCacheServerUtilizationPercentage();
    double targetUtilization = m_dEvictionSizeTarget; 
    uint64_t targetCacheSize = static_cast<uint64_t>(
        static_cast<double>(m_cacheSizeLimitBytes.load()) * targetUtilization / 100.0);
    uint64_t currentCacheSize = m_totalCachedSize.load();
    uint64_t sizeToEvict = 0;
    if (currentCacheSize > targetCacheSize)
    {
        sizeToEvict = currentCacheSize - targetCacheSize;
    }
    else
    {
        LOG_INFO("Current cache size is already below target size, no eviction needed");
        return 0;
    }
    
    LOG_INFO("Dynamic eviction calculation: current={}%, target={}%, currentSize={}, targetSize={}, toEvict={}", 
             currentUtilization, 
             targetUtilization, 
             currentCacheSize, 
             targetCacheSize, 
             sizeToEvict);
    
    // Get access time distribution bucketized at the configured interval
    ::google::protobuf::Map<int64_t, uint64_t> accessTimeDistribution;
    if (!GetLastAccessTimeDistribution(m_nEvictionBucketIntervalSeconds, accessTimeDistribution))
    {
        LOG_WARN("Failed to get access time distribution");
        return 0;
    }
    
    std::map<int64_t, uint64_t> sortedBuckets;
    for (const auto& [timestamp, bucketSize] : accessTimeDistribution)
    {
        sortedBuckets[timestamp] = bucketSize;
    }
    
    // Find the access time threshold that would free up enough space (oldest first)
    uint64_t accumulatedSize = 0;
    time_t evictionThreshold = 0; 
    time_t lastBucketTimestamp = 0;
    
    for (const auto& [timestamp, bucketSize] : sortedBuckets)
    {
        accumulatedSize += bucketSize;
        lastBucketTimestamp = timestamp;
        if (accumulatedSize >= sizeToEvict)
        {
            break;
        }
    }  

    evictionThreshold = lastBucketTimestamp + (time_t)m_nEvictionBucketIntervalSeconds; // round up to include all entries in this bucket

    LOG_INFO("Dynamic eviction threshold calculated: {}, will evict ~{} bytes, bucketIntervalSec={}, sizeToEvict={}", 
             fmt::streamed(LOG_READABLE_TIME_UTC(evictionThreshold)),
             accumulatedSize,
             m_nEvictionBucketIntervalSeconds,
             sizeToEvict);
    
    return evictionThreshold;
}
//---------------------------------------------------------------------------------------------------------------------