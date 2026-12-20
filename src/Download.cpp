#include "Download.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#else
#include <curl/curl.h>
#include <filesystem>
#include <mutex>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace mctde {

// What a non-200 answer means, in words. `transient` says whether asking again
// could help (the server is busy or broken) or not (the file isn't there).
static std::string httpStatusText(long status, bool& transient) {
    transient = (status >= 500 || status == 408 || status == 429);
    std::string s = "the server answered HTTP " + std::to_string(status);
    if (status == 404) s += " (the file is not there)";
    else if (status == 403) s += " (access refused)";
    else if (status == 429) s += " (too many requests)";
    else if (status >= 500) s += " (server trouble)";
    return s;
}

#ifdef _WIN32

static std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// "12.3 MB" for messages about how far a download got.
static std::string megabytes(uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    return buf;
}

// A WinHTTP failure in words a player can act on. `transient` is false only for
// the failures a retry cannot fix.
static std::string winHttpErrorText(DWORD e, bool& transient) {
    transient = true;
    switch (e) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return "the server could not be found (is this PC online?)";
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return "could not connect to the server (is this PC online?)";
    case ERROR_WINHTTP_TIMEOUT:
        return "the connection timed out";
    case ERROR_WINHTTP_CONNECTION_ERROR:
        return "the connection was lost";
    case ERROR_WINHTTP_SECURE_FAILURE:
        transient = false;
        return "a secure connection could not be made (check this PC's date and time, "
               "and any antivirus or proxy that inspects HTTPS)";
    default:
        return "network error " + std::to_string(e);
    }
}

// Core: GET a URL, follow redirects, stream the body to outPath. Reports the
// HTTP status and whether the response was text/html (used to spot Drive's
// confirm/quota interstitial vs the actual file). Succeeds only when the whole
// body arrived and was written: a dropped connection, a body shorter than its
// Content-Length, or a full disk is a failure with `err` set. `transientOut`
// says whether a retry could help.
static bool httpGetToFileW(const std::wstring& url, const std::string& outPath,
                           const ProgressFn& progress,
                           long& statusOut, bool& isHtmlOut, std::string& err,
                           bool& transientOut) {
    statusOut = 0;
    isHtmlOut = false;
    transientOut = false;

    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0}, path[8192] = {0}, extra[4096] = {0};
    uc.lpszHostName = host;     uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;      uc.dwUrlPathLength = 8192;
    uc.lpszExtraInfo = extra;   uc.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { err = "bad URL"; return false; }

    bool secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    std::wstring fullPath = std::wstring(path) + std::wstring(extra);

    HINTERNET hS = WinHttpOpen(L"mctde-installer/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS) { err = winHttpErrorText(GetLastError(), transientOut); return false; }
    WinHttpSetTimeouts(hS, 8000, 8000, 30000, 30000);

    bool ok = false;
    HINTERNET hC = WinHttpConnect(hS, host, uc.nPort, 0);
    HINTERNET hR = hC ? WinHttpOpenRequest(hC, L"GET", fullPath.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0)
                      : nullptr;
    if (!hR) {
        err = winHttpErrorText(GetLastError(), transientOut);
    } else if (!WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
               !WinHttpReceiveResponse(hR, nullptr)) {
        err = winHttpErrorText(GetLastError(), transientOut);
    } else {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        statusOut = status;

        wchar_t ctype[256] = {0}; DWORD ctlen = sizeof(ctype);
        if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                                ctype, &ctlen, WINHTTP_NO_HEADER_INDEX))
            isHtmlOut = (wcsstr(ctype, L"text/html") != nullptr);

        uint64_t total = 0;
        wchar_t clen[64] = {0}; DWORD cllen = sizeof(clen);
        if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                clen, &cllen, WINHTTP_NO_HEADER_INDEX))
            total = _wcstoui64(clen, nullptr, 10);

        if (status != 200) {
            // An error page is not the file: leave outPath alone.
            err = httpStatusText((long)status, transientOut);
        } else {
            // outPath is UTF-8; u8path opens it with the wide API so a
            // non-ASCII user folder works (a plain narrow path would be
            // read in the ANSI code page).
            std::ofstream o(std::filesystem::u8path(outPath), std::ios::binary | std::ios::trunc);
            if (!o) {
                err = "could not write " + outPath + " (is the folder writable, or the file open in another program?)";
            } else {
                uint64_t got = 0;
                bool cancelled = false, writeFailed = false;
                DWORD netErr = 0;
                std::vector<char> buf;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hR, &avail)) { netErr = GetLastError(); break; }
                    if (!avail) break;                       // end of the body
                    buf.resize(avail);
                    DWORD read = 0;
                    if (!WinHttpReadData(hR, buf.data(), avail, &read)) { netErr = GetLastError(); break; }
                    if (read == 0) break;
                    o.write(buf.data(), read);
                    if (!o) { writeFailed = true; break; }
                    got += read;
                    if (progress && !progress(got, total)) { cancelled = true; break; }
                }
                o.close();
                if (o.fail()) writeFailed = true;

                if (cancelled) {
                    err = "cancelled";
                } else if (writeFailed) {
                    err = "could not write " + outPath + " (is the disk full?)";
                } else if (netErr) {
                    err = "the download stopped after " + megabytes(got) + ": " +
                          winHttpErrorText(netErr, transientOut);
                    transientOut = true;
                } else if (total && got != total) {
                    err = "the download was cut short (" + megabytes(got) + " of " + megabytes(total) + ")";
                    transientOut = true;
                } else if (got == 0) {
                    err = "the server sent an empty file";
                    transientOut = true;
                } else {
                    ok = true;
                }
            }
        }
    }
    if (hR) WinHttpCloseHandle(hR);
    if (hC) WinHttpCloseHandle(hC);
    WinHttpCloseHandle(hS);
    return ok;
}

