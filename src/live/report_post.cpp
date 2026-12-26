// SPDX-License-Identifier: GPL-3.0-or-later
// postJson with the system's own HTTPS: WinHTTP on Windows, curl's library on Linux when it is installed.
#include "live/report.h"

#ifdef _WIN32
#include <windows.h>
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
} // namespace

int postJson(const std::string& url, const std::string& body) {
    const std::wstring address(url.begin(), url.end());
    wchar_t host[256] = L"", path[512] = L"";
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(address.c_str(), 0, 0, &parts)) return 0;
    const DWORD secure = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    const Handle session{WinHttpOpen(L"Framaleon", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0)};
    if (!session.handle) return 0;
    WinHttpSetTimeouts(session.handle, 2000, 2000, 2000, 2000);
    const Handle connection{WinHttpConnect(session.handle, host, parts.nPort, 0)};
    if (!connection.handle) return 0;
    const Handle request{WinHttpOpenRequest(connection.handle, L"POST", path, nullptr, nullptr, nullptr, secure)};
    if (!request.handle) return 0;
    if (!WinHttpSendRequest(request.handle, L"Content-Type: application/json", DWORD(-1),
                            const_cast<char*>(body.data()), DWORD(body.size()), DWORD(body.size()), 0) ||
        !WinHttpReceiveResponse(request.handle, nullptr)) {
        return 0;
    }
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size,
                        nullptr);
    return int(status);
}

#else

namespace {

// From curl/curl.h. These numbers never change, and so building Framaleon does not need curl.
enum : int {
    kOptUrl = 10002, kOptPostFields = 10015, kOptHeaders = 10023, kOptWriteFunction = 20011, kOptPostSize = 60,
    kOptConnectTimeoutMs = 156, kOptTimeoutMs = 155, kOptNoSignal = 99, kInfoStatus = 0x200002,
};

size_t ignoreAnswer(char*, size_t size, size_t count, void*) { return size * count; }

template <typename Function>
bool load(void* library, const char* name, Function& function) {
    function = reinterpret_cast<Function>(dlsym(library, name));
    return function != nullptr;
}

} // namespace

int postJson(const std::string& url, const std::string& body) {
    static void* const library = [] {
        for (const char* name : {"libcurl.so.4", "libcurl-gnutls.so.4"}) {
            if (void* found = dlopen(name, RTLD_NOW | RTLD_LOCAL)) return found;
        }
        return static_cast<void*>(nullptr);
    }();
    if (!library) return 0;
    void* (*init)() = nullptr;
    int (*set)(void*, int, ...) = nullptr;
    int (*perform)(void*) = nullptr;
    int (*info)(void*, int, ...) = nullptr;
    void (*cleanup)(void*) = nullptr;
    void* (*append)(void*, const char*) = nullptr;
    void (*release)(void*) = nullptr;
    if (!load(library, "curl_easy_init", init) || !load(library, "curl_easy_setopt", set) ||
        !load(library, "curl_easy_perform", perform) || !load(library, "curl_easy_getinfo", info) ||
        !load(library, "curl_easy_cleanup", cleanup) || !load(library, "curl_slist_append", append) ||
        !load(library, "curl_slist_free_all", release)) {
        return 0;
    }
    void* const request = init();
    if (!request) return 0;
    void* const headers = append(nullptr, "Content-Type: application/json");
    set(request, kOptUrl, url.c_str());
    set(request, kOptPostFields, body.c_str());
    set(request, kOptPostSize, long(body.size()));
    set(request, kOptHeaders, headers);
    set(request, kOptWriteFunction, &ignoreAnswer);
    set(request, kOptConnectTimeoutMs, 2000L);
    set(request, kOptTimeoutMs, 4000L);
    set(request, kOptNoSignal, 1L);
    long status = 0;
    if (perform(request) == 0) info(request, kInfoStatus, &status);
    release(headers);
    cleanup(request);
    return int(status);
}

#endif

} // namespace framaleon::live
