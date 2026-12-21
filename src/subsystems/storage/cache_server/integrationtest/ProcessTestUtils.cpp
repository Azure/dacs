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
#include "ProcessTestUtils.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <ftw.h>
#include <netinet/in.h>
#include <regex>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;
//---------------------------------------------------------------------------------------------------------------------
namespace processtest
{
namespace
{
    // Bounded sleep granularity used by every polling loop below.
    constexpr std::chrono::milliseconds PollInterval{20};

    using Clock = std::chrono::steady_clock;

    // Builds the child's environment by inheriting the parent's environment
    // (so dynamic linking via LD_LIBRARY_PATH, PATH, etc. keeps working) and
    // overlaying/appending the test-supplied "KEY=VALUE" overrides.
    std::vector<std::string> BuildChildEnvironment(const std::vector<std::string>& overrides)
    {
        auto keyOf = [](const std::string& entry) {
            auto pos = entry.find('=');
            return pos == std::string::npos ? entry : entry.substr(0, pos);
        };

        std::vector<std::string> result;
        for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry)
        {
            result.emplace_back(*entry);
        }

        for (const auto& override : overrides)
        {
            const std::string overrideKey = keyOf(override);
            auto it = std::find_if(result.begin(), result.end(), [&](const std::string& existing) {
                return keyOf(existing) == overrideKey;
            });
            if (override.find('=') == std::string::npos)
            {
                if (it != result.end())
                {
                    result.erase(it);
                }
            }
            else if (it != result.end())
            {
                *it = override;
            }
            else
            {
                result.push_back(override);
            }
        }
        return result;
    }
} // namespace
//---------------------------------------------------------------------------------------------------------------------
int FindFreeTcpPort()
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
    {
        throw std::runtime_error(std::string("socket() failed: ") + strerror(errno));
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);

    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        int err = errno;
        close(sock);
        throw std::runtime_error(std::string("bind() failed: ") + strerror(err));
    }

    socklen_t addrLen = sizeof(addr);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0)
    {
        int err = errno;
        close(sock);
        throw std::runtime_error(std::string("getsockname() failed: ") + strerror(err));
    }

    int port = ntohs(addr.sin_port);
    close(sock);
    return port;
}
//---------------------------------------------------------------------------------------------------------------------
bool WaitForPortOpen(int port, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0)
        {
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port));

        int result = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        close(sock);
        if (result == 0)
        {
            return true;
        }

        std::this_thread::sleep_for(PollInterval);
    }
    return false;
}
//---------------------------------------------------------------------------------------------------------------------
bool WaitForPortClosed(int port, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0)
        {
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port));
        const int result = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        const int error = errno;
        close(sock);
        if (result < 0)
        {
            return error == ECONNREFUSED;
        }
        std::this_thread::sleep_for(PollInterval);
    }
    return false;
}
//---------------------------------------------------------------------------------------------------------------------
bool WaitForLogMessage(
    const std::string& path, const std::string& message, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        if (ReadFileTail(path).find(message) != std::string::npos)
        {
            return true;
        }
        std::this_thread::sleep_for(PollInterval);
    }
    return false;
}
//---------------------------------------------------------------------------------------------------------------------
bool WaitForMetricValueAtLeast(
    int metricsPort, const std::string& metricName, double minValue, std::chrono::milliseconds timeout)
{
    // Matches Prometheus text-exposition lines for this metric with or
    // without a label set, e.g.:
    //   cache_server_active_connections 1
    //   cache_server_active_connections{instance="host"} 1
    const std::regex metricLinePattern(
        "^" + metricName + R"((\{[^}]*\})?\s+([0-9eE+.\-]+)\s*$)");

    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock >= 0)
        {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<uint16_t>(metricsPort));

            // Cap the connect+read attempt itself so a single wedged probe
            // cannot exceed the overall deadline by more than PollInterval.
            timeval socketTimeout{};
            socketTimeout.tv_sec = 0;
            socketTimeout.tv_usec = static_cast<int>(PollInterval.count()) * 1000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &socketTimeout, sizeof(socketTimeout));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &socketTimeout, sizeof(socketTimeout));

            if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
            {
                static const char Request[] = "GET /metrics HTTP/1.0\r\n\r\n";
                if (write(sock, Request, sizeof(Request) - 1) > 0)
                {
                    std::string response;
                    char buffer[4096];
                    ssize_t bytesRead;
                    while ((bytesRead = read(sock, buffer, sizeof(buffer))) > 0)
                    {
                        response.append(buffer, static_cast<size_t>(bytesRead));
                    }

                    std::istringstream lines(response);
                    std::string line;
                    while (std::getline(lines, line))
                    {
                        // Body lines may retain a trailing '\r' from the
                        // HTTP response; strip it before matching.
                        if (!line.empty() && line.back() == '\r')
                        {
                            line.pop_back();
                        }

                        std::smatch match;
                        if (std::regex_match(line, match, metricLinePattern))
                        {
                            try
                            {
                                if (std::stod(match[2].str()) >= minValue)
                                {
                                    close(sock);
                                    return true;
                                }
                            }
                            catch (const std::exception&)
                            {
                                // Malformed numeric field; treat as no match
                                // and keep polling.
                            }
                        }
                    }
                }
            }
            close(sock);
        }

        std::this_thread::sleep_for(PollInterval);
    }
    return false;
}
//---------------------------------------------------------------------------------------------------------------------
std::string ReadFileTail(const std::string& path, std::size_t maxBytes)
{
    std::ifstream file(path, std::ios::in | std::ios::binary);
    if (!file)
    {
        return {};
    }

    file.seekg(0, std::ios::end);
    const auto fileSize = static_cast<std::streamoff>(file.tellg());
    const auto startOffset =
        fileSize > static_cast<std::streamoff>(maxBytes) ? fileSize - static_cast<std::streamoff>(maxBytes) : 0;
    file.seekg(startOffset, std::ios::beg);

    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}