static bool httpGetToFile(const std::string& url, const std::string& outPath,
                          const ProgressFn& progress,
                          long& statusOut, bool& isHtmlOut, std::string& err,
                          bool& transientOut) {
    return httpGetToFileW(widen(url), outPath, progress, statusOut, isHtmlOut, err, transientOut);
}

#else  // ---- native Linux: libcurl ----

// libcurl's own CA path is fixed at build time (e.g. Arch's), which may not
// exist on the distro running the AppImage, so pick the first bundle present.
static const char* caBundle() {
    static const char* const candidates[] = {
        "/etc/ssl/certs/ca-certificates.crt",   // Arch, Debian/Ubuntu, SteamOS
        "/etc/pki/tls/certs/ca-bundle.crt",     // Fedora/RHEL
        "/etc/ssl/ca-bundle.pem",               // openSUSE
        "/etc/ssl/cert.pem",                    // Alpine, others
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    };
    for (const char* c : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(c, ec)) return c;
    }
    return nullptr;   // fall back to libcurl's compiled-in default
}

struct CurlSink {
    std::FILE* f = nullptr;
    const ProgressFn* progress = nullptr;
    bool cancelled = false;
};

static size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* user) {
    CurlSink* s = static_cast<CurlSink*>(user);
    return std::fwrite(ptr, size, nmemb, s->f) * size;
}

static int curlProgress(void* user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    CurlSink* s = static_cast<CurlSink*>(user);
    if (s->progress && *s->progress && dlnow > 0 &&
        !(*s->progress)((uint64_t)dlnow, (uint64_t)(dltotal > 0 ? dltotal : 0))) {
        s->cancelled = true;
        return 1;   // abort the transfer
    }
    return 0;
}

