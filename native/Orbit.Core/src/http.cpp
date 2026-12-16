#include "orbit/http.h"

#include <windows.h>
#include <winhttp.h>

#include <cwchar>
#include <mutex>

#pragma comment(lib, "winhttp.lib")

namespace orbit::http {
namespace {

// pdu_core.BROWSER_UA: some sites refuse requests without a browser-like user agent.
constexpr wchar_t kAgent[] =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36";

std::mutex g_mu;
Fetcher g_fetch;

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET x) : h(x) {}
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

[[noreturn]] void fail(const std::string& what) {
    throw Error(what + " (error " + std::to_string(GetLastError()) + ")", 0);
}

}  // namespace

void set_fetcher(Fetcher f) {
    std::lock_guard lock(g_mu);
    g_fetch = std::move(f);
}

namespace {

// One GET: body bytes go to sink(data, n) as they come; total is the Content-Length (0 when unknown).
void request(const std::string& url, const std::vector<std::string>& headers, std::chrono::milliseconds timeout,
             const std::function<void(const char*, size_t, std::uint64_t)>& sink, const std::atomic<bool>* cancel) {
    std::wstring wurl = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256]{}, path[4096]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    wchar_t extra[4096]{};
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) fail("bad address " + url);
    bool tls = uc.nScheme == INTERNET_SCHEME_HTTPS;

    Handle session(WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) fail("couldn't start WinHTTP");
    int ms = static_cast<int>(timeout.count());
    WinHttpSetTimeouts(session.h, ms, ms, ms, ms);
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(session.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof redirect);
    DWORD protocols = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(session.h, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &protocols, sizeof protocols);
    DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(session.h, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);

    Handle conn(WinHttpConnect(session.h, host, uc.nPort, 0));
    if (!conn.h) fail("couldn't connect to " + url);
    std::wstring object = std::wstring(path) + extra;
    Handle req(WinHttpOpenRequest(conn.h, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0));
    if (!req.h) fail("couldn't make the request for " + url);
    std::wstring head;
    for (auto& h : headers) head += widen(h) + L"\r\n";
    if (!WinHttpSendRequest(req.h, head.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : head.c_str(),
                            head.empty() ? 0 : static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr))
        fail("no answer from " + url);
    DWORD status = 0, len = sizeof status;
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &len, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
        throw Error("HTTP Error " + std::to_string(status) + " from " + url, static_cast<int>(status));
    wchar_t clen[32]{};
    DWORD clen_size = sizeof clen;
    std::uint64_t total = 0;
    if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, clen, &clen_size,
                            WINHTTP_NO_HEADER_INDEX))
        total = std::wcstoull(clen, nullptr, 10);
    std::string chunk;
    for (;;) {
        if (cancel && cancel->load()) throw Error("Stopped", 0);
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail)) fail("the download from " + url + " broke off");
        if (avail == 0) break;
        chunk.resize(avail);
        DWORD got = 0;
        if (!WinHttpReadData(req.h, chunk.data(), avail, &got)) fail("the download from " + url + " broke off");
        sink(chunk.data(), got, total);
    }
}

}  // namespace

std::string get(const std::string& url, const std::vector<std::string>& headers, std::chrono::milliseconds timeout) {
    {
        std::lock_guard lock(g_mu);
        if (g_fetch) return g_fetch(url);
    }
    std::string body;
    request(url, headers, timeout, [&](const char* p, size_t n, std::uint64_t) {
        body.append(p, n);
        if (body.size() > (64u << 20)) throw Error("the answer from " + url + " is too large", 0);
    }, nullptr);
    return body;
}

void download(const std::string& url, const std::wstring& file, const std::vector<std::string>& headers,
              const std::function<void(std::uint64_t, std::uint64_t)>& progress, const std::atomic<bool>* cancel,
              std::chrono::milliseconds timeout) {
    Fetcher fake;
    {
        std::lock_guard lock(g_mu);
        fake = g_fetch;
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) fail("couldn't create the download file");
    std::uint64_t done = 0;
    auto put = [&](const char* p, size_t n, std::uint64_t total) {
        DWORD wrote = 0;
        if (!WriteFile(h, p, static_cast<DWORD>(n), &wrote, nullptr) || wrote != n) fail("couldn't write the download");
        done += n;
        if (progress) progress(done, total);
    };
    try {
        if (fake) {
            if (cancel && cancel->load()) throw Error("Stopped", 0);
            std::string body = fake(url);
            put(body.data(), body.size(), body.size());
        } else {
            request(url, headers, timeout, put, cancel);
        }
    } catch (...) {
        CloseHandle(h);
        DeleteFileW(file.c_str());
        throw;
    }
    CloseHandle(h);
}

Json get_json(const std::vector<std::string>& urls, std::chrono::milliseconds timeout) {
    std::string last = "no address";
    for (auto& url : urls) {
        try {
            std::string body = get(url, {"Accept: application/json"}, timeout);
            if (body.size() >= 3 && body.compare(0, 3, "\xEF\xBB\xBF") == 0) body.erase(0, 3);   // utf-8-sig
            return Json::parse(body);
        } catch (const std::exception& e) {
            last = e.what();
        }
    }
    throw std::runtime_error("could not download version data (" + last + ")");
}

}  // namespace orbit::http
