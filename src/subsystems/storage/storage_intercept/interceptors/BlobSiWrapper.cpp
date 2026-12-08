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

/*
 * Azure Blob Cache Provider — Storage Intercept Wrapper
 *
 * Implements the blob_read() contract for Azure Blob cache providers.
 * Internally uses DACS's SI_open/SI_pread/SI_close C API to serve
 * cached blob data through the DACS distributed caching system.
 *
 * DACS handles cache misses internally — on a miss it fetches from
 * Azure Blob Storage, populates the cache, and returns the data.
 *
 * The __attribute__((constructor)) function auto-generates the SI config
 * on first load (dlopen), so no manual config is needed.
 */

#include <cerrno>
#include <cstdint>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "CacheClientInterface.h"
#include "ContentHandler.h"
#include "StorageInterceptConstants.h"
#include "StorageInterceptLogger.h"

namespace
{

constexpr const char* DEFAULT_CACHE_PORT = "9065";

// Aligned with RunAI Model Streamer's RUNAI_STREAMER_CHUNK_BYTESIZE
// (default 8 MiB, minimum 5 MiB for object storage).
// Must also be a multiple of FileData::BufferAlignmentSize (512 bytes) for StreamingClient.
constexpr uint32_t DEFAULT_STREAMING_CHUNK_SIZE = 8 * 1024 * 1024;
constexpr uint32_t MIN_STREAMING_CHUNK_SIZE = 5 * 1024 * 1024;
constexpr uint32_t STREAMING_CHUNK_ALIGNMENT = 512;

// Resolve SI streamingChunkSize from RUNAI_STREAMER_CHUNK_BYTESIZE (default 8 MiB).
// Note: explicit SI_streamingChunkSize still takes precedence in StorageInterceptConfig::LoadFromEnvVariables().
uint32_t get_streaming_chunk_size()
{
    const char* val = secure_getenv("RUNAI_STREAMER_CHUNK_BYTESIZE");
    if (!val || val[0] == '\0')
    {
        return DEFAULT_STREAMING_CHUNK_SIZE;
    }

    if (val[0] < '0' || val[0] > '9')
    {
        LOG_WARN(
            "blob_read: invalid RUNAI_STREAMER_CHUNK_BYTESIZE='{}', using default {}",
            val,
            DEFAULT_STREAMING_CHUNK_SIZE);
        return DEFAULT_STREAMING_CHUNK_SIZE;
    }

    errno = 0;
    char* end = nullptr;
    unsigned long long parsed = strtoull(val, &end, 10);
    if (errno == ERANGE || end == val || *end != '\0' || parsed == 0 ||
        parsed > std::numeric_limits<uint32_t>::max())
    {
        LOG_WARN(
            "blob_read: invalid RUNAI_STREAMER_CHUNK_BYTESIZE='{}', using default {}",
            val,
            DEFAULT_STREAMING_CHUNK_SIZE);
        return DEFAULT_STREAMING_CHUNK_SIZE;
    }

    if (parsed < MIN_STREAMING_CHUNK_SIZE)
    {
        LOG_INFO(
            "blob_read: RUNAI_STREAMER_CHUNK_BYTESIZE={} is below 5 MiB minimum, clamping streamingChunkSize to {}",
            parsed,
            MIN_STREAMING_CHUNK_SIZE);
        return MIN_STREAMING_CHUNK_SIZE;
    }

    if (parsed % STREAMING_CHUNK_ALIGNMENT != 0)
    {
        LOG_WARN(
            "blob_read: RUNAI_STREAMER_CHUNK_BYTESIZE={} is not a multiple of {} bytes, using default {}",
            parsed,
            STREAMING_CHUNK_ALIGNMENT,
            DEFAULT_STREAMING_CHUNK_SIZE);
        return DEFAULT_STREAMING_CHUNK_SIZE;
    }

    return static_cast<uint32_t>(parsed);
}

// Cache mount path — where DACS exposes cached blobs
std::string get_mount_path()
{
    const char* path = getenv("STORAGE_INTCPT_MOUNT_PATH");
    return path ? path : "/mnt/cache";
}

static void set_error(char* error_buf, size_t error_buf_size, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void set_error(char* error_buf, size_t error_buf_size, const char* fmt, ...)
{
    if (error_buf && error_buf_size > 0)
    {
        va_list args;
        va_start(args, fmt);
        vsnprintf(error_buf, error_buf_size, fmt, args);
        va_end(args);
    }
}

} // anonymous namespace

// ABI version — allows the loader to reject incompatible library versions
extern "C" __attribute__((visibility("default")))
uint32_t cache_abi_version(void)
{
    return 1;
}

/*
 * Generate SI config file with auth, performance tuning, and cache discovery.
 *
 * Returns true on success, false on error (missing credentials, fopen failure, etc.).
 * Extracted from the constructor so it can be called from unit tests.
 *
 * Note: SI's config system reads config keys from file — raw AZURE_* env vars are not
 * consumed directly by SI auth code. This wrapper maps process env into SI config format
 * so that SI's BlobAuthTokenProvider can consume them. Writing env-sourced values to
 * config is required (not redundant) because SI expects config-file keys, not env vars.
 */
extern "C" __attribute__((visibility("default")))
bool generate_si_config(const char* config_path)
{
    using namespace StorageInterceptConstants;

    int fd = open(
        config_path,
        O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_RDWR,
        0600);
    const bool created = fd >= 0;
    if (fd < 0 && errno == EEXIST)
    {
        fd = open(config_path, O_NOFOLLOW | O_CLOEXEC | O_RDWR);
    }
    if (fd < 0)
    {
        LOG_ERROR("blob_read: failed to create SI config at {}: {}", config_path, strerror(errno));
        return false;
    }

    struct stat config_stat;
    if (fstat(fd, &config_stat) != 0 ||
        !S_ISREG(config_stat.st_mode))
    {
        LOG_ERROR("blob_read: refusing untrusted SI config at {}", config_path);
        close(fd);
        if (created)
        {
            unlink(config_path);
        }
        return false;
    }

    if (ftruncate(fd, 0) != 0)
    {
        LOG_ERROR("blob_read: failed to prepare SI config at {}: {}", config_path, strerror(errno));
        close(fd);
        if (created)
        {
            unlink(config_path);
        }
        return false;
    }

    FILE* f = fdopen(fd, "w+");
    if (!f)
    {
        LOG_ERROR("blob_read: fdopen failed for SI config at {}", config_path);
        close(fd);
        if (created)
        {
            unlink(config_path);
        }
        return false;
    }

    // Provenance comment — proves this config was auto-generated by the C++ constructor
    fprintf(f, "# Auto-generated by py_dacs_client (BlobSiWrapper constructor) — pid %d\n", getpid());

    std::string mount_path = get_mount_path();
    fprintf(f, "%s %s\n", ConfigNameStoragePath, mount_path.c_str());
    fprintf(f, "%s %s\n", ConfigNameRemoteType, ConfigValRemoteTypeBlob);
    fprintf(f, "%s true\n", ConfigNameAzBlobDynamicAccount);
    fprintf(f, "%s true\n", ConfigNameAzBlobDynamicContainer);

    // Auth chain: SAS token → access token → MSI → Azure Identity SDK
    // Aligned with Python _initialize_dacs_client_config for consistent behavior.
    const char* use_sas_token = getenv("USE_SAS_TOKEN");
    const char* sas_token = (use_sas_token && std::string(use_sas_token) == "true")
                            ? getenv("STORAGE_INTCPT_SAS_TOKEN") : nullptr;
    const char* access_token = getenv("SI_azBlobAccessToken");

    if (sas_token)
    {
        fprintf(f, "%s %s\n", ConfigNameAzBlobSASToken, sas_token);
        LOG_INFO("blob_read: SI config using SAS token auth");
    }
    else if (access_token)
    {
        fprintf(f, "%s %s\n", ConfigNameAzBlobAccessToken, access_token);
        LOG_INFO("blob_read: SI config using provided access token");
    }
    else
    {
        // Traditional MSI: AZURE_CLIENT_ID + MSI_ENDPOINT + MSI_SECRET (e.g., tokenproxy)
        const char* azure_client_id = getenv("AZURE_CLIENT_ID");
        const char* msi_endpoint = getenv("MSI_ENDPOINT");
        const char* msi_secret = getenv("MSI_SECRET");

        if (azure_client_id && msi_endpoint && msi_secret)
        {
            fprintf(f, "%s %s\n", ConfigNameAzBlobIdentityClientId, azure_client_id);
            fprintf(f, "%s %s\n", ConfigNameAzBlobMSIEndpoint, msi_endpoint);
            fprintf(f, "%s %s\n", ConfigNameAzBlobMSISecret, msi_secret);
            LOG_INFO("blob_read: SI config using MSI (client={})", azure_client_id);
        }
        else
        {
            // Azure Identity SDK handles WIF, managed identity, environment creds, CLI login, etc.
            fprintf(f, "%s true\n", ConfigNameAzBlobUseAzureIdentitySDK);
            LOG_INFO("blob_read: SI config using Azure Identity SDK (DefaultAzureCredential)");
        }
    }

    // Performance tuning defaults
    fprintf(f, "%s false\n", ConfigNameLargePrefetchEnabled);
    fprintf(f, "%s 64\n", ConfigNamePrefetchSizeInMB);
    const std::string chunk_size_line =
        std::string(ConfigNameStreamingChunkSize) + " " + std::to_string(get_streaming_chunk_size()) + "\n";
    fputs(chunk_size_line.c_str(), f);
    fprintf(f, "%s 84\n", ConfigNameMaxConnsPerBlobClient);
    fprintf(f, "%s true\n", ConfigNameAttributesCacheEnable);

    // Distributed cache: discovery URL > static list (user must explicitly configure)
    const char* cache_server_env = getenv("CACHE_SERVER_LIST");
    const char* cache_port_env = getenv("CACHE_SERVER_PORT");
    const char* cache_discovery_url = getenv("CACHE_DISCOVERY_URL");

    std::string server_list;
    bool use_discovery_api = false;

    if (cache_discovery_url && cache_discovery_url[0] != '\0')
    {
        // HTTP-based discovery API has highest priority — adapts to cache server scaling
        use_discovery_api = true;
        LOG_INFO("blob_read: using cache discovery API at {}", cache_discovery_url);
    }
    else if (cache_server_env && cache_server_env[0] != '\0')
    {
        // Explicit static server list
        server_list = cache_server_env;
        LOG_INFO("blob_read: using cache servers from CACHE_SERVER_LIST={}", server_list);
    }
    else
    {
        LOG_INFO("blob_read: CACHE_DISCOVERY_URL and CACHE_SERVER_LIST not set — "
                     "cache not configured, blob_read will fall through to direct blob access");
    }

    if (!server_list.empty() || use_discovery_api)
    {
        const char* port = cache_port_env ? cache_port_env : DEFAULT_CACHE_PORT;
        fprintf(f, "%s true\n", ConfigNameCacheEnable);
        fprintf(f, "%s %s\n", ConfigNameCacheServerPort, port);

        if (use_discovery_api)
        {
            fprintf(f, "%s true\n", ConfigNameCacheServerDiscoveryEnabled);
            fprintf(f, "%s %s\n", ConfigNameCacheServerDiscoveryEndpoint, cache_discovery_url);
            fprintf(f, "%s 300\n", ConfigNameCacheServerDiscoveryIntervalInSeconds);
        }
        else
        {
            fprintf(f, "%s %s\n", ConfigNameCacheServerList, server_list.c_str());
        }

        fprintf(f, "%s true\n", ConfigNameCacheEnableRemote);

        // Cache tuning — aligned with Python _initialize_dacs_client_config
        fprintf(f, "%s 5\n", ConfigNameCacheRetryMaxAttempts);
        fprintf(f, "%s 100\n", ConfigNameCacheRetryBaseDelayMillis);
        fprintf(f, "%s 1000\n", ConfigNameCacheRetryMaxDelayMillis);
        fprintf(f, "%s 400\n", ConfigNameCacheUploaderMaxBufferSizePerProcessGB);
        fprintf(f, "%s 80\n", ConfigNameCacheUploaderThreadsPerProcess);
        fprintf(f, "%s true\n", ConfigNameAttributesCacheUseRemoteServer);

        LOG_INFO("blob_read: distributed cache enabled (port={})", port);
    }

    // Log config contents for debugging (skip lines with secrets/tokens)
    rewind(f);
    LOG_INFO("blob_read: generated SI config at {}:", config_path);
    char line[512];
    while (fgets(line, sizeof(line), f))
    {
        // Strip trailing newline
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') line[len - 1] = '\0';

        // Skip lines containing secrets/tokens (case-insensitive)
        if (strcasestr(line, "secret") ||
            strcasestr(line, "token") ||
            strcasestr(line, "key") ||
            strcasestr(line, "sas"))
        {
            const char* separator = strchr(line, ' ');
            const size_t nameLength = separator == nullptr ? 0U : static_cast<size_t>(separator - line);
            LOG_INFO("  {} <redacted>", std::string(line, nameLength));
        }
        else
        {
            LOG_INFO("  {}", line);
        }
    }

    fclose(f);
    return true;
}

// Track whether this library created the config file (vs user-provided)
static char s_generated_config_path[256] = {};
bool s_config_init_failed = false;
static bool s_cache_not_configured = false;

/*
 * Auto-initialize SI config on dlopen.
 *
 * If STORAGE_INTERCEPT_CONFIG_FILEPATH is already set, we assume the user
 * or orchestrator has provided a config and skip generation.
 *
 * Otherwise we write a PID-specific /tmp/storageIntercept.<pid>.config
 * with dynamic account/container enabled and auth derived from env vars.
 */
__attribute__((constructor))
static void init_si_config()
{
#ifdef STORAGE_INTERCEPT_UT
    // Skip auto-init in unit test binary — tests manage their own config
    return;
#endif
    using namespace StorageInterceptConstants;

    // Skip if config already provided via env var
    if (getenv(ConfigFilePathEnv))
    {
        LOG_INFO("blob_read: SI config already set ({}), skipping auto-init",
                     getenv(ConfigFilePathEnv));
        return;
    }

    struct stat default_config_stat;
    if (lstat(DefaultConfigFilePath, &default_config_stat) == 0 &&
        S_ISREG(default_config_stat.st_mode))
    {
        LOG_INFO("blob_read: default SI config exists at {}, skipping auto-init",
                     DefaultConfigFilePath);
        return;
    }

    pid_t pid = getpid();
    char config_path[256];
    snprintf(config_path, sizeof(config_path), "/tmp/storageIntercept.%d.config", pid);

    if (generate_si_config(config_path))
    {
        // Check if cache was actually configured (discovery URL or server list present)
        const char* cache_discovery_url = getenv("CACHE_DISCOVERY_URL");
        const char* cache_server_list = getenv("CACHE_SERVER_LIST");
        bool has_cache = (cache_discovery_url && cache_discovery_url[0] != '\0')
                      || (cache_server_list && cache_server_list[0] != '\0');

        if (has_cache)
        {
            setenv(ConfigFilePathEnv, config_path, 0);
            snprintf(s_generated_config_path, sizeof(s_generated_config_path), "%s", config_path);
            LOG_INFO("blob_read: auto-generated SI config at {}", config_path);
        }
        else
        {
            // No cache configured — clean up config file, let the caller fall back to direct blob
            unlink(config_path);
            s_cache_not_configured = true;
        }
    }
    else
    {
        // Auth failure or file write error — blob_read cannot function
        LOG_ERROR("blob_read: failed to generate SI config at {} — blob_read will not function", config_path);
        s_config_init_failed = true;
    }

    // Enable direct stdout logging — without this, LOG_INFO is buffered
    // indefinitely because libStorageDirect.so never forks a server process.
    LoggingApi::FlushCachedLog();
}

/*
 * Cleanup auto-generated config file on dlclose/process exit.
 * Only removes the file if we created it (not user-provided configs).
 */
__attribute__((destructor))
static void cleanup_si_config()
{
    if (s_generated_config_path[0] != '\0')
    {
        unlink(s_generated_config_path);
        LOG_DEBUG("blob_read: cleaned up SI config at {}", s_generated_config_path);
        s_generated_config_path[0] = '\0';
    }
}

/*
 * Graceful shutdown — called by the consumer when the last cache loader is destroyed.
 *
 * Performs operational cleanup (release connections, flush state) but does NOT
 * delete the SI config file. The config file persists for the process lifetime
 * so that a subsequent streamer instance can still use blob_read() without
 * needing to re-run __attribute__((constructor)) (which only fires once per dlopen).
 *
 * Config file cleanup is handled by __attribute__((destructor)) at process exit.
 *
 * This function is idempotent and must not throw.
 */
extern "C" __attribute__((visibility("default")))
void shutdown(void)
{
    LOG_INFO("shutdown: graceful shutdown requested, releasing connections and cache clients");
    try
    {
        ContentHandler::GetInstance().HandleShutdown();
    }
    catch (...)
    {
        LOG_ERROR("shutdown: exception during HandleShutdown (suppressed)");
    }
    LOG_INFO("shutdown: graceful shutdown complete, config retained for process lifetime");
}

extern "C" __attribute__((visibility("default")))
ssize_t blob_read(
    const char* account,
    const char* container,
    const char* blob,
    void* buf,
    size_t offset,
    size_t length,
    char* error_buf,
    size_t error_buf_size)
{
    if (!account || !blob || !container || !buf)
    {
        set_error(error_buf, error_buf_size, "null argument");
        return -1;
    }

    if (s_config_init_failed)
    {
        set_error(error_buf, error_buf_size, "SI config initialization failed — blob_read unavailable");
        return -1;
    }

    if (s_cache_not_configured)
    {
        // No cache env vars were set — return -1 so the caller falls back to direct blob
        return -1;
    }

    // Guard against unsigned-to-signed overflow (size_t → ssize_t/off64_t)
    if (length > static_cast<size_t>(SSIZE_MAX))
    {
        LOG_ERROR("blob_read: requested length exceeds SSIZE_MAX. length={} max={}", length, SSIZE_MAX);
        set_error(error_buf, error_buf_size, "length exceeds SSIZE_MAX");
        return -1;
    }
    if (offset > static_cast<size_t>(std::numeric_limits<off64_t>::max()))
    {
        LOG_ERROR("blob_read: requested offset exceeds maximum file offset. offset={} max={}",
            offset, std::numeric_limits<off64_t>::max());
        set_error(error_buf, error_buf_size, "offset exceeds maximum file offset");
        return -1;
    }

    if (length > static_cast<size_t>(std::numeric_limits<int>::max()))
    {
        LOG_RARELY(30, INFO, "blob_read: processing large request. length={} offset={}", length, offset);
    }

    // Build cache path: <mount_path>/<account>.blob.core.windows.net/<container>/<blob>
    // Dynamic account mode — SI uses the first path component as the hostname
    static const std::string mount_path = get_mount_path();
    static const char* endpoint_suffix = getenv("AZURE_BLOB_ENDPOINT_SUFFIX");
    std::string account_host = std::string(account)
        + (endpoint_suffix ? endpoint_suffix : ".blob.core.windows.net");
    std::string cache_path = mount_path + "/" + account_host
                           + "/" + std::string(container) + "/" + std::string(blob);

    // Open, read, and close per call — no fd caching
    char* open_error = nullptr;
    int fd = SI_open(cache_path.c_str(), O_RDONLY, 0, &open_error);
    if (fd < 0)
    {
        if (open_error)
        {
            set_error(error_buf, error_buf_size, "%s", open_error);
            free(open_error);
        }
        else
        {
            set_error(error_buf, error_buf_size, "SI_open failed for '%s'", cache_path.c_str());
        }
        return -1;
    }

    char* pread_error = nullptr;
    ssize_t bytes_read = SI_pread(fd, buf, length, static_cast<off64_t>(offset), &pread_error);

    // Always close the fd after reading
    char* close_error = nullptr;
    SI_close(fd, &close_error);
    if (close_error)
    {
        LOG_WARN("blob_read: SI_close failed for '{}': {}", cache_path, close_error);
        free(close_error);
    }

    if (bytes_read < 0)
    {
        if (pread_error)
        {
            set_error(error_buf, error_buf_size, "%s", pread_error);
            free(pread_error);
        }
        else
        {
            set_error(error_buf, error_buf_size, "SI_pread failed for '%s'", cache_path.c_str());
        }
        return -1;
    }

    if (pread_error) free(pread_error);

    // Short read = error (caller expects exactly `length` bytes)
    if (static_cast<size_t>(bytes_read) != length)
    {
        set_error(error_buf, error_buf_size,
                 "short read for '%s': expected %zu bytes, got %zd",
                 cache_path.c_str(), length, bytes_read);
        return -1;
    }

    LOG_DEBUG("blob_read: read {} bytes from {} offset={}",
                  bytes_read, cache_path, offset);

    return bytes_read;
}
