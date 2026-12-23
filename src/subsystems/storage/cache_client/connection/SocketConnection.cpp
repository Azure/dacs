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

#include "SocketConnection.h"
#include "ConnectionUtils.h"
#include "CommonLogger.h"
#include "StorageLibcApiWrapper.h"
#include "poll.h"
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/tcp.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <string.h>
#include <errno.h>
//---------------------------------------------------------------------------------------------------------------------
using namespace std;
//---------------------------------------------------------------------------------------------------------------------
namespace
{
constexpr uint32_t DEFAULT_TIMEOUT_MIN_MS = 15000;
constexpr uint32_t DEFAULT_TIMEOUT_MAX_MS = 120000;
constexpr uint32_t DEFAULT_TIMEOUT_PER_MB_MS = 2000;

uint32_t ReadTimeoutMillis(const char* name, uint32_t defaultMillis)
{
    const char* text = std::getenv(name);
    if (text == nullptr)
    {
        return defaultMillis;
    }

    uint32_t value = 0;
    const char* end = text + std::strlen(text);
    const auto [parsedEnd, error] = std::from_chars(text, end, value);
    if (error != std::errc{} || parsedEnd != end ||
        value > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        value == 0)
    {
        throw std::invalid_argument(std::string(name) + " must be an integer from 1 to INT_MAX milliseconds");
    }
    return value;
}
}
//---------------------------------------------------------------------------------------------------------------------
uint32_t SocketConnection::socketTimeoutMillisMin = DEFAULT_TIMEOUT_MIN_MS;
uint32_t SocketConnection::socketTimeoutMillisMax = DEFAULT_TIMEOUT_MAX_MS;
uint32_t SocketConnection::socketTimeoutMillisPerMB = DEFAULT_TIMEOUT_PER_MB_MS;
//---------------------------------------------------------------------------------------------------------------------
SocketConnection::TimeoutSettings SocketConnection::ReadTimeoutSettingsFromEnvironment()
{
    const TimeoutSettings settings{
        ReadTimeoutMillis("DACS_SOCKET_TIMEOUT_MIN_MS", DEFAULT_TIMEOUT_MIN_MS),
        ReadTimeoutMillis("DACS_SOCKET_TIMEOUT_MAX_MS", DEFAULT_TIMEOUT_MAX_MS),
        ReadTimeoutMillis("DACS_SOCKET_TIMEOUT_PER_MB_MS", DEFAULT_TIMEOUT_PER_MB_MS)
    };
    if (settings.minMillis > settings.maxMillis)
    {
        throw std::invalid_argument("DACS_SOCKET_TIMEOUT_MIN_MS must not exceed DACS_SOCKET_TIMEOUT_MAX_MS");
    }
    return settings;
}
//---------------------------------------------------------------------------------------------------------------------
void SocketConnection::SetTimeoutSettings(TimeoutSettings settings)
{
    socketTimeoutMillisMin = settings.minMillis;
    socketTimeoutMillisMax = settings.maxMillis;
    socketTimeoutMillisPerMB = settings.millisPerMB;
}
//---------------------------------------------------------------------------------------------------------------------
void SocketConnection::InitializeTimeoutsFromEnvironment()
{
    static const bool initialized = [] {
        const auto settings = ReadTimeoutSettingsFromEnvironment();
        SetTimeoutSettings(settings);
        LOG_INFO("Cache socket timeouts: min={}ms, max={}ms, perMB={}ms",
            socketTimeoutMillisMin, socketTimeoutMillisMax, socketTimeoutMillisPerMB);
        return true;
    }();
    (void)initialized;
}
//---------------------------------------------------------------------------------------------------------------------
/*static*/ int SocketConnection::GetTimeoutMillis(size_t ioSizeInBytes)
{
    InitializeTimeoutsFromEnvironment();
    return static_cast<int>(connectionutils::CalcIoTimeoutMillis(
        static_cast<uint64_t>(ioSizeInBytes),
        static_cast<uint64_t>(socketTimeoutMillisPerMB),
        static_cast<uint64_t>(socketTimeoutMillisMin),
        static_cast<uint64_t>(socketTimeoutMillisMax)));
}
//---------------------------------------------------------------------------------------------------------------------
SocketConnection::SocketConnection(int socketFd)
: m_socketFd(socketFd)
, m_sendAttempted(false)
, m_rcvTimeoutMillis(0)
, m_sndTimeoutMillis(0)
, m_requestBytesWritten(0)
{
    ResetConnection();
}
//---------------------------------------------------------------------------------------------------------------------
SocketConnection::~SocketConnection()
{
    LOG_DEBUG("Close server fd={}", m_socketFd);
    StorageLibcApiWrapper::close(m_socketFd);
}
//---------------------------------------------------------------------------------------------------------------------
int SocketConnection::SendAndFinalize(const char* buffer, uint64_t size)
{
    if (m_sendAttempted)
    {
        LOG_CRITICAL("Remote send already attempted fd={}", GetId());
        return -1;
    }

    m_sendAttempted = true;
    return Send(buffer, size);
}
//---------------------------------------------------------------------------------------------------------------------
int SocketConnection::Send(const char* buffer, uint64_t size)
{
    if (size > static_cast<uint64_t>(std::numeric_limits<int>::max()))
    {
        LOG_ERROR("Socket send size exceeds int return limit: {}", size);
        errno = EOVERFLOW;
        return -1;
    }

    uint64_t totalWritten = 0;
    while (totalWritten < size)
    {
        const size_t bufferLen = static_cast<size_t>(size - totalWritten);
        ssize_t tempWrite;
        if ((tempWrite = TimedWrite(buffer + totalWritten, bufferLen)) > 0)
        {
            totalWritten += static_cast<uint64_t>(tempWrite);
        }
        else 
        {
            LOG_WARN("couldn't complete write to server: fd={}. wrote={} of size={}, error={}, errno={}:{}",
                GetId(), totalWritten, size, tempWrite, errno, strerror(errno));
            return static_cast<int>(totalWritten);
        }
    }

    return static_cast<int>(totalWritten);
}
//---------------------------------------------------------------------------------------------------------------------
int SocketConnection::Receive(char* buffer, uint64_t size)
{
    if (size > static_cast<uint64_t>(std::numeric_limits<int>::max()))
    {
        LOG_ERROR("Socket receive size exceeds int return limit: {}", size);
        errno = EOVERFLOW;
        return -1;
    }
    return static_cast<int>(TimedRead(buffer, static_cast<size_t>(size)));
}
//---------------------------------------------------------------------------------------------------------------------
int SocketConnection::GetId()
{
    return m_socketFd;
}
//---------------------------------------------------------------------------------------------------------------------
bool SocketConnection::IsValidConnection()
{
    if (recv(m_socketFd, NULL, 1, MSG_PEEK | MSG_DONTWAIT) == 0)
    {
        LOG_DEBUG("Found stale fd={}", m_socketFd);
        return false;
    }
    return true;
}
//---------------------------------------------------------------------------------------------------------------------
void SocketConnection::ResetConnection()
{
    m_sendAttempted = false;
    m_requestBytesWritten = 0;
}
//---------------------------------------------------------------------------------------------------------------------
ssize_t SocketConnection::TimedRead(void* buf, size_t nByte)
{
    struct pollfd pollFDs[1];
    memset(pollFDs, 0 , sizeof(pollFDs));
    pollFDs[0].fd = m_socketFd;
    pollFDs[0].events = POLLIN;

    const int timeoutMillis = GetTimeoutMillis(std::max<uint64_t>(nByte, m_requestBytesWritten));
    int pollResult = poll(pollFDs, 1, timeoutMillis);
    if (pollResult == 0)
    {
        LOG_WARN("Timeout reading from server, fd={}, timeoutMillis={}", m_socketFd, timeoutMillis);
        return -1;
    }
    if (pollResult < 0 || pollFDs[0].revents != POLLIN)
    {
        LOG_WARN("Error listening to read event, fd={}, pollResult={}, pollpollFDs[0].revents={}, Result errno: {}:{}",
                 m_socketFd,
                 pollResult,
                 pollFDs[0].revents,
                 errno,
                 strerror(errno));
        return -1;
    }

    if (timeoutMillis != m_rcvTimeoutMillis)
    {
        struct timeval tv;
        tv.tv_sec = timeoutMillis / 1000;
        tv.tv_usec = (timeoutMillis % 1000) * 1000;
        if (setsockopt(m_socketFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
        {
            LOG_WARN("Failed to set SO_RCVTIMEO, fd={}, errno={}:{}", m_socketFd, errno, strerror(errno));
        }
        else
        {
            LOG_DEBUG("Updated SO_RCVTIMEO, fd={}, old={}ms, new={}ms", m_socketFd, m_rcvTimeoutMillis, timeoutMillis);
            m_rcvTimeoutMillis = timeoutMillis;
        }
    }

    return recv(m_socketFd, buf, nByte, 0);
}
//---------------------------------------------------------------------------------------------------------------------
ssize_t SocketConnection::TimedWrite(const void* buf, size_t nByte)
{
    struct pollfd pollFDs[1];
    memset(pollFDs, 0 , sizeof(pollFDs));
    pollFDs[0].fd = m_socketFd;
    pollFDs[0].events = POLLOUT;

    const int socketTimeoutMillis = GetTimeoutMillis(nByte);
    int pollResult = poll(pollFDs, 1, socketTimeoutMillis);
    if (pollResult == 0)
    {
        LOG_WARN("Timeout writing to server, fd={}, timeoutMillis={}", m_socketFd, socketTimeoutMillis);
        return -1;
    }
    if (pollResult < 0)
    {
        LOG_WARN("poll() error before write, fd={}, pollResult={}, errno={}:{}",
                 m_socketFd,
                 pollResult,
                 errno,
                 strerror(errno));
        return -1;
    }

    short re = pollFDs[0].revents;
    // Handle error / hangup conditions first
    if (re & POLLERR)
    {
        LOG_WARN("Socket error flagged before write, fd={}, revents={}, errno={}:{}",
                 m_socketFd,
                 re,
                 errno,
                 strerror(errno));
        return -1;
    }
    if (re & POLLHUP)
    {
        LOG_WARN("Socket hangup before write, fd={}, revents={}, errno={}:{}",
                 m_socketFd,
                 re,
                 errno,
                 strerror(errno));
        return -1;
    }
    if (re & POLLNVAL)
    {
        LOG_WARN("Invalid socket (POLLNVAL) before write, fd={}, revents={}, errno={}:{}",
                 m_socketFd,
                 re,
                 errno,
                 strerror(errno));
        return -1;
    }

    if (!(re & POLLOUT))
    {
        LOG_WARN("POLLOUT not set for write, fd={}, revents={}, errno={}:{}",
                 m_socketFd,
                 re,
                 errno,
                 strerror(errno));
        return -1;
    }

    // Ready to write
    if (socketTimeoutMillis != m_sndTimeoutMillis)
    {        
        struct timeval tv;
        tv.tv_sec = socketTimeoutMillis / 1000;
        tv.tv_usec = (socketTimeoutMillis % 1000) * 1000;
        if (setsockopt(m_socketFd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
        {
            LOG_WARN("Failed to set SO_SNDTIMEO, fd={}, errno={}:{}", m_socketFd, errno, strerror(errno));
        }
        else
        {
            LOG_DEBUG("Updated SO_SNDTIMEO, fd={}, old={}ms, new={}ms", m_socketFd, m_sndTimeoutMillis, socketTimeoutMillis);
            m_sndTimeoutMillis = socketTimeoutMillis;
        }
    }

    uint16_t nAttempts = 0;
    ssize_t written;
    do
    {
        written = send(m_socketFd, buf, nByte, 0);
        nAttempts++;
    }
    while (written < 0 && errno == EINTR && nAttempts < 5);

    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    {
        LOG_WARN("Transient send unavailability after POLLOUT, fd={}, errno={}:{}",
                 m_socketFd,
                 errno,
                 strerror(errno));
    }
    else if (written > 0)
    {
        m_requestBytesWritten += static_cast<uint64_t>(written);
    }

    return written;
}
//---------------------------------------------------------------------------------------------------------------------