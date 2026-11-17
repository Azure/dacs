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
// Small process/socket helpers used by the CacheServer exit-handling process
// tests (see CacheServerExitHandlingTest.cpp). These launch the real
// CacheServer binary as a subprocess, so every wait here is bounded and every
// resource (child process, temp directory) is reclaimed via RAII, even if an
// assertion fails partway through a test.
//---------------------------------------------------------------------------------------------------------------------
#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>
//---------------------------------------------------------------------------------------------------------------------
namespace processtest
{
// Reserves an ephemeral TCP port on loopback by binding to port 0, reading
// back the OS-assigned port, and closing the socket. This is inherently a
// "reserve and hope" pattern: another process could bind the same port
// before the child starts. Callers should retry child startup with a freshly
// selected port if the child fails to become ready.
int FindFreeTcpPort();

// Polls (with bounded total wait) until a TCP connect() to 127.0.0.1:port
// succeeds, or the deadline elapses. Each successful probe connection is
// closed immediately without sending data.
bool WaitForPortOpen(int port, std::chrono::milliseconds timeout);

// Waits until the listener refuses connections, so tests observe shutdown
// before sending more work or finishing an admitted request.
bool WaitForPortClosed(int port, std::chrono::milliseconds timeout);

// Polls (bounded) an HTTP GET of /metrics on the given port until the named
// Prometheus metric (matched by name only; any label set, including none, is
// accepted) reports a numeric value >= minValue, or the deadline elapses.
// Used to synchronize on server-observable state (e.g. an admitted
// connection) instead of sleeping for an arbitrary duration or assuming a
// specific (possibly absent) label set.
bool WaitForMetricValueAtLeast(
    int metricsPort, const std::string& metricName, double minValue, std::chrono::milliseconds timeout);

// Reads up to the last maxBytes of a file (typically a child process's log)
// for inclusion in a test failure message. Returns an empty string if the
// file cannot be opened. Intended so a failure is diagnosable directly from
// the test output even though the log file itself is removed along with the
// rest of its TempDirectory at the end of the test.
std::string ReadFileTail(const std::string& path, std::size_t maxBytes = 8192);

bool WaitForLogMessage(
    const std::string& path, const std::string& message, std::chrono::milliseconds timeout);

// RAII temporary directory. Removed recursively on destruction.
class TempDirectory
{
    public:
        explicit TempDirectory(const std::string& prefix);
        ~TempDirectory();

        TempDirectory(const TempDirectory&) = delete;
        TempDirectory& operator=(const TempDirectory&) = delete;

        const std::string& Path() const
        {
            return m_path;
        }

    private:
        std::string m_path;
};
//---------------------------------------------------------------------------------------------------------------------
// RAII wrapper around a posix_spawn()-launched child process. The child is
// placed in its own process group (atomically, as part of spawning) so a
// SIGKILL sent by the destructor (or explicit cleanup) cannot leave
// grandchildren running. stdout/stderr are redirected to logFilePath so
// failures are diagnosable from CI logs (see also ReadFileTail() above,
// which lets a failing assertion surface the log contents directly, since
// the file itself is removed with its TempDirectory at test end).
class ChildProcess
{
    public:
        // env entries are "KEY=VALUE" overrides or bare "KEY" strings to unset.
        ChildProcess(const std::string& executablePath,
            const std::vector<std::string>& args,
            const std::vector<std::string>& env,
            const std::string& logFilePath);
        ~ChildProcess();

        ChildProcess(const ChildProcess&) = delete;
        ChildProcess& operator=(const ChildProcess&) = delete;

        pid_t Pid() const
        {
            return m_pid;
        }

        bool SendSignal(int signalNumber) const;

        // Bounded poll for exit. On success, sets outExited (WIFEXITED), and
        // when outExited is true, outExitCode is set from WEXITSTATUS.
        // Returns false if the process is still running when the deadline
        // elapses.
        bool WaitForExit(std::chrono::milliseconds timeout, bool& outExited, int& outExitCode);

    private:
        pid_t m_pid = -1;
        bool m_reaped = false;
};
} // namespace processtest
