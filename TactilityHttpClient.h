#pragma once

// deki-http's client on Tactility: downloads through Tactility's http module
// (http_download_start), which an app may call, since an app cannot reach
// ESP-IDF's HTTP client itself. Built only when the project has deki-http;
// the app's entry point (TactilityApp.cpp) makes it the current client.
//
// Tactility downloads only to a file, so Get() downloads to a file in the
// app's user data folder and reads it back. It sends no request headers and
// cannot POST: Tactility's download has neither.
//
// An https address is checked against the certificates given with
// SetCertificates (PEM), or, when none are given, against Tactility's own
// trusted root certificates (its certificate bundle), as a browser would.
// Tactility offers TLS 1.3 and 1.2.

#if __has_include("IDekiHttpClient.h") && __has_include(<http/download.h>) && !defined(DEKI_EDITOR)
#define DEKI_TACTILITY_HAS_HTTP 1

#include "IDekiHttpClient.h"  // from deki-http

#include <atomic>
#include <string>

namespace DekiTactility
{

class TactilityHttpClient : public DekiHttp::IDekiHttpClient
{
public:
    /// `appId` names the app whose user data folder holds Get()'s downloads
    /// while they are read.
    explicit TactilityHttpClient(std::string appId);

    /// PEM text of the certificates an https server is checked against.
    void SetCertificates(std::string pem) { m_Certificates = std::move(pem); }

    std::string FetchUrl(const std::string& url) override;
    Response Get(const std::string& url, const HeaderList& headers = {}, uint32_t timeoutMs = 15000) override;

    /// The download is stopped once its file is past the limit, and the file
    /// is measured again before it is read into memory: a FAT file system
    /// shows the size only once the file is closed.
    Response GetAtMost(const std::string& url, uint64_t maxBytes, const HeaderList& headers = {},
                       uint32_t timeoutMs = 15000) override;

    bool CanDownload() const override { return true; }
    int Download(const std::string& url, const std::string& path, const DownloadOptions& options = {}) override;

private:
    std::string TempPath();
    /// Download(), and why it failed in `error` when it did.
    int Fetch(const std::string& url, const std::string& path, const DownloadOptions& options, std::string& error);

    std::string m_AppId;
    std::string m_Certificates;
    std::atomic<uint32_t> m_NextTemp{ 0 };
};

}  // namespace DekiTactility

#endif
