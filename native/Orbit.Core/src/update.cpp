// Orbit updating itself: see orbit/update.h. Ports of driver_updater.py's fetch_latest_release,
// release_notes_lines, is_newer, download_update, unpack_update and install_update.
#include "orbit/update.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <regex>

#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/http.h"
#include "orbit/winutil.h"
#include "orbit/zip.h"

namespace orbit::update {
namespace {

namespace fsys = std::filesystem;

std::string user_agent() { return "User-Agent: Orbit/" + fs::utf8(std::wstring(kAppVersion)); }

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

fsys::path work_dir() { return fsys::path(fs::gettempdir()) / L"ProDriverUpdater-update"; }

}  // namespace

std::vector<int> vkey(const std::string& v) {
    const std::string head = v.substr(0, v.find('-'));
    static const std::regex num(R"(\d+)");
    std::vector<int> out;
    for (auto it = std::sregex_iterator(head.begin(), head.end(), num); it != std::sregex_iterator() && out.size() < 4; ++it)
        out.push_back(std::stoi(it->str().substr(0, 9)));
    out.resize(4, 0);
    return out;
}

bool is_newer(const std::string& version, const std::string& than) { return vkey(version) > vkey(than); }

std::vector<std::string> notes_lines(const std::string& body, size_t limit) {
    static const std::regex marker(R"(^\s*([-*+]|\d+[.)])\s*)"), link(R"(\[([^\]]+)\]\([^)]*\))"), marks(R"([*_`]+)");
    std::vector<std::string> out;
    std::string text = body;
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    size_t start = 0;
    while (start <= text.size() && out.size() < limit) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        const size_t first = line.find_first_not_of(" \t");
        if (first != std::string::npos && line[first] == '#') continue;   // a heading, not a change
        line = std::regex_replace(line, marker, "", std::regex_constants::format_first_only);
        line = trim(std::regex_replace(std::regex_replace(line, link, "$1"), marks, ""));
        if (!line.empty()) {
            const std::wstring w = fs::wide(line);
            if (w.size() > 110) {
                std::wstring cut = w.substr(0, 107);
                while (!cut.empty() && std::iswspace(cut.back())) cut.pop_back();
                line = fs::utf8(cut) + "…";
            }
            out.push_back(line);
        }
        if (end == text.size()) break;
    }
    return out;
}

bool trusted_url(const std::string& url) {
    for (const char* name : {"ProDriverUpdater", "Orbit"})
        if (url.rfind(std::string("https://github.com/imsogene/") + name + "/releases/download/", 0) == 0) return true;
    return false;
}

Release parse_release(const Json& j) {
    if (!j.is_object()) throw Error("fail", "GitHub sent an answer that couldn't be read.");
    Release r;
    r.tag = j.value("tag_name", std::string());
    if (r.tag.find_first_of("0123456789") == std::string::npos)
        throw Error("fail", "The newest release has no version number in its tag (" + (r.tag.empty() ? std::string("none") : r.tag) + ").");
    r.version = r.tag;
    while (!r.version.empty() && (r.version[0] == 'v' || r.version[0] == 'V')) r.version.erase(0, 1);
    r.name = j.contains("name") && j["name"].is_string() && !j["name"].get<std::string>().empty() ? j["name"].get<std::string>() : r.tag;
    r.page = j.contains("html_url") && j["html_url"].is_string() ? j["html_url"].get<std::string>() : kPage;
    r.published = j.contains("published_at") && j["published_at"].is_string() ? j["published_at"].get<std::string>() : "";
    r.notes = notes_lines(j.contains("body") && j["body"].is_string() ? j["body"].get<std::string>() : "");
    const std::string want = lower(kAsset);
    if (j.contains("assets") && j["assets"].is_array())
        for (const Json& a : j["assets"]) {
            const std::string n = lower(a.value("name", std::string()));
            const std::string u = a.value("browser_download_url", std::string());
            if (n == want) {
                r.url = u;
                r.size = a.contains("size") && a["size"].is_number_unsigned() ? a["size"].get<std::uint64_t>()
                         : a.contains("size") && a["size"].is_number_integer() ? static_cast<std::uint64_t>((std::max)(0LL, a["size"].get<long long>()))
                                                                               : 0;
            } else if (n == want + ".sha256") {
                r.sha_url = u;
            }
        }
    return r;
}

namespace {
Release fetch(const std::string& url);
}

Release latest() { return fetch(kApi); }

Release for_version(const std::string& version) {
    return fetch(std::string("https://api.github.com/repos/") + kRepo + "/releases/tags/v" + version);
}

namespace {
Release fetch(const std::string& url) {
    std::string body;
    try {
        body = http::get(url, {user_agent(), "Accept: application/vnd.github+json"}, std::chrono::seconds(15));
    } catch (const http::Error& e) {
        if (e.status == 404) throw Error("none", "No releases are published on GitHub yet (or the repository is private).");
        if (e.status == 403 || e.status == 429) throw Error("busy", "GitHub is limiting requests right now. Try again in a few minutes.");
        if (e.status) throw Error("fail", std::format("GitHub answered with an error ({}).", e.status));
        throw Error("offline", "Couldn't reach GitHub. Check your internet connection.");
    }
    Json j;
    try {
        j = Json::parse(body);
    } catch (...) {
        throw Error("fail", "GitHub sent an answer that couldn't be read.");
    }
    return parse_release(j);
}
}  // namespace

