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
// Process-level integration tests for the CacheServer exit-handling feature.
// Unlike unittest/ServerLifecycleTest.cpp (which exercises ServerLifecycle in-process),
// these tests launch the real CacheServer binary as a subprocess and verify
// the end-to-end contract:
//   SIGTERM/SIGINT -> reject new work -> finish admitted work -> save final
//   snapshot -> exit, with a forced exit once the configured deadline elapses.
//---------------------------------------------------------------------------------------------------------------------
#include "ProcessTestUtils.h"
#include "Constants.h"
#include "cache.pb.h"
#include "snapshot.pb.h"

#include <arpa/inet.h>
#include <fstream>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
//---------------------------------------------------------------------------------------------------------------------
using namespace std::chrono_literals;
using namespace processtest;
//---------------------------------------------------------------------------------------------------------------------
namespace
{
    constexpr int RequestMetadataSize = 4;

    // Ports and the "server is ready" probe can occasionally lose the bind
    // race against another process on shared CI hardware; retry a bounded
    // number of times with a freshly chosen port pair rather than flaking.
    constexpr int MaxStartupAttempts = 3;

    void ConvertIntToBigEndianBytes(uint64_t source, char* destination, int size)
    {
        for (int i = 0; i < size; ++i)
        {
            int shift = 8 * (size - (i + 1));
            destination[i] = static_cast<char>((source >> shift) & 0xFF);
        }
    }

    uint64_t ConvertBigEndianBytesToInt(const char* data, int size)
    {
        uint64_t result = 0;
        for (int i = 0; i < size; ++i)
        {
            result = (result << 8) | static_cast<uint8_t>(data[i]);
        }
        return result;
    }

    // Minimal raw-socket client for the CacheServer wire protocol: a 4-byte
    // big-endian length prefix followed by a serialized cache::Request, with
    // raw file bytes streamed immediately after for uploads.
    class RawClient
    {
        public:
            RawClient() = default;

            ~RawClient()
            {
                Close();
            }

            RawClient(const RawClient&) = delete;
            RawClient& operator=(const RawClient&) = delete;

