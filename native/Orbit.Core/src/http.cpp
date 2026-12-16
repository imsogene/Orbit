#include "orbit/http.h"

#include <windows.h>
#include <winhttp.h>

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

std::string get(const std::string& url, const std::vector<std::string>& headers, std::chrono::milliseconds timeout) {
    {
        std::lock_guard lock(g_mu);
        if (g_fetch) return g_fetch(url);
    }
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
    std::string body;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail)) fail("the download from " + url + " broke off");
        if (avail == 0) break;
        size_t at = body.size();
        body.resize(at + avail);
        DWORD got = 0;
        if (!WinHttpReadData(req.h, body.data() + at, avail, &got)) fail("the download from " + url + " broke off");
        body.resize(at + got);
        if (body.size() > (64u << 20)) throw Error("the answer from " + url + " is too large", 0);
    }
    return body;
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
