#include "TactilityHttpClient.h"

#if DEKI_TACTILITY_HAS_HTTP

#include <deki/LogSystem.h>

#include <esp_heap_caps.h>
#include <sys/stat.h>

#include <cstdio>

extern "C"
{
#include <app/paths.h>
#include <freertos/FreeRTOS.h>
#include <http/download.h>
#include <tactility/concurrent/task_event_group.h>
}

namespace DekiTactility
{
namespace
{

constexpr uint32_t kPollMs = 100;

// Why a download failed, with the internal RAM left: Tactility starts each
// download on a task of its own, which needs some.
std::string Reason(const char* what)
{
    char text[160];
    std::snprintf(text, sizeof(text), "%s, %u bytes of internal RAM free, %u in one block", what,
                  static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),  // deki-alloc-ok: asks the size, allocates nothing
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));  // deki-alloc-ok: asks the size, allocates nothing
    return text;
}

bool ReadWhole(const std::string& path, std::string& out)
{
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
    {
        return false;
    }
    out.clear();
    char buffer[1024];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        out.append(buffer, got);
    }
    const bool ok = !std::ferror(file);
    std::fclose(file);
    return ok;
}

}  // namespace

TactilityHttpClient::TactilityHttpClient(std::string appId)
    : m_AppId(std::move(appId))
{
}

std::string TactilityHttpClient::TempPath()
{
    char folder[256] = {};
    if (app_paths_get_user_data_directory(m_AppId.c_str(), folder, sizeof(folder)) != ERROR_NONE)
    {
        return {};
    }
    mkdir(folder, 0777);
    return std::string(folder) + "/http-" + std::to_string(m_NextTemp.fetch_add(1)) + ".get";
}

std::string TactilityHttpClient::FetchUrl(const std::string& url)
{
    Response response = Get(url);
    return response.status >= 200 && response.status <= 299 ? std::move(response.body) : std::string();
}

TactilityHttpClient::Response TactilityHttpClient::Get(const std::string& url, const HeaderList& headers,
                                                       uint32_t timeoutMs)
{
    return GetAtMost(url, 0, headers, timeoutMs);
}

// Tactility's download sends no headers, so `headers` goes unused.
TactilityHttpClient::Response TactilityHttpClient::GetAtMost(const std::string& url, uint64_t maxBytes,
                                                             [[maybe_unused]] const HeaderList& headers,
                                                             uint32_t timeoutMs)
{
    Response response;
    const std::string path = TempPath();
    if (path.empty())
    {
        DEKI_LOG_ERROR("TactilityHttpClient: no user data folder for %s", m_AppId.c_str());
        return response;
    }
    DownloadOptions options;
    options.stallTimeoutMs = timeoutMs;
    options.maxBytes = maxBytes;
    response.status = Fetch(url, path, options, response.error);
    // Measured again before it is read: on FAT the size seen while it
    // downloaded may have been none at all.
    struct stat info{};
    if (maxBytes > 0 && response.status >= 200 && response.status <= 299 &&
        (stat(path.c_str(), &info) != 0 || static_cast<uint64_t>(info.st_size) > maxBytes))
    {
        DEKI_LOG_WARNING("TactilityHttpClient: %s is larger than %llu bytes", url.c_str(),
                         static_cast<unsigned long long>(maxBytes));
        response.status = -1;
        response.error = "the answer was too large";
    }
    else if (response.status >= 200 && response.status <= 299 && !ReadWhole(path, response.body))
    {
        response.status = -1;
        response.body.clear();
        response.error = "the download could not be read back";
    }
    std::remove(path.c_str());
    return response;
}

int TactilityHttpClient::Download(const std::string& url, const std::string& path, const DownloadOptions& options)
{
    std::string error;
    return Fetch(url, path, options, error);
}

int TactilityHttpClient::Fetch(const std::string& url, const std::string& path, const DownloadOptions& options,
                               std::string& error)
{
    TaskEventGroup group{};
    task_event_group_construct(&group);
    HttpDownloadSubscription subscription{};
    if (http_download_subscribe(&subscription, &group) != ERROR_NONE)
    {
        task_event_group_destruct(&group);
        error = Reason("could not wait for a download");
        DEKI_LOG_ERROR("TactilityHttpClient: %s: %s", url.c_str(), error.c_str());
        return -1;
    }
    if (http_download_start(url.c_str(), m_Certificates.c_str(), path.c_str(), &subscription) != ERROR_NONE)
    {
        http_download_unsubscribe(&subscription);
        task_event_group_destruct(&group);
        error = Reason("could not start a download");
        DEKI_LOG_ERROR("TactilityHttpClient: %s: %s", url.c_str(), error.c_str());
        return -1;
    }

    // Tactility writes to <path>.tmp and renames it when the whole body came.
    // Its size is the progress; a size that stops growing is a stall. A FAT
    // file system shows the size only once the file is closed, so until it
    // has shown some, a slow download is not taken for a stalled one:
    // Tactility gives up by itself on a connection that sends nothing for 5 s.
    const std::string part = path + ".tmp";
    HttpDownloadEvent event{};
    uint64_t received = 0;
    uint32_t stillMs = 0;
    bool stopping = false;
    const char* stopped = "the download was cancelled";
    for (;;)
    {
        task_event_group_wait(&group, subscription.bit, false, nullptr, pdMS_TO_TICKS(kPollMs));
        if (http_download_poll(&subscription, &event) == ERROR_NONE)
        {
            break;
        }
        struct stat info{};
        if (stat(part.c_str(), &info) == 0 && static_cast<uint64_t>(info.st_size) != received)
        {
            received = static_cast<uint64_t>(info.st_size);
            stillMs = 0;
            if (options.progress)
            {
                options.progress(received, 0);
            }
        }
        else if (received > 0)
        {
            stillMs += kPollMs;
        }
        const bool tooBig = options.maxBytes > 0 && received > options.maxBytes;
        const bool stalled = options.stallTimeoutMs > 0 && stillMs > options.stallTimeoutMs;
        const bool cancelled = options.cancel && options.cancel->load();
        if (!stopping && (tooBig || stalled || cancelled))
        {
            if (tooBig)
            {
                stopped = "it was larger than allowed";
                DEKI_LOG_WARNING("TactilityHttpClient: %s is larger than %llu bytes", url.c_str(),
                                 static_cast<unsigned long long>(options.maxBytes));
            }
            else if (stalled)
            {
                stopped = "it stopped arriving";
                DEKI_LOG_WARNING("TactilityHttpClient: %s stopped arriving", url.c_str());
            }
            http_download_cancel(&subscription);
            stopping = true;
        }
    }
    http_download_unsubscribe(&subscription);
    task_event_group_destruct(&group);

    if (event.type == HTTP_DOWNLOAD_EVENT_SUCCESS)
    {
        return event.status_code;
    }
    if (event.type == HTTP_DOWNLOAD_EVENT_ERROR)
    {
        error = Reason(event.error.message);
        DEKI_LOG_WARNING("TactilityHttpClient: %s: %s (status %d)", url.c_str(), error.c_str(),
                         static_cast<int>(event.status_code));
        // A server's answer that was not 2xx keeps its status; anything else
        // is a transport error.
        if (event.status_code > 0 && (event.status_code < 200 || event.status_code > 299))
        {
            return event.status_code;
        }
    }
    if (event.type == HTTP_DOWNLOAD_EVENT_CANCELLED && error.empty())
    {
        error = stopped;
    }
    return -1;
}

}  // namespace DekiTactility

#endif  // DEKI_TACTILITY_HAS_HTTP