            bool Connect(int port)
            {
                m_fd = socket(AF_INET, SOCK_STREAM, 0);
                if (m_fd < 0)
                {
                    return false;
                }

                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port = htons(static_cast<uint16_t>(port));

                if (connect(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
                {
                    Close();
                    return false;
                }

                int flag = 1;
                setsockopt(m_fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
                return true;
            }

            // Sends the length-prefixed serialized Request only (no payload).
            bool SendFramedRequest(const cache::Request& request)
            {
                std::string serialized;
                if (!request.SerializeToString(&serialized))
                {
                    return false;
                }

                char header[RequestMetadataSize];
                ConvertIntToBigEndianBytes(serialized.size(), header, RequestMetadataSize);

                if (!WriteAll(header, sizeof(header)))
                {
                    return false;
                }
                return WriteAll(serialized.data(), serialized.size());
            }

            bool WriteAll(const char* data, size_t size)
            {
                size_t written = 0;
                while (written < size)
                {
                    // MSG_NOSIGNAL prevents a broken-pipe write (e.g. the
                    // server closing the connection during shutdown) from
                    // raising SIGPIPE and killing the whole test binary;
                    // we get an EPIPE error return instead.
                    ssize_t result = send(m_fd, data + written, size - written, MSG_NOSIGNAL);
                    if (result <= 0)
                    {
                        return false;
                    }
                    written += static_cast<size_t>(result);
                }
                return true;
            }

            // Sends a single raw byte without ever completing the 4-byte
            // metadata header. This is enough to make epoll observe EPOLLIN
            // and get the request admitted, while HandleRequest() blocks
            // forever inside ReadBytesToArray() waiting for the rest of the
            // (never-sent) header.
            bool SendPartialHeaderOnly()
            {
                static const char PartialHeader[] = {0x00};
                return WriteAll(PartialHeader, sizeof(PartialHeader));
            }

            // Bounded read of a full framed response; returns false on
            // timeout, short read, or parse failure.
            bool ReadFramedResponse(google::protobuf::Message& outMessage, std::chrono::milliseconds timeout)
            {
                char header[RequestMetadataSize];
                if (!ReadAllBounded(header, sizeof(header), timeout))
                {
                    return false;
                }
                uint64_t bodySize = ConvertBigEndianBytesToInt(header, RequestMetadataSize);

                std::string body(bodySize, '\0');
                if (!ReadAllBounded(&body[0], bodySize, timeout))
                {
                    return false;
                }
                return outMessage.ParseFromString(body);
            }

            bool ReadAllBounded(char* data, size_t size, std::chrono::milliseconds timeout)
            {
                const auto deadline = std::chrono::steady_clock::now() + timeout;
                size_t totalRead = 0;
                while (totalRead < size)
                {
                    auto remaining = deadline - std::chrono::steady_clock::now();
                    if (remaining <= std::chrono::milliseconds(0))
                    {
                        return false;
                    }

                    timeval socketTimeout{};
                    auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
                    socketTimeout.tv_sec = remainingMs.count() / 1000;
                    socketTimeout.tv_usec = (remainingMs.count() % 1000) * 1000;
                    setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &socketTimeout, sizeof(socketTimeout));

                    ssize_t result = read(m_fd, data + totalRead, size - totalRead);
                    if (result <= 0)
                    {
                        return false;
                    }
                    totalRead += static_cast<size_t>(result);
                }
                return true;
            }

            void Close()
            {
                if (m_fd >= 0)
                {
                    close(m_fd);
                    m_fd = -1;
                }
            }

        private:
            int m_fd = -1;
    };
    //-----------------------------------------------------------------------------------------------------------
    // Owns a launched CacheServer child process plus its temp cache
    // directory, retrying the launch with a new ephemeral port pair if the
    // process fails to become ready (e.g. it lost the bind race).
    class CacheServerHarness
    {
        public:
            CacheServerHarness(const std::vector<std::string>& extraEnv, const std::string& testName)
                : m_cacheDir("/tmp/cse_" + testName + "_")
            {
                for (int attempt = 0; attempt < MaxStartupAttempts; ++attempt)
                {
                    m_mainPort = FindFreeTcpPort();
                    m_metricsPort = FindFreeTcpPort();
                    // FindFreeTcpPort() releases its reservation before
                    // returning, so nothing stops the OS from handing back
                    // the same port twice in a row; regenerate until they
                    // differ so the metrics exposer and main listener don't
                    // collide.
                    for (int guard = 0; guard < 10 && m_metricsPort == m_mainPort; ++guard)
                    {
                        m_metricsPort = FindFreeTcpPort();
                    }

                    std::vector<std::string> args = {
                        "--port", std::to_string(m_mainPort),
                        "--cacheRoot", m_cacheDir.Path(),
                        "--sizeLimitBytes", "104857600"};

                    // Deterministic baseline for every CacheServer setting
                    // that has an environment-variable override, so ambient
                    // developer/CI environment variables cannot change test
                    // behavior. Tests opt in to snapshots through extraEnv.
                    std::vector<std::string> env = {
                        "CACHESERVER_METRICS_PORT=" + std::to_string(m_metricsPort),
                        "CACHESERVER_GRACEFUL_SHUTDOWN_ENABLED=true",
                        "CACHESERVER_SNAPSHOT_ENABLED=false",
                        "CACHESERVER_SNAPSHOT_INTERVAL=86400",
                        "CACHESERVER_WAIT_FOR_SNAPSHOT_CONSISTENCY_SCAN=true",
                        "CACHESERVER_HOSTNAME=",
                        "CACHESERVER_EVICTION_ENABLED=false",
                        "CACHESERVER_EVICTION_MAINTAIN_FREE_SPACE=false",
                        "CACHESERVER_USE_ZEROCOPY=0",
                        "CACHESERVER_THREADPOOL_SIZE=4",
                        "CACHESERVER_SOCKET_SNDBUF_SIZE=0",
                        "CACHESERVER_SOCKET_RCVBUF_SIZE=0",
                        "CACHESERVER_TCP_BACKLOG_SIZE=4096"};
                    env.insert(env.end(), extraEnv.begin(), extraEnv.end());

                    // Keep the log inside the cache directory so
                    // ~TempDirectory() reclaims it along with everything
                    // else; it is invaluable when a test flakes in CI.
                    std::string logPath = m_cacheDir.Path() + "/attempt-" + std::to_string(attempt) + ".log";
                    m_logPath = logPath;
                    m_child = std::make_unique<ChildProcess>(CACHESERVER_BINARY_PATH, args, env, logPath);

                    if (WaitForPortOpen(m_mainPort, 5s))
                    {
                        m_ready = true;
                        return;
                    }

                    // Startup failed (likely a lost bind race, or a slow CI
                    // host); tear this attempt down and retry with a new
                    // port pair.
                    m_child.reset();
                }
            }

            bool IsReady() const
            {
                return m_ready;
            }

            int MainPort() const
            {
                return m_mainPort;
            }

            int MetricsPort() const
            {
                return m_metricsPort;
            }

            const std::string& CacheDir() const
            {
                return m_cacheDir.Path();
            }

            // Path of the log file for the attempt that is (or, if startup
            // never succeeded, was last) in use. The underlying file is
            // reclaimed with the rest of the TempDirectory at the end of the
            // test, so callers should capture ReadFileTail(LogPath()) into
            // failure messages rather than relying on the file surviving.
            const std::string& LogPath() const
            {
                return m_logPath;
            }

            ChildProcess& Process()
            {
                return *m_child;
            }

        private:
            TempDirectory m_cacheDir;
            std::unique_ptr<ChildProcess> m_child;
            std::string m_logPath;
            int m_mainPort = -1;
            int m_metricsPort = -1;
            bool m_ready = false;
    };

    // Parses the on-disk snapshot as a snapshot::Snapshot message (matching
    // the plain, non-length-prefixed serialization used by
    // SnapshotManager::LoadSnapshotFromFile) and checks the same fields that
    // loader validates on startup (SnapshotManager.cpp), so a truncated or
    // otherwise corrupt file is caught rather than merely "non-empty".
    ::testing::AssertionResult ValidateSnapshotFile(
        const std::string& path, const std::string& expectedHostname)
    {
        std::ifstream input(path, std::ios::in | std::ios::binary);
        if (!input)
        {
            return ::testing::AssertionFailure() << "snapshot file not found: " << path;
        }

        snapshot::Snapshot parsedSnapshot;
        if (!parsedSnapshot.ParseFromIstream(&input))
        {
            return ::testing::AssertionFailure() << "failed to parse snapshot file as snapshot::Snapshot: " << path;
        }

        if (parsedSnapshot.version() != SNAPSHOT_VERSION)
        {
            return ::testing::AssertionFailure()
                << "snapshot version mismatch: got " << parsedSnapshot.version() << ", expected " << SNAPSHOT_VERSION;
        }

        if (parsedSnapshot.hostname() != expectedHostname)
        {
            return ::testing::AssertionFailure() << "snapshot hostname mismatch: got \"" << parsedSnapshot.hostname()
                                                  << "\", expected \"" << expectedHostname << "\"";
        }

        if (parsedSnapshot.buckets_size() != NUM_MAPS)
        {
            return ::testing::AssertionFailure()
                << "snapshot bucket count mismatch: got " << parsedSnapshot.buckets_size() << ", expected " << NUM_MAPS;
        }

        return ::testing::AssertionSuccess();
    }
} // namespace
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheServerExitHandlingTest, DisabledOrUnsetFlagPreservesLegacySignalHandling)
{
    for (const std::string flag : {
        "CACHESERVER_GRACEFUL_SHUTDOWN_ENABLED",
        "CACHESERVER_GRACEFUL_SHUTDOWN_ENABLED=false"})
    {
        for (const int signalNumber : {SIGTERM, SIGINT})
        {
            SCOPED_TRACE(flag + ", signal=" + std::to_string(signalNumber));
            CacheServerHarness harness(
                {flag, "CACHESERVER_SNAPSHOT_ENABLED=true", "CACHESERVER_HOSTNAME=legacy-shutdown-test"},
                "legacy_shutdown");
            ASSERT_TRUE(harness.IsReady()) << ReadFileTail(harness.LogPath());

            RawClient client;
            ASSERT_TRUE(client.Connect(harness.MainPort()));
            ASSERT_TRUE(client.SendPartialHeaderOnly());
            ASSERT_TRUE(WaitForMetricValueAtLeast(
                harness.MetricsPort(), "cache_server_active_connections", 1, 5s));

            ASSERT_TRUE(harness.Process().SendSignal(signalNumber));
            bool exited = false;
            int exitCode = -1;
            ASSERT_TRUE(harness.Process().WaitForExit(5s, exited, exitCode))
                << ReadFileTail(harness.LogPath());
            EXPECT_FALSE(exited) << "Legacy shutdown should terminate by signal, without draining";
            EXPECT_EQ(exitCode, signalNumber);
            EXPECT_FALSE(std::filesystem::exists(harness.CacheDir() + "/snapshot/current.snapshot"));
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
// SIGTERM should be handled gracefully: the process shuts down cleanly,
// exits with status 0, and (with snapshots enabled) leaves behind a valid
// final snapshot file.
TEST(CacheServerExitHandlingTest, CleanSigTermExitsZeroAndSavesSnapshot)
{
    static const std::string TestHostname = "exit-handling-test-host";
    CacheServerHarness harness(
        {"CACHESERVER_SNAPSHOT_ENABLED=true",
         "CACHESERVER_HOSTNAME=" + TestHostname,
         "CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=10"},
        "clean_sigterm");
    ASSERT_TRUE(harness.IsReady())
        << "CacheServer did not become ready in time. Log:\n"
        << ReadFileTail(harness.LogPath());

    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));

    bool exited = false;
    int exitCode = -1;
    ASSERT_TRUE(harness.Process().WaitForExit(15s, exited, exitCode))
        << "CacheServer did not exit within the shutdown timeout. Log:\n"
        << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited) << "Process was terminated by a signal instead of exiting normally";
    EXPECT_EQ(exitCode, 0);

    const std::string SnapshotFilePath = harness.CacheDir() + "/snapshot/current.snapshot";
    EXPECT_TRUE(ValidateSnapshotFile(SnapshotFilePath, TestHostname))
        << "Expected a valid final snapshot at " << SnapshotFilePath;
}
//---------------------------------------------------------------------------------------------------------------------
// An upload completed during draining must be present in the final snapshot.
TEST(CacheServerExitHandlingTest, InFlightUploadIsIncludedInFinalSnapshot)
{
    static const std::string TestHostname = "drained-upload-test-host";
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=10",
         "CACHESERVER_SNAPSHOT_ENABLED=true",
         "CACHESERVER_HOSTNAME=" + TestHostname}, "in_flight_drain");
    ASSERT_TRUE(harness.IsReady())
        << "CacheServer did not become ready in time. Log:\n"
        << ReadFileTail(harness.LogPath());

    RawClient client;
    ASSERT_TRUE(client.Connect(harness.MainPort()));

    const std::string FileContents = "exit-handling-drain-test-payload";

    cache::Request request;
    auto* uploadRequest = request.mutable_uploadrequest();
    uploadRequest->set_requestid("in-flight-drain-request");
    uploadRequest->set_filename("in-flight-drain-file");
    uploadRequest->set_filesize(FileContents.size());
    uploadRequest->set_ignorelock(true);

    ASSERT_TRUE(client.SendFramedRequest(request));

    // Send only part of the file payload so the request is admitted (and
    // observably in flight via the active-connections gauge) before we send
    // the rest.
    const size_t FirstChunkSize = FileContents.size() / 2;
    ASSERT_TRUE(client.WriteAll(FileContents.data(), FirstChunkSize));

    ASSERT_TRUE(WaitForMetricValueAtLeast(harness.MetricsPort(), "cache_server_active_connections", 1.0, 5s))
        << "Request was not observed as admitted before sending SIGTERM. Log:\n"
        << ReadFileTail(harness.LogPath());

    const std::string SnapshotFilePath = harness.CacheDir() + "/snapshot/current.snapshot";
    ASSERT_FALSE(std::filesystem::exists(SnapshotFilePath));
    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));
    ASSERT_TRUE(WaitForPortClosed(harness.MainPort(), 5s))
        << "Listener did not close after SIGTERM. Log:\n" << ReadFileTail(harness.LogPath());

    // Finish the payload after the shutdown signal has been sent; the
    // in-flight request must still be allowed to complete.
    ASSERT_TRUE(client.WriteAll(FileContents.data() + FirstChunkSize, FileContents.size() - FirstChunkSize));

    cache::UploadResponse response;
    ASSERT_TRUE(client.ReadFramedResponse(response, 10s)) << "Did not receive an UploadResponse before draining";
    EXPECT_EQ(response.result(), cache::UploadResponse::SUCCESS);

    bool exited = false;
    int exitCode = -1;
    ASSERT_TRUE(harness.Process().WaitForExit(15s, exited, exitCode))
        << "CacheServer did not exit after draining the in-flight request. Log:\n"
        << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited);
    EXPECT_EQ(exitCode, 0);

    ASSERT_TRUE(ValidateSnapshotFile(SnapshotFilePath, TestHostname));
    std::ifstream input(SnapshotFilePath, std::ios::binary);
    snapshot::Snapshot finalSnapshot;
    ASSERT_TRUE(finalSnapshot.ParseFromIstream(&input));
    int matchingEntries = 0;
    for (const auto& bucket : finalSnapshot.buckets())
    {
        for (const auto& entry : bucket.entries())
        {
            if (entry.filename() == uploadRequest->filename())
            {
                ++matchingEntries;
                EXPECT_EQ(entry.filesize(), FileContents.size());
            }
        }
    }
    EXPECT_EQ(matchingEntries, 1) << "Drained upload is missing from the final snapshot";
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheServerExitHandlingTest, RejectsNewRequestsWhileDraining)
{
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=10",
         "CACHESERVER_SNAPSHOT_ENABLED=true",
         "CACHESERVER_HOSTNAME=rejected-request-test-host"}, "reject_during_drain");
    ASSERT_TRUE(harness.IsReady()) << ReadFileTail(harness.LogPath());

    RawClient admittedClient;
    ASSERT_TRUE(admittedClient.Connect(harness.MainPort()));
    ASSERT_TRUE(admittedClient.SendPartialHeaderOnly());
    ASSERT_TRUE(WaitForMetricValueAtLeast(harness.MetricsPort(), "cache_server_active_connections", 1.0, 5s))
        << ReadFileTail(harness.LogPath());

    // An idle, already-connected socket must not bypass shutdown admission.
    RawClient idleClient;
    ASSERT_TRUE(idleClient.Connect(harness.MainPort()));
    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));
    ASSERT_TRUE(WaitForPortClosed(harness.MainPort(), 5s)) << ReadFileTail(harness.LogPath());

    RawClient newClient;
    EXPECT_FALSE(newClient.Connect(harness.MainPort()));

    cache::Request request;
    auto* upload = request.mutable_uploadrequest();
    upload->set_requestid("rejected-after-shutdown");
    upload->set_filename("must-not-be-cached");
    upload->set_filesize(0);
    upload->set_ignorelock(true);
    if (idleClient.SendFramedRequest(request))
    {
        cache::UploadResponse response;
        EXPECT_FALSE(idleClient.ReadFramedResponse(response, 200ms))
            << "A new request received a response after shutdown started";
    }

    bool exited = false;
    int exitCode = -1;
    EXPECT_FALSE(harness.Process().WaitForExit(100ms, exited, exitCode))
        << "Server exited without waiting for the admitted request";
    admittedClient.Close();
    ASSERT_TRUE(harness.Process().WaitForExit(15s, exited, exitCode)) << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited);
    EXPECT_EQ(exitCode, 0);

    std::ifstream input(harness.CacheDir() + "/snapshot/current.snapshot", std::ios::binary);
    snapshot::Snapshot finalSnapshot;
    ASSERT_TRUE(finalSnapshot.ParseFromIstream(&input));
    for (const auto& bucket : finalSnapshot.buckets())
    {
        for (const auto& entry : bucket.entries())
        {
            EXPECT_NE(entry.filename(), upload->filename()) << "Rejected request was included in the snapshot";
        }
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheServerExitHandlingTest, FinalSnapshotUsesRemainingShutdownBudget)
{
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=4",
         "CACHESERVER_SNAPSHOT_ENABLED=true",
         "CACHESERVER_HOSTNAME=shared-deadline-test-host"}, "shared_deadline");
    ASSERT_TRUE(harness.IsReady()) << ReadFileTail(harness.LogPath());

    // A FIFO with no reader blocks snapshot output without production test hooks.
    const std::string TempSnapshotPath = harness.CacheDir() + "/snapshot/temp.snapshot";
    ASSERT_EQ(mkfifo(TempSnapshotPath.c_str(), 0600), 0);

    RawClient client;
    ASSERT_TRUE(client.Connect(harness.MainPort()));
    ASSERT_TRUE(client.SendPartialHeaderOnly());
    ASSERT_TRUE(WaitForMetricValueAtLeast(harness.MetricsPort(), "cache_server_active_connections", 1.0, 5s))
        << ReadFileTail(harness.LogPath());

    const auto shutdownStarted = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));
    ASSERT_TRUE(WaitForPortClosed(harness.MainPort(), 1s)) << ReadFileTail(harness.LogPath());
    std::this_thread::sleep_until(shutdownStarted + 2s);
    client.Close();
    ASSERT_TRUE(WaitForLogMessage(harness.LogPath(), "Saving snapshot to temp file:", 1s))
        << "Final snapshot was not attempted with the remaining budget. Log:\n"
        << ReadFileTail(harness.LogPath());

    bool exited = false;
    int exitCode = -1;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        shutdownStarted + 5s - std::chrono::steady_clock::now());
    ASSERT_TRUE(harness.Process().WaitForExit(remaining, exited, exitCode))
        << "Snapshot saving received a fresh deadline instead of the remaining budget. Log:\n"
        << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited);
    EXPECT_NE(exitCode, 0);
    EXPECT_GE(std::chrono::steady_clock::now() - shutdownStarted, 3500ms);
    EXPECT_FALSE(std::filesystem::exists(harness.CacheDir() + "/snapshot/current.snapshot"));
}
//---------------------------------------------------------------------------------------------------------------------
TEST(CacheServerExitHandlingTest, PeriodicSnapshotFailureIsReportedAndRetriedAtNextInterval)
{
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=10",
         "CACHESERVER_SNAPSHOT_ENABLED=true",
         "CACHESERVER_SNAPSHOT_INTERVAL=1",
         "CACHESERVER_HOSTNAME=periodic-failure-test-host"}, "periodic_failure");
    ASSERT_TRUE(harness.IsReady()) << ReadFileTail(harness.LogPath());

    const std::string TempSnapshotPath = harness.CacheDir() + "/snapshot/temp.snapshot";
    ASSERT_TRUE(std::filesystem::create_directory(TempSnapshotPath));
    ASSERT_TRUE(WaitForLogMessage(harness.LogPath(), "Periodic snapshot failed;", 5s))
        << ReadFileTail(harness.LogPath());
    const std::string SnapshotFilePath = harness.CacheDir() + "/snapshot/current.snapshot";
    if (std::filesystem::exists(SnapshotFilePath))
    {
        ASSERT_TRUE(std::filesystem::remove(SnapshotFilePath));
    }
    ASSERT_TRUE(std::filesystem::remove(TempSnapshotPath));
    const auto retryDeadline = std::chrono::steady_clock::now() + 5s;
    while (!std::filesystem::exists(SnapshotFilePath) && std::chrono::steady_clock::now() < retryDeadline)
    {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_TRUE(ValidateSnapshotFile(
        SnapshotFilePath, "periodic-failure-test-host"))
        << "Periodic snapshots did not recover at the next interval. Log:\n" << ReadFileTail(harness.LogPath());

    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));
    bool exited = false;
    int exitCode = -1;
    ASSERT_TRUE(harness.Process().WaitForExit(15s, exited, exitCode)) << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited);
    EXPECT_EQ(exitCode, 0);
}
//---------------------------------------------------------------------------------------------------------------------
// A request that is admitted but never completes its wire protocol (a
// stalled/hung client) must not block shutdown forever: the process should
// force-exit once the configured deadline elapses.
TEST(CacheServerExitHandlingTest, HungRequestForcesDeadlineExit)
{
    constexpr int ShutdownTimeoutSeconds = 2;
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=" + std::to_string(ShutdownTimeoutSeconds)},
        "hung_request_deadline");
    ASSERT_TRUE(harness.IsReady())
        << "CacheServer did not become ready in time. Log:\n"
        << ReadFileTail(harness.LogPath());

    RawClient client;
    ASSERT_TRUE(client.Connect(harness.MainPort()));

    // Fewer bytes than the 4-byte metadata header: enough to trigger EPOLLIN
    // and admission, but the request can never complete.
    ASSERT_TRUE(client.SendPartialHeaderOnly());

    ASSERT_TRUE(WaitForMetricValueAtLeast(harness.MetricsPort(), "cache_server_active_connections", 1.0, 5s))
        << "Hung request was not observed as admitted before sending SIGTERM. Log:\n"
        << ReadFileTail(harness.LogPath());

    const auto shutdownStarted = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.Process().SendSignal(SIGTERM));

    bool exited = false;
    int exitCode = -1;
    ASSERT_TRUE(harness.Process().WaitForExit(
        std::chrono::seconds(ShutdownTimeoutSeconds) + 10s, exited, exitCode))
        << "CacheServer did not force-exit at the shutdown deadline. Log:\n"
        << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited) << "Expected a normal (_Exit) exit status, not signal termination";
    EXPECT_NE(exitCode, 0) << "Forced deadline exit should report a non-zero (failure) status";

    const auto shutdownElapsed = std::chrono::steady_clock::now() - shutdownStarted;
    constexpr auto EarlyExitTolerance = 500ms;
    EXPECT_GE(shutdownElapsed, std::chrono::seconds(ShutdownTimeoutSeconds) - EarlyExitTolerance)
        << "CacheServer exited before the configured shutdown deadline";
}
//---------------------------------------------------------------------------------------------------------------------
// SIGINT must be handled the same way as SIGTERM. This does not repeat the
// full drain/snapshot assertions; it only proves SIGINT is in the blocked
// signal set and triggers the same clean shutdown path.
TEST(CacheServerExitHandlingTest, SigIntTriggersGracefulShutdown)
{
    CacheServerHarness harness(
        {"CACHESERVER_SHUTDOWN_TIMEOUT_SECONDS=10"}, "sigint_parity");
    ASSERT_TRUE(harness.IsReady())
        << "CacheServer did not become ready in time. Log:\n"
        << ReadFileTail(harness.LogPath());

    ASSERT_TRUE(harness.Process().SendSignal(SIGINT));

    bool exited = false;
    int exitCode = -1;
    ASSERT_TRUE(harness.Process().WaitForExit(15s, exited, exitCode))
        << "CacheServer did not exit within the shutdown timeout after SIGINT. Log:\n"
        << ReadFileTail(harness.LogPath());
    EXPECT_TRUE(exited);
    EXPECT_EQ(exitCode, 0);
}