std::wstring download(const Release& r, const std::function<void(std::uint64_t, std::uint64_t)>& progress, const std::atomic<bool>* cancel) {
    if (!trusted_url(r.url) || lower(r.url).size() < 4 || lower(r.url).substr(lower(r.url).size() - 4) != ".zip")
        throw Error("bad", std::string("The release has no ") + kAsset + " to download.");
    std::error_code ec;
    fsys::create_directories(work_dir(), ec);
    std::wstring ver = fs::wide(r.version);
    ver.erase(std::remove_if(ver.begin(), ver.end(), [](wchar_t c) { return !(std::iswalnum(c) || c == L'.'); }), ver.end());
    const fsys::path dest = work_dir() / (L"Orbit-" + ver + L".zip");
    const fsys::path part = fsys::path(dest.wstring() + L".part");
    struct Tidy {
        fsys::path p;
        ~Tidy() {
            std::error_code e;
            fsys::remove(p, e);
        }
    } tidy{part};
    try {
        http::download(r.url, part.wstring(), {user_agent()}, progress, cancel, std::chrono::seconds(60));
    } catch (const http::Error& e) {
        if (cancel && cancel->load()) throw Error("cancel", "Download cancelled.");
        throw Error("offline", std::string("The download stopped (") + e.what() + ").");
    }
    {
        std::ifstream f(part, std::ios::binary);
        char head[2]{};
        f.read(head, 2);
        if (f.gcount() != 2 || head[0] != 'P' || head[1] != 'K') throw Error("bad", "The download isn't a zip of Orbit, so it was not used.");
    }
    if (r.size && fsys::file_size(part, ec) != r.size) throw Error("bad", "The download was incomplete. Please try again.");
    if (!r.sha_url.empty()) {
        if (!trusted_url(r.sha_url)) throw Error("bad", "The release's checksum file is in an unexpected place.");
        std::string text;
        try {
            text = http::get(r.sha_url, {user_agent()}, std::chrono::seconds(30)).substr(0, 4096);
        } catch (const http::Error& e) {
            throw Error("offline", std::string("The checksum couldn't be read (") + e.what() + ").");
        }
        static const std::regex hex(R"([0-9a-fA-F]{64})");
        std::smatch m;
        if (!std::regex_search(text, m, hex) || lower(m.str()) != lower(win::file_hash_hex(part.wstring(), L"SHA256")))
            throw Error("bad", "The download's checksum doesn't match the release, so it was deleted.");
    }
    if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) throw Error("fail", "The download couldn't be kept.");
    return dest.wstring();
}

std::wstring unpack(const std::wstring& zip_path) {
    const fsys::path out = fsys::path(zip_path).replace_extension();
    std::error_code ec;
    fsys::remove_all(out, ec);
    std::ifstream f(fsys::path(zip_path), std::ios::binary);
    if (!f) throw Error("bad", "The update couldn't be opened.");
    const std::string data((std::istreambuf_iterator<char>(f)), {});
    try {
        zip::extract(data, out.wstring());
    } catch (const std::exception& e) {
        throw Error("bad", std::string("The update couldn't be unpacked (") + e.what() + ").");
    }
    for (const fsys::path& c : {out, out / L"Orbit"})
        if (fsys::is_regular_file(c / L"Orbit.exe", ec)) return c.wstring();
    throw Error("bad", "The update's zip doesn't hold Orbit.exe.");
}

void install(const std::wstring& new_folder) {
    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    const fsys::path app = fsys::path(self).parent_path();
    // can Orbit write in its own folder?
    {
        const fsys::path probe = app / L".orbit-update-probe";
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) throw Error("fail", "Windows won't let Orbit replace its own files in this folder.");
        CloseHandle(h);
    }
    const fsys::path helper = app / L"OrbitUpdate.exe";
    std::error_code ec;
    if (!fsys::is_regular_file(helper, ec)) throw Error("fail", "OrbitUpdate.exe is missing from Orbit's folder.");
    // (run from %TEMP%: the copy in Orbit's folder is replaced too)
    fsys::create_directories(work_dir(), ec);
    const fsys::path run = work_dir() / L"OrbitUpdate.exe";
    if (!CopyFileW(helper.c_str(), run.c_str(), FALSE)) throw Error("fail", "Couldn't prepare the installer.");
    std::wstring cmd = L"\"" + run.wstring() + L"\" --pid " + std::to_wstring(GetCurrentProcessId()) + L" --app \"" + app.wstring() + L"\" --new \"" +
                       fsys::path(new_folder).wstring() + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(run.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                        work_dir().c_str(), &si, &pi))
        throw Error("fail", std::format("Couldn't start the installer (error {}).", GetLastError()));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

}  // namespace orbit::update