static bool httpGetToFile(const std::string& url, const std::string& outPath,
                          const ProgressFn& progress,
                          long& statusOut, bool& isHtmlOut, std::string& err,
                          bool& transientOut) {
    static std::once_flag init;
    std::call_once(init, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    statusOut = 0;
    isHtmlOut = false;
    transientOut = false;

    CurlSink sink;
    sink.f = std::fopen(outPath.c_str(), "wb");
    if (!sink.f) { err = "cannot write " + outPath; return false; }
    sink.progress = &progress;

    CURL* c = curl_easy_init();
    if (!c) { std::fclose(sink.f); err = "curl init failed"; return false; }
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "mctde-installer/1.0");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);    // give up if stalled
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);    // for 30 s
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curlProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &sink);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    if (const char* ca = caBundle()) curl_easy_setopt(c, CURLOPT_CAINFO, ca);

    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    char* ctype = nullptr;
    curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ctype);
    if (ctype && std::strstr(ctype, "text/html")) isHtmlOut = true;
    curl_off_t got = 0;
    curl_easy_getinfo(c, CURLINFO_SIZE_DOWNLOAD_T, &got);
    curl_easy_cleanup(c);
    const bool closeFailed = (std::fclose(sink.f) != 0);   // a full disk can surface here

    statusOut = status;
    if (sink.cancelled) { err = "cancelled"; return false; }
    if (rc == CURLE_WRITE_ERROR || (rc == CURLE_OK && closeFailed)) {
        err = "could not write " + outPath + " (is the disk full?)";
        return false;
    }
    // Everything else libcurl reports (no route, timeout, a transfer cut short of
    // its Content-Length, ...) is network trouble a retry may get past; a TLS
    // certificate problem is not.
    if (rc != CURLE_OK) {
        err = curl_easy_strerror(rc);
        transientOut = (rc != CURLE_PEER_FAILED_VERIFICATION && rc != CURLE_SSL_CACERT_BADFILE);
        return false;
    }
    if (status != 200) { err = httpStatusText(status, transientOut); return false; }
    if (got <= 0) { err = "the server sent an empty file"; transientOut = true; return false; }
    return true;
}

#endif

bool downloadUrl(const std::string& url, const std::string& outPath,
                 std::string& err, const ProgressFn& progress, bool* transient) {
    long status = 0; bool html = false, retryable = false;
    err.clear();
    bool ok = httpGetToFile(url, outPath, progress, status, html, err, retryable);
    if (!ok) {
        if (err.empty()) err = "the download failed";
        // Never leave a partial file behind to be mistaken for the real one.
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(outPath), ec);
    }
    if (transient) *transient = !ok && retryable;
    return ok;
}

// Pull the value of an HTML hidden-input by name from the Drive confirm form.
static std::string formValue(const std::string& html, const std::string& name) {
    std::string needle = "name=\"" + name + "\"";
    size_t p = html.find(needle);
    if (p == std::string::npos) return "";
    size_t v = html.find("value=\"", p);
    if (v == std::string::npos) return "";
    v += 7;
    size_t e = html.find('"', v);
    if (e == std::string::npos) return "";
    return html.substr(v, e - v);
}

bool downloadGoogleDrive(const std::string& fileId, const std::string& outPath,
                         std::string& err, const ProgressFn& progress) {
    const std::string base = "https://drive.usercontent.google.com/download?id=" + fileId +
                             "&export=download";
    long status = 0; bool html = false, transient = false;

    // First try with confirm=t, which serves most large files directly.
    if (!httpGetToFile(base + "&confirm=t", outPath, progress, status, html, err, transient)) {
        if (err == "cancelled") return false;  // test-mode early cancel
        // fall through to parse-the-form path below if we at least got a page
    }
    if (!html) return status == 200;

    // We got the confirm/quota interstitial. Parse it and re-request.
    std::ifstream f(outPath, std::ios::binary);
    std::string page((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    std::string confirm = formValue(page, "confirm");
    std::string uuid = formValue(page, "uuid");
    if (confirm.empty() && uuid.empty()) {
        err = "Google Drive did not serve the file (quota exceeded or link changed)";
        return false;
    }
    std::string url2 = base;
    if (!confirm.empty()) url2 += "&confirm=" + confirm;
    if (!uuid.empty())    url2 += "&uuid=" + uuid;

    if (!httpGetToFile(url2, outPath, progress, status, html, err, transient)) return false;
    if (html) { err = "Google Drive still returned a page (quota?)"; return false; }
    return status == 200;
}

} // namespace mctde
