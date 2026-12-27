// SPDX-License-Identifier: GPL-3.0-or-later
// WinHTTP on Windows, curl's library on Linux when it is installed.
#include "live/http.h"

#ifdef _WIN32
#include <windows.h>
#include <chrono>
#include <winhttp.h>
#else
#include <dlfcn.h>
#endif

namespace framaleon::live {

#ifdef _WIN32

namespace {
struct Handle {
    HINTERNET handle = nullptr;
    ~Handle() {
        if (handle) WinHttpCloseHandle(handle);
    }
};

struct Request {
    Handle session, connection, request;
    int status = 0;   // 0: no answer
};

// Sends the request and waits for the head of the answer. Redirects are followed, but never from HTTPS to HTTP.
void ask(Request& to, const wchar_t* verb, const std::string& url, const std::string& body, int timeoutMs) {
    const std::wstring address(url.begin(), url.end());
    wchar_t host[256] = L"", path[2048] = L"";
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(address.c_str(), 0, 0, &parts)) return;
    const DWORD secure = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    to.session.handle = WinHttpOpen(L"Framaleon", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!to.session.handle) return;
    WinHttpSetTimeouts(to.session.handle, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    to.connection.handle = WinHttpConnect(to.session.handle, host, parts.nPort, 0);
    if (!to.connection.handle) return;
    to.request.handle = WinHttpOpenRequest(to.connection.handle, verb, path, nullptr, nullptr, nullptr, secure);
    if (!to.request.handle) return;
    const wchar_t* const headers = body.empty() ? nullptr : L"Content-Type: application/json";
    if (!WinHttpSendRequest(to.request.handle, headers, headers ? DWORD(-1) : 0, const_cast<char*>(body.data()),
                            DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(to.request.handle, nullptr)) {
        return;
    }
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(to.request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size,
                        nullptr);
    to.status = int(status);
}
} // namespace

int postJson(const std::string& url, const std::string& body) {
    Request request;
    ask(request, L"POST", url, body, 2000);
    return request.status;
}

bool readUrl(const std::string& url, int seconds, const std::atomic<bool>& stop, const std::function<bool(std::string_view)>& part) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    Request request;
    ask(request, L"GET", url, "", 4000);
    if (request.status != 200) return false;
    std::string data(64 << 10, '\0');
    for (DWORD got = 0;;) {
        if (!WinHttpReadData(request.request.handle, data.data(), DWORD(data.size()), &got)) return false;
        if (got == 0) return true;
        if (stop || std::chrono::steady_clock::now() > end || !part({data.data(), got})) return false;
    }
}

#else

namespace {

// From curl/curl.h. These numbers never change, and so building Framaleon does not need curl.
enum : int {
    kOptUrl = 10002, kOptPostFields = 10015, kOptHeaders = 10023, kOptWriteFunction = 20011, kOptWriteData = 10001,
    kOptPostSize = 60, kOptConnectTimeoutMs = 156, kOptTimeoutMs = 155, kOptNoSignal = 99, kOptFollow = 52, kOptMostFollows = 68,
    kOptRedirectProtocols = 182, kOptUserAgent = 10018, kOptFailOnError = 45, kOptSlowBytes = 19, kOptSlowSeconds = 20,
    kOptNoProgress = 43, kOptProgressFunction = 20219, kOptProgressData = 10057, kInfoStatus = 0x200002,
};
constexpr long kOnlyHttps = 2;

struct Curl {
    void* (*init)() = nullptr;
    int (*set)(void*, int, ...) = nullptr;
    int (*perform)(void*) = nullptr;
    int (*info)(void*, int, ...) = nullptr;
    void (*cleanup)(void*) = nullptr;
    void* (*append)(void*, const char*) = nullptr;
    void (*release)(void*) = nullptr;
    bool found = false;
};

template <typename Function>
bool load(void* library, const char* name, Function& function) {
    function = reinterpret_cast<Function>(dlsym(library, name));
    return function != nullptr;
}

const Curl& curl() {
    static const Curl loaded = [] {
        Curl c;
        for (const char* name : {"libcurl.so.4", "libcurl-gnutls.so.4"}) {
            void* const library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (!library) continue;
            c.found = load(library, "curl_easy_init", c.init) && load(library, "curl_easy_setopt", c.set) &&
                      load(library, "curl_easy_perform", c.perform) && load(library, "curl_easy_getinfo", c.info) &&
                      load(library, "curl_easy_cleanup", c.cleanup) && load(library, "curl_slist_append", c.append) &&
                      load(library, "curl_slist_free_all", c.release);
            break;
        }
        return c;
    }();
    return loaded;
}

// Returning less than it got stops the transfer.
size_t pass(char* data, size_t size, size_t count, void* to) {
    return (*static_cast<const std::function<bool(std::string_view)>*>(to))({data, size * count}) ? size * count : 0;
}

size_t ignore(char*, size_t size, size_t count, void*) { return size * count; }

// curl asks about once a second. Anything but 0 stops the transfer.
int stopped(void* stop, int64_t, int64_t, int64_t, int64_t) { return *static_cast<const std::atomic<bool>*>(stop) ? 1 : 0; }

} // namespace

int postJson(const std::string& url, const std::string& body) {
    const Curl& c = curl();
    void* const request = c.found ? c.init() : nullptr;
    if (!request) return 0;
    void* const headers = c.append(nullptr, "Content-Type: application/json");
    c.set(request, kOptUrl, url.c_str());
    c.set(request, kOptPostFields, body.c_str());
    c.set(request, kOptPostSize, long(body.size()));
    c.set(request, kOptHeaders, headers);
    c.set(request, kOptWriteFunction, &ignore);
    c.set(request, kOptConnectTimeoutMs, 2000L);
    c.set(request, kOptTimeoutMs, 4000L);
    c.set(request, kOptNoSignal, 1L);
    long status = 0;
    if (c.perform(request) == 0) c.info(request, kInfoStatus, &status);
    c.release(headers);
    c.cleanup(request);
    return int(status);
}

bool readUrl(const std::string& url, int seconds, const std::atomic<bool>& stop, const std::function<bool(std::string_view)>& part) {
    const Curl& c = curl();
    void* const request = c.found ? c.init() : nullptr;
    if (!request) return false;
    c.set(request, kOptUrl, url.c_str());
    c.set(request, kOptUserAgent, "Framaleon");
    c.set(request, kOptFollow, 1L);
    c.set(request, kOptMostFollows, 5L);
    if (url.rfind("https:", 0) == 0) c.set(request, kOptRedirectProtocols, kOnlyHttps);
    c.set(request, kOptWriteFunction, &pass);
    c.set(request, kOptWriteData, &part);
    c.set(request, kOptFailOnError, 1L);   // the page of a 404 is not the file
    c.set(request, kOptSlowBytes, 1L);
    c.set(request, kOptSlowSeconds, 10L);
    c.set(request, kOptNoProgress, 0L);
    c.set(request, kOptProgressFunction, &stopped);
    c.set(request, kOptProgressData, &stop);
    c.set(request, kOptConnectTimeoutMs, 4000L);
    c.set(request, kOptTimeoutMs, seconds * 1000L);
    c.set(request, kOptNoSignal, 1L);
    long status = 0;
    const bool whole = c.perform(request) == 0;
    if (whole) c.info(request, kInfoStatus, &status);
    c.cleanup(request);
    return status == 200;
}

#endif

} // namespace framaleon::live