//---------------------------------------------------------------------------------------------------------------------
namespace
{
    int RemoveEntry(const char* path, const struct stat*, int, struct FTW*)
    {
        return remove(path);
    }
} // namespace
//---------------------------------------------------------------------------------------------------------------------
TempDirectory::TempDirectory(const std::string& prefix)
{
    std::string tmpl = prefix + "XXXXXX";
    std::vector<char> buffer(tmpl.begin(), tmpl.end());
    buffer.push_back('\0');

    if (mkdtemp(buffer.data()) == nullptr)
    {
        throw std::runtime_error(std::string("mkdtemp() failed: ") + strerror(errno));
    }
    m_path = buffer.data();
}
//---------------------------------------------------------------------------------------------------------------------
TempDirectory::~TempDirectory()
{
    if (!m_path.empty())
    {
        nftw(m_path.c_str(), RemoveEntry, 16, FTW_DEPTH | FTW_PHYS);
    }
}
//---------------------------------------------------------------------------------------------------------------------
ChildProcess::ChildProcess(const std::string& executablePath,
    const std::vector<std::string>& args,
    const std::vector<std::string>& env,
    const std::string& logFilePath)
{
    // posix_spawn() avoids the classic fork()-in-a-multithreaded-process
    // pitfalls entirely: there is no window where child-only code runs with
    // a partially-materialized heap/allocator state (this repo has already
    // hit fork() trouble under Ubuntu 24.04's gtest; see the
    // DISABLED_CrashWhileTakingSnapshot comment in SnapshotManagerTest.cpp).
    // All argv/envp construction below happens in the parent, well before
    // any process is created.
    const std::vector<std::string> childEnv = BuildChildEnvironment(env);

    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(executablePath.c_str()));
    for (const auto& arg : args)
    {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    std::vector<char*> envp;
    for (const auto& entry : childEnv)
    {
        envp.push_back(const_cast<char*>(entry.c_str()));
    }
    envp.push_back(nullptr);

    // RAII guards so posix_spawn_file_actions_destroy()/posix_spawnattr_destroy()
    // run exactly once, and only if the underlying object was actually
    // initialized (destroying it otherwise is undefined behavior).
    struct FileActionsGuard
    {
        posix_spawn_file_actions_t value{};
        bool initialized = false;
        ~FileActionsGuard()
        {
            if (initialized)
            {
                posix_spawn_file_actions_destroy(&value);
            }
        }
    } fileActionsGuard;
    struct SpawnAttrGuard
    {
        posix_spawnattr_t value{};
        bool initialized = false;
        ~SpawnAttrGuard()
        {
            if (initialized)
            {
                posix_spawnattr_destroy(&value);
            }
        }
    } spawnAttrGuard;

    auto checkOrThrow = [](int rc, const char* what) {
        if (rc != 0)
        {
            throw std::runtime_error(std::string(what) + " failed: " + strerror(rc));
        }
    };

    checkOrThrow(posix_spawn_file_actions_init(&fileActionsGuard.value), "posix_spawn_file_actions_init()");
    fileActionsGuard.initialized = true;
    checkOrThrow(posix_spawnattr_init(&spawnAttrGuard.value), "posix_spawnattr_init()");
    spawnAttrGuard.initialized = true;

    // Truncate/create the log file and redirect the child's stdout/stderr to
    // it; posix_spawn_file_actions apply inside the (async-signal-safe)
    // implementation, not in caller-supplied code, so this is safe.
    checkOrThrow(
        posix_spawn_file_actions_addopen(
            &fileActionsGuard.value, STDOUT_FILENO, logFilePath.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644),
        "posix_spawn_file_actions_addopen()");
    checkOrThrow(
        posix_spawn_file_actions_adddup2(&fileActionsGuard.value, STDOUT_FILENO, STDERR_FILENO),
        "posix_spawn_file_actions_adddup2()");

    // POSIX_SPAWN_SETPGROUP with a target pgid of 0 makes the new process
    // its own process-group leader as an atomic part of process creation,
    // so there is no window (as there would be with a child-side setpgid())
    // in which the destructor's group-wide kill() could miss it.
    checkOrThrow(posix_spawnattr_setpgroup(&spawnAttrGuard.value, 0), "posix_spawnattr_setpgroup()");
    checkOrThrow(
        posix_spawnattr_setflags(&spawnAttrGuard.value, POSIX_SPAWN_SETPGROUP), "posix_spawnattr_setflags()");

    pid_t pid = -1;
    int spawnResult = posix_spawn(
        &pid, executablePath.c_str(), &fileActionsGuard.value, &spawnAttrGuard.value, argv.data(), envp.data());

    if (spawnResult != 0)
    {
        throw std::runtime_error(std::string("posix_spawn() failed: ") + strerror(spawnResult));
    }

    m_pid = pid;
}
//---------------------------------------------------------------------------------------------------------------------
ChildProcess::~ChildProcess()
{
    if (m_pid <= 0 || m_reaped)
    {
        return;
    }

    // Kill the whole process group, not just the direct child, so nothing
    // it may have spawned survives the test. POSIX_SPAWN_SETPGROUP made the
    // child its own group leader atomically at spawn time, so -m_pid should
    // always be a valid group id; fall back to signalling the pid directly
    // in the unexpected case that group signalling reports no such process
    // group (e.g. it already exited and the group was reclaimed).
    if (kill(-m_pid, SIGKILL) != 0)
    {
        kill(m_pid, SIGKILL);
    }

    // Bounded reap: never call a blocking waitpid() here.
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline)
    {
        int status = 0;
        pid_t result = waitpid(m_pid, &status, WNOHANG);
        if (result == m_pid || (result < 0 && errno == ECHILD))
        {
            return;
        }
        std::this_thread::sleep_for(PollInterval);
    }
}
//---------------------------------------------------------------------------------------------------------------------
bool ChildProcess::SendSignal(int signalNumber) const
{
    if (m_pid <= 0)
    {
        return false;
    }
    return kill(m_pid, signalNumber) == 0;
}
//---------------------------------------------------------------------------------------------------------------------
bool ChildProcess::WaitForExit(std::chrono::milliseconds timeout, bool& outExited, int& outExitCode)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        int status = 0;
        pid_t result = waitpid(m_pid, &status, WNOHANG);
        if (result == m_pid)
        {
            m_reaped = true;
            outExited = WIFEXITED(status);
            outExitCode = outExited ? WEXITSTATUS(status) : WTERMSIG(status);
            return true;
        }
        if (result < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return false;
        }
        std::this_thread::sleep_for(PollInterval);
    }
    return false;
}
} // namespace processtest
