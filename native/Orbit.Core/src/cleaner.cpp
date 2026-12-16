// Port of pdu_core's System / browser cleaner (CLEAN_TARGETS .. running_processes, recycle,
// restore_from_recycle). Python semantics kept: os.scandir order, DirEntry links, realpath /
// normcase containment checks, and the exception names written into "errors".
#include "orbit/cleaner.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <set>

#include "orbit/fs.h"
#include "orbit/pytext.h"
#include "orbit/settings.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace orbit::cleaner {
namespace {

using fs::utf8;

// The Python exception a Windows error becomes (PC/errmap.h, then the errno's OSError subclass).
const char* exception_name(DWORD e) {
    switch (e) {
        case 2: case 3: case 15: case 18: case 53: case 67: case 123: case 161: case 206:
            return "FileNotFoundError";
        case 5: case 16: case 65: case 82: case 83: case 108: case 132: case 158: case 167:
            return "PermissionError";
        case 80: case 183:
            return "FileExistsError";
        case 267:
            return "NotADirectoryError";
        case 89: case 164: case 215:
            return "BlockingIOError";
        case 109:
            return "BrokenPipeError";
        case 128: case 129:
            return "ChildProcessError";
        default:
            if (e >= 19 && e <= 36) return "PermissionError";
            return "OSError";
    }
}

struct Cleaner {
    bool remove;
    double cutoff;     // files changed after this are "recent" (0: no cutoff)
    Json& stats;
    const SkipFn* skip = nullptr;   // paths never touched (the Exclude list); null: none

    bool skipped_by_rule(const std::wstring& path) {
        if (!skip || !*skip || !(*skip)(path)) return false;
        stats["excluded"] = stats.value("excluded", std::int64_t{0}) + 1;
        return true;
    }

    void note(const std::wstring& path, DWORD err) {
        stats["skipped"] = stats["skipped"].get<std::int64_t>() + 1;
        if (stats["errors"].size() < 5) stats["errors"].push_back(utf8(path) + ": " + exception_name(err));
    }
    void add(std::uint64_t bytes) {
        stats["bytes"] = stats["bytes"].get<std::int64_t>() + static_cast<std::int64_t>(bytes);
        stats["files"] = stats["files"].get<std::int64_t>() + 1;
    }

    // os.unlink as Python does it on Windows: a directory link is removed with RemoveDirectory.
    static DWORD unlink(const std::wstring& path) {
        const DWORD a = ::GetFileAttributesW(path.c_str());
        const bool dir_link = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && (a & FILE_ATTRIBUTE_REPARSE_POINT);
        const BOOL ok = dir_link ? ::RemoveDirectoryW(path.c_str()) : ::DeleteFileW(path.c_str());
        return ok ? 0 : ::GetLastError();
    }

    static bool is_permission(DWORD e) {
        return std::string(exception_name(e)) == "PermissionError";
    }

    // handle_file: true if the file is gone / would be removed.
    bool handle_file(const std::wstring& path, std::uint64_t size_in, double mtime, bool is_link) {
        if (cutoff != 0 && mtime > cutoff) {
            stats["recent"] = stats["recent"].get<std::int64_t>() + 1;
            return false;
        }
        const std::uint64_t size = is_link ? 0 : size_in;
        if (!remove) {
            add(size);
            return true;
        }
        DWORD err = unlink(path);
        if (err && is_permission(err)) {
            if (is_link) {
                err = ::RemoveDirectoryW(path.c_str()) ? 0 : ::GetLastError();       // a directory symlink
            } else {
                const DWORD a = ::GetFileAttributesW(path.c_str());                  // read-only: clear it, once
                if (a != INVALID_FILE_ATTRIBUTES && !::SetFileAttributesW(path.c_str(), a & ~FILE_ATTRIBUTE_READONLY)) {
                    err = ::GetLastError();
                } else if (a == INVALID_FILE_ATTRIBUTES) {
                    err = ::GetLastError();
                } else {
                    err = unlink(path);
                }
            }
        }
        if (err) {
            note(path, err);
            return false;
        }
        add(size);
        return true;
    }

    bool visit(const std::wstring& d, bool top) {
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(d);
        } catch (const fs::OsError& e) {
            note(d, e.winerror);
            return false;
        }
        bool emptied = true;
        for (const auto& e : entries) {
            if (skipped_by_rule(e.path)) {
                emptied = false;
                continue;
            }
            const bool link = e.is_symlink() || e.is_reparse();
            if (e.is_dir() && !link) {
                if (!visit(e.path, false)) emptied = false;
            } else if (link && e.is_dir()) {
                // a directory link (junction): remove only the link itself, never what it points to
                if (remove && !::RemoveDirectoryW(e.path.c_str())) {
                    note(e.path, ::GetLastError());
                    emptied = false;
                }
            } else if (!handle_file(e.path, e.size, e.mtime, link)) {
                emptied = false;
            }
        }
        if (remove && !top && emptied && !::RemoveDirectoryW(d.c_str())) emptied = false;
        return emptied;
    }
};

bool safe_dir(const std::wstring& path, bool temp_like) {
    // Never a drive root, a very shallow folder, or (for temp) a folder not named temp / tmp.
    const std::wstring real = fs::realpath(path);
    if (!fs::isdir(real)) return false;
    std::wstring n = fs::normpath(real);
    std::replace(n.begin(), n.end(), L'\\', L'/');
    size_t parts = 0, start = 0;
    for (size_t i = 0; i <= n.size(); ++i) {
        if (i == n.size() || n[i] == L'/') {
            const std::wstring x = n.substr(start, i - start);
            if (!x.empty() && x.back() != L':') ++parts;
            start = i + 1;
        }
    }
    if (parts < 2) return false;
    if (temp_like) {
        const std::wstring b = fs::py_lower(fs::basename(real));
        if (b != L"temp" && b != L"tmp") return false;
    }
    return true;
}

std::vector<std::wstring> dump_roots() {
    std::vector<std::wstring> out;
    for (const auto& [var, leaf] : {std::pair{L"LOCALAPPDATA", L"CrashDumps"}, std::pair{L"SystemRoot", L"Minidump"}}) {
        const std::wstring base = fs::env_or(var);
        const std::wstring p = base.empty() ? L"" : fs::join(base, leaf);
        if (!p.empty() && safe_dir(p, false)) out.push_back(p);
    }
    return out;
}

std::vector<std::wstring> wer_roots() {
    std::vector<std::wstring> out;
    for (const wchar_t* var : {L"ProgramData", L"LOCALAPPDATA"}) {
        const std::wstring base = fs::env_or(var);
        for (const wchar_t* leaf : {L"ReportArchive", L"ReportQueue"}) {
            const std::wstring p = base.empty() ? L"" : fs::join({base, L"Microsoft", L"Windows", L"WER", leaf});
            if (!p.empty() && safe_dir(p, false)) out.push_back(p);
        }
    }
    return out;
}

Json item(const std::string& label, const std::vector<std::wstring>& paths, const Json& s, const char* kind, bool rmdir,
          const std::wstring& root) {
    Json it = Json::object();
    it["label"] = label;
    Json p = Json::array();
    for (const auto& x : paths) p.push_back(utf8(x));
    it["paths"] = std::move(p);
    it["bytes"] = s["bytes"];
    it["files"] = s["files"];
    it["kind"] = kind;
    it["rmdir"] = rmdir;
    it["root"] = utf8(root);
    return it;
}

Json scan_children(const std::wstring& root, double min_age, bool rmdir, const std::atomic<bool>* cancel) {
    Json items = Json::array();
    std::vector<std::wstring> loose;
    std::vector<fs::Entry> entries;
    try {
        entries = fs::scandir(root);
    } catch (const fs::OsError&) {
        return items;
    }
    for (const auto& e : entries) {
        if (cancel && cancel->load()) break;
        if (e.is_symlink() || e.is_reparse()) continue;   // never follow or remove links
        if (e.is_dir()) {
            Json s = empty_stats();
            walk_clean(e.path, false, min_age, s);
            if (s["files"].get<std::int64_t>() || s["bytes"].get<std::int64_t>()) {
                items.push_back(item(utf8(e.name), {e.path}, s, "folder", rmdir, root));
            }
        } else {
            loose.push_back(e.path);
        }
    }
    if (!loose.empty()) {
        Json s = empty_stats();
        for (const auto& p : loose) walk_clean(p, false, min_age, s);
        if (s["files"].get<std::int64_t>()) {
            const std::wstring where = fs::join(fs::basename(fs::dirname(root)), fs::basename(root));
            items.push_back(item("Loose files in " + utf8(where), loose, s, "files", false, root));
        }
    }
    return items;
}

void append(Json& to, const Json& more) {
    for (const auto& x : more) to.push_back(x);
}

std::string with_commas(std::int64_t whole) {
    std::string digits = std::to_string(whole < 0 ? -whole : whole), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out.push_back(',');
        out.push_back(digits[i]);
    }
    return (whole < 0 ? "-" : "") + out;
}

}  // namespace

const std::vector<Target>& targets() {
    static const std::vector<Target> t = {
        {"temp", "System temp files", true, false, "User and Windows temp folders (files older than 24 hours)"},
        {"chrome_cache", "Chrome cache", true, false, "Cached pages, scripts and images"},
        {"edge_cache", "Edge cache", true, false, "Cached pages, scripts and images"},
        {"wer", "Error reports", true, false, "Windows Error Reporting files"},
        {"dumps", "Crash dumps", false, false, "Memory dumps saved when something crashed"},
        {"recycle", "Recycle Bin", false, false, "Permanently empties the Recycle Bin on all drives"},
        {"chrome_cookies", "Chrome cookies", false, true, "You will be logged out of websites"},
        {"edge_cookies", "Edge cookies", false, true, "You will be logged out of websites"},
        {"dev_caches", "Developer caches", false, false, "Download caches of npm, Yarn, pip, uv, NuGet, Gradle, Go and Cargo"},
        {"junk_installers", "Old installers", false, false, "Setup files of programs that are already installed"},
        {"junk_leftovers", "Leftover app folders", false, false, "Folders left behind by programs you removed"},
        {"junk_large", "Large unused files", false, false, "Big files you haven't opened in months"},
        {"junk_dups", "Duplicate files", false, false, "Extra copies of the same file"},
    };
    return t;
}

const char* about(const std::string& id) {
    static const std::pair<const char*, const char*> text[] = {
        {"temp", "Windows and your apps create temporary files while they work and often leave them behind. Files changed in "
                 "the last 24 hours are always kept, because a program may still be using them. Everything listed here can "
                 "be deleted safely."},
        {"chrome_cache", "Chrome keeps copies of pages, scripts and images so websites open faster. Deleting the cache frees "
                         "space and you stay signed in; sites may load a little slower the first time you visit them again."},
        {"edge_cache", "Edge keeps copies of pages, scripts and images so websites open faster. Deleting the cache frees "
                       "space and you stay signed in; sites may load a little slower the first time you visit them again."},
        {"dumps", "When a program or Windows crashes, a memory dump can be saved to help find the cause. Unless you are "
                  "troubleshooting a crash right now, they are safe to delete."},
        {"dev_caches", "Programming tools (npm, pip, NuGet, Gradle, Go, Cargo...) keep copies of every package they download. "
                       "Clearing them frees space; a tool downloads a package again the next time a project needs it. Your "
                       "projects and installed packages are not touched."},
        {"wer", "Windows Error Reporting keeps copies of problem reports about apps and Windows that were already sent or "
                "are waiting to be sent. They are safe to delete."},
        {"recycle", "Files you delete stay in the Recycle Bin until it is emptied. Emptying it is permanent - these files "
                    "cannot be restored afterwards."},
        {"chrome_cookies", "Cookies keep you signed in to websites and remember your site settings. Deleting them signs you "
                           "out of every website in Chrome."},
        {"edge_cookies", "Cookies keep you signed in to websites and remember your site settings. Deleting them signs you "
                         "out of every website in Edge."},
    };
    for (const auto& [k, v] : text)
        if (id == k) return v;
    return nullptr;
}

std::string fmt_mb(double bytes) {
    // f"{n / 1048576:,.2f} MB"
    char buf[64];
    const double mb = bytes / 1048576.0;
    std::snprintf(buf, sizeof buf, "%.2f", mb);
    std::string s(buf);
    const size_t dot = s.find('.');
    const std::string whole = s.substr(0, dot), frac = s.substr(dot);
    const bool neg = !whole.empty() && whole[0] == '-';
    return with_commas((neg ? -1 : 1) * std::stoll(neg ? whole.substr(1) : whole)) + frac + " MB";
}

Json empty_stats() {
    Json s = Json::object();
    s["bytes"] = 0;
    s["files"] = 0;
    s["skipped"] = 0;
    s["recent"] = 0;
    s["errors"] = Json::array();
    return s;
}

void walk_clean(const std::wstring& root, bool remove, double min_age, Json& stats, const SkipFn& skip) {
    for (const char* k : {"bytes", "files", "skipped", "recent"})
        if (!stats.contains(k)) stats[k] = 0;
    if (!stats.contains("errors")) stats["errors"] = Json::array();
    Cleaner c{remove, min_age ? unix_now() - min_age : 0.0, stats, &skip};
    if (c.skipped_by_rule(root)) return;
    try {
        if (fs::islink(root)) return;
        if (fs::isdir(root)) {
            c.visit(root, true);
        } else if (fs::isfile(root)) {
            const fs::Stat st = fs::stat(root);
            c.handle_file(root, st.size, st.mtime, false);
        }
    } catch (const fs::OsError& e) {
        c.note(root, e.winerror);
    }
}

std::vector<std::wstring> temp_roots() {
    std::vector<std::wstring> cands = {fs::gettempdir(), fs::env_or(L"TEMP"), fs::env_or(L"TMP")};
    const std::wstring la = fs::env_or(L"LOCALAPPDATA"), sr = fs::env_or(L"SystemRoot");
    cands.push_back(la.empty() ? L"" : fs::join(la, L"Temp"));
    cands.push_back(sr.empty() ? L"" : fs::join(sr, L"Temp"));
    std::vector<std::wstring> out;
    std::set<std::wstring> seen;
    for (const auto& c : cands) {
        if (c.empty() || !safe_dir(c, true)) continue;
        const std::wstring key = fs::normcase(fs::realpath(c));
        if (seen.insert(key).second) out.push_back(c);
    }
    return out;
}

std::vector<std::wstring> chromium_profiles(const std::wstring& user_data) {
    std::vector<std::wstring> out, names;
    try {
        names = fs::listdir(user_data);
    } catch (const fs::OsError&) {
        return out;
    }
    std::sort(names.begin(), names.end(), fs::py_less);
    for (const auto& n : names) {
        bool match = n == L"Default" || n == L"Guest Profile";
        if (!match && n.rfind(L"Profile ", 0) == 0 && n.size() > 8) {   // re.fullmatch(r"Profile \d+", n)
            const auto rest = py::to_u32(utf8(n.substr(8)));
            match = std::all_of(rest.begin(), rest.end(), [](char32_t c) { return py::digit_value(c) >= 0; });
        }
        if (match) {
            const std::wstring full = fs::join(user_data, n);
            if (fs::isdir(full)) out.push_back(full);
        }
    }
    return out;
}

std::wstring browser_user_data(const std::string& browser) {
    const std::wstring base = fs::env_or(L"LOCALAPPDATA");
    if (base.empty()) return L"";
    return browser == "chrome" ? fs::join({base, L"Google", L"Chrome", L"User Data"})
                               : fs::join({base, L"Microsoft", L"Edge", L"User Data"});
}

std::vector<std::pair<std::string, std::wstring>> dev_cache_dirs() {
    const std::wstring la = fs::env_or(L"LOCALAPPDATA"), ra = fs::env_or(L"APPDATA"), home = fs::expanduser(L"~");
    const std::vector<std::pair<std::string, std::wstring>> all = {
        {"npm cache", fs::join(la, L"npm-cache")}, {"npm cache", fs::join(ra, L"npm-cache")},
        {"Yarn cache", fs::join({la, L"Yarn", L"Cache"})}, {"pip cache", fs::join({la, L"pip", L"Cache"})},
        {"uv cache", fs::join({la, L"uv", L"cache"})}, {"NuGet HTTP cache", fs::join({la, L"NuGet", L"v3-cache"})},
        {"NuGet plugins cache", fs::join({la, L"NuGet", L"plugins-cache"})},
        {"Gradle caches", fs::join({home, L".gradle", L"caches"})}, {"Go build cache", fs::join(la, L"go-build")},
        {"Cargo download cache", fs::join({home, L".cargo", L"registry", L"cache"})},
        {"Composer cache", fs::join(la, L"Composer")},
    };
    std::set<std::wstring> seen;
    std::vector<std::pair<std::string, std::wstring>> keep;
    for (const auto& [label, path] : all) {
        const std::wstring key = fs::normcase(path);
        if (!path.empty() && !seen.count(key) && fs::isdir(path) && !fs::islink(path)) {
            seen.insert(key);
            keep.push_back({label, path});
        }
    }
    return keep;
}

std::vector<std::wstring> target_paths(const std::string& id) {
    if (id == "temp") return temp_roots();
    std::vector<std::wstring> paths;
    if (id.rfind("chrome_", 0) == 0 || id.rfind("edge_", 0) == 0) {
        const auto us = id.find('_');
        const std::string browser = id.substr(0, us), kind = id.substr(us + 1);
        for (const auto& prof : chromium_profiles(browser_user_data(browser))) {
            const std::vector<std::vector<std::wstring>> names =
                kind == "cache" ? std::vector<std::vector<std::wstring>>{{L"Cache"}, {L"Code Cache"}, {L"GPUCache"}}
                                : std::vector<std::vector<std::wstring>>{{L"Network", L"Cookies"}, {L"Network", L"Cookies-journal"},
                                                                         {L"Cookies"}, {L"Cookies-journal"}};
            for (const auto& n : names) {
                std::wstring full = prof;
                for (const auto& part : n) full = fs::join(full, part);
                if (fs::exists(full)) paths.push_back(full);
            }
        }
    }
    return paths;
}

Json analyze_target(const std::string& id) {
    if (id == "recycle") {
        const auto [size, items] = recycle_info();
        Json s = empty_stats();
        s["bytes"] = size;
        s["files"] = items;
        return s;
    }
    Json s = empty_stats();
    for (const auto& p : target_paths(id)) walk_clean(p, false, id == "temp" ? kTempMinAge : 0, s);
    return s;
}

Json clean_target(const std::string& id) {
    if (id == "recycle") {
        const auto [size, items] = recycle_info();
        if (items) recycle_empty();
        Json s = empty_stats();
        s["bytes"] = size;
        s["files"] = items;
        return s;
    }
    Json s = empty_stats();
    for (const auto& p : target_paths(id)) walk_clean(p, true, id == "temp" ? kTempMinAge : 0, s);
    return s;
}

std::pair<std::int64_t, std::int64_t> recycle_info(const std::wstring& root) {
    SHQUERYRBINFO info{};
    info.cbSize = sizeof info;
    const HRESULT hr = ::SHQueryRecycleBinW(root.empty() ? nullptr : root.c_str(), &info);
    if (hr != S_OK) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "(0x%08lX)", static_cast<unsigned long>(hr));
        throw std::runtime_error((root.empty() ? std::string("SHQueryRecycleBin") : "SHQueryRecycleBin(" + utf8(root) + ")") +
                                 " failed " + buf);
    }
    return {info.i64Size, info.i64NumItems};
}

void recycle_empty(const std::wstring& root) {
    const HRESULT hr = ::SHEmptyRecycleBinW(nullptr, root.empty() ? nullptr : root.c_str(),
                                            SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
    if (hr != S_OK && hr != static_cast<HRESULT>(0x8000FFFF)) {   // S_OK, or "already empty"
        char buf[32];
        std::snprintf(buf, sizeof buf, "(0x%08lX)", static_cast<unsigned long>(hr));
        throw std::runtime_error((root.empty() ? std::string("SHEmptyRecycleBin") : "SHEmptyRecycleBin(" + utf8(root) + ")") +
                                 " failed " + buf);
    }
}

Json list_drives() {
    Json out = Json::array();
    wchar_t buf[512]{};
    ::GetLogicalDriveStringsW(512, buf);
    const UINT old = ::SetErrorMode(SEM_FAILCRITICALERRORS);   // no "insert a disk" pop-ups
    for (const wchar_t* r = buf; *r; r += wcslen(r) + 1) {
        const std::wstring root = r;
        const UINT type = ::GetDriveTypeW(root.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        ULARGE_INTEGER free{}, total{};
        if (!::GetDiskFreeSpaceExW(root.c_str(), nullptr, &total, &free) || !total.QuadPart) continue;
        wchar_t label[261]{}, fsname[261]{};
        ::GetVolumeInformationW(root.c_str(), label, 261, nullptr, nullptr, nullptr, fsname, 261);
        std::wstring letter = root.substr(0, 2);
        for (auto& c : letter) c = static_cast<wchar_t>(std::towupper(c));
        Json d = Json::object();
        d["letter"] = utf8(letter);
        d["label"] = utf8(label);
        d["fs"] = utf8(fsname);
        d["total"] = total.QuadPart;
        d["free"] = free.QuadPart;
        d["used"] = total.QuadPart - free.QuadPart;
        d["pct"] = 100.0 * static_cast<double>(total.QuadPart - free.QuadPart) / static_cast<double>(total.QuadPart);
        d["removable"] = type == DRIVE_REMOVABLE;
        out.push_back(std::move(d));
    }
    ::SetErrorMode(old);
    return out;
}

Json clean_items(const std::string& id, const std::atomic<bool>* cancel) {
    Json items = Json::array();
    if (id == "recycle") {
        for (const auto& d : list_drives()) {
            const std::wstring root = fs::wide(d["letter"].get<std::string>()) + L"\\";
            std::pair<std::int64_t, std::int64_t> info;
            try {
                info = recycle_info(root);
            } catch (const std::exception&) {
                continue;
            }
            if (info.second) {
                Json it = Json::object();
                it["label"] = "Recycle Bin on " + d["letter"].get<std::string>();
                it["paths"] = Json::array();
                it["drive"] = utf8(root);
                it["bytes"] = info.first;
                it["files"] = info.second;
                it["kind"] = "bin";
                it["rmdir"] = false;
                it["root"] = utf8(root);
                items.push_back(std::move(it));
            }
        }
    } else if (id == "temp") {
        for (const auto& r : temp_roots()) append(items, scan_children(r, kTempMinAge, true, cancel));
    } else if (id == "chrome_cache" || id == "edge_cache") {
        for (const auto& prof : chromium_profiles(browser_user_data(id.substr(0, id.find('_'))))) {
            for (const wchar_t* leaf : {L"Cache", L"Code Cache", L"GPUCache"}) {
                const std::wstring full = fs::join(prof, leaf);
                if (fs::isdir(full) && !fs::islink(full)) {
                    Json s = empty_stats();
                    walk_clean(full, false, 0, s);
                    if (s["files"].get<std::int64_t>()) {
                        items.push_back(item(utf8(fs::basename(prof)) + " \xC2\xB7 " + utf8(leaf), {full}, s, "folder", false, full));
                    }
                }
            }
        }
    } else if (id == "chrome_cookies" || id == "edge_cookies") {
        for (const auto& prof : chromium_profiles(browser_user_data(id.substr(0, id.find('_'))))) {
            std::vector<std::wstring> paths;
            for (const auto& p : {fs::join({prof, L"Network", L"Cookies"}), fs::join({prof, L"Network", L"Cookies-journal"}),
                                  fs::join(prof, L"Cookies"), fs::join(prof, L"Cookies-journal")})
                if (fs::isfile(p)) paths.push_back(p);
            if (!paths.empty()) {
                Json s = empty_stats();
                for (const auto& p : paths) walk_clean(p, false, 0, s);
                items.push_back(item(utf8(fs::basename(prof)) + " cookies", paths, s, "cookie", false, prof));
            }
        }
    } else if (id == "dumps") {
        for (const auto& r : dump_roots()) append(items, scan_children(r, 0, true, cancel));
        const std::wstring sr = fs::env_or(L"SystemRoot");
        const std::wstring full = fs::join(sr, L"MEMORY.DMP");
        if (!sr.empty() && fs::isfile(full)) {
            Json s = empty_stats();
            walk_clean(full, false, 0, s);
            items.push_back(item("MEMORY.DMP (full crash dump)", {full}, s, "file", false, full));
        }
    } else if (id == "wer") {
        for (const auto& r : wer_roots()) append(items, scan_children(r, 0, true, cancel));
    } else if (id == "dev_caches") {
        for (const auto& [label, path] : dev_cache_dirs()) {
            Json s = empty_stats();
            walk_clean(path, false, 0, s);
            if (s["files"].get<std::int64_t>()) items.push_back(item(label, {path}, s, "folder", false, path));
        }
    }
    std::stable_sort(items.begin(), items.end(),
                     [](const Json& a, const Json& b) { return a["bytes"].get<std::int64_t>() > b["bytes"].get<std::int64_t>(); });
    return items;
}

Json clean_item(const std::string& id, const Json& it) {
    Json stats = empty_stats();
    if (it["kind"] == "bin") {
        recycle_empty(fs::wide(it["drive"].get<std::string>()));
        stats["bytes"] = it["bytes"];
        stats["files"] = it["files"];
        return stats;
    }
    const double min_age = id == "temp" ? kTempMinAge : 0;
    const std::wstring root = fs::wide(it["root"].get<std::string>());
    std::wstring root_real = fs::normcase(fs::realpath(root));
    std::wstring root_prefix = root_real;
    while (!root_prefix.empty() && (root_prefix.back() == L'\\' || root_prefix.back() == L'/')) root_prefix.pop_back();
    root_prefix += L'\\';
    for (const auto& pj : it["paths"]) {
        const std::wstring p = fs::wide(pj.get<std::string>());
        const std::wstring real = fs::normcase(fs::realpath(p));
        if (!(real == root_real || real.rfind(root_prefix, 0) == 0)) {
            stats["skipped"] = stats["skipped"].get<std::int64_t>() + 1;
            stats["errors"].push_back(utf8(p) + ": outside " + it["root"].get<std::string>() + " - left alone");
            continue;
        }
        walk_clean(p, true, min_age, stats);
        if (it.value("rmdir", false) && real != root_real && fs::isdir(p) && !fs::islink(p)) {
            ::RemoveDirectoryW(p.c_str());   // (only succeeds when it is now empty)
        }
    }
    return stats;
}

std::vector<std::string> running_processes() {
    std::set<std::string> names;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{sizeof pe};
    if (::Process32FirstW(snap, &pe)) {
        do {
            names.insert(utf8(fs::py_lower(pe.szExeFile)));
        } while (::Process32NextW(snap, &pe));
    }
    ::CloseHandle(snap);
    return {names.begin(), names.end()};
}

void recycle(const std::wstring& path) {
    // FOF_WANTNUKEWARNING: without it, FOF_NOCONFIRMATION makes Windows delete for good, without
    // asking, anything too big for the Recycle Bin (or on a drive whose bin is off). With it Windows
    // asks first, and a "No" comes back as an aborted operation, reported as not moved.
    std::wstring from = fs::abspath(path);
    from.push_back(L'\0');   // (a double-null-terminated list)
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING;
    const int rc = ::SHFileOperationW(&op);
    if (rc != 0 || op.fAnyOperationsAborted) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "Windows couldn't move it to the Recycle Bin (code %#x)", static_cast<unsigned>(rc));
        throw std::runtime_error(buf);
    }
}

std::pair<bool, std::string> restore_from_recycle(const std::wstring& input) {
    // As the Python app (which asked Shell.Application through PowerShell): among the Recycle Bin's
    // items deleted from that folder with that name, the newest goes back; its $I info file is removed.
    using Microsoft::WRL::ComPtr;
    if (fs::exists(input)) return {false, "Something with that name is already back in its place."};
    const std::wstring want = fs::abspath(input);
    std::wstring dir = fs::dirname(want);
    const std::wstring n = fs::basename(want), nb = fs::splitext(n).first;
    auto trim = [](std::wstring s) {
        while (!s.empty() && s.back() == L'\\') s.pop_back();
        return s;
    };
    // PowerShell's -eq / -ne on strings: equal ignoring case (current culture), as the Python app compared them
    auto ieq = [](const std::wstring& a, const std::wstring& b) {
        return ::CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                 static_cast<int>(b.size()), nullptr, nullptr, 0) == CSTR_EQUAL;
    };
    const bool com = SUCCEEDED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    struct Uninit {
        bool on;
        ~Uninit() { if (on) ::CoUninitialize(); }
    } uninit{com};
    ComPtr<IShellItem> bin;
    if (FAILED(::SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&bin))))
        return {false, "Couldn't open the Recycle Bin"};
    ComPtr<IEnumShellItems> items;
    if (FAILED(bin->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items))))
        return {false, "Couldn't open the Recycle Bin"};
    // (the Recycle Bin's own properties, looked up by their canonical names)
    PROPERTYKEY key_from{}, key_date{};
    if (FAILED(::PSGetPropertyKeyFromName(L"System.Recycle.DeletedFrom", &key_from)) ||
        FAILED(::PSGetPropertyKeyFromName(L"System.Recycle.DateDeleted", &key_date)))
        return {false, "Couldn't read the Recycle Bin"};
    // (an item's name is its name inside the Recycle Bin folder, as Shell.Application's FolderItem.Name
    // gives it: SIGDN_PARENTRELATIVE; the normal display name of a deleted item is its whole old path)
    std::wstring best_src;
    FILETIME best_t{0, 0};
    bool found = false;
    ComPtr<IShellItem> si;
    while (items->Next(1, &si, nullptr) == S_OK) {
        ComPtr<IShellItem2> s2;
        if (SUCCEEDED(si.As(&s2))) {
            PWSTR from = nullptr, name = nullptr, real = nullptr;
            std::wstring f, nm, rp;
            if (SUCCEEDED(s2->GetString(key_from, &from)) && from) f = from;
            if (SUCCEEDED(s2->GetDisplayName(SIGDN_PARENTRELATIVE, &name)) && name) nm = name;
            if (SUCCEEDED(s2->GetDisplayName(SIGDN_FILESYSPATH, &real)) && real) rp = real;
            ::CoTaskMemFree(from);
            ::CoTaskMemFree(name);
            ::CoTaskMemFree(real);
            const std::wstring ext = fs::splitext(fs::basename(rp)).second;
            if (ieq(trim(f), trim(dir)) && (ieq(nm, n) || ieq(nm, nb) || ieq(nm + ext, n))) {
                FILETIME t{0, 0};
                s2->GetFileTime(key_date, &t);
                if (!found || ::CompareFileTime(&t, &best_t) >= 0) {
                    best_t = t;
                    best_src = rp;
                    found = true;
                }
            }
        }
        si.Reset();
    }
    if (!found) return {false, "It's no longer in the Recycle Bin (emptied, or restored already)."};
    ::SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (!::MoveFileExW(best_src.c_str(), want.c_str(), MOVEFILE_COPY_ALLOWED)) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "Windows didn't move it back (error %lu)", ::GetLastError());
        return {false, buf};
    }
    const std::wstring src_name = fs::basename(best_src);
    const std::wstring info = fs::join(fs::dirname(best_src), L"$I" + (src_name.size() > 2 ? src_name.substr(2) : L""));
    if (fs::exists(info)) ::DeleteFileW(info.c_str());
    return {true, "Restored " + utf8(want)};
}

Json recycle_bin_entries(const std::wstring& contains) {
    using Microsoft::WRL::ComPtr;
    Json out = Json::array();
    const bool com = SUCCEEDED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    PROPERTYKEY key_from{}, key_date{};
    ComPtr<IShellItem> bin;
    ComPtr<IEnumShellItems> items;
    if (SUCCEEDED(::PSGetPropertyKeyFromName(L"System.Recycle.DeletedFrom", &key_from)) &&
        SUCCEEDED(::PSGetPropertyKeyFromName(L"System.Recycle.DateDeleted", &key_date)) &&
        SUCCEEDED(::SHGetKnownFolderItem(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&bin))) &&
        SUCCEEDED(bin->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) {
        ComPtr<IShellItem> si;
        while (items->Next(1, &si, nullptr) == S_OK) {
            ComPtr<IShellItem2> s2;
            if (SUCCEEDED(si.As(&s2))) {
                PWSTR from = nullptr, name = nullptr, real = nullptr;
                const HRESULT h1 = s2->GetString(key_from, &from);
                s2->GetDisplayName(SIGDN_PARENTRELATIVE, &name);
                s2->GetDisplayName(SIGDN_FILESYSPATH, &real);
                const std::wstring f = from ? from : L"", nm = name ? name : L"", rp = real ? real : L"";
                ::CoTaskMemFree(from);
                ::CoTaskMemFree(name);
                ::CoTaskMemFree(real);
                if (f.find(contains) != std::wstring::npos || nm.find(contains) != std::wstring::npos) {
                    char hr[16];
                    std::snprintf(hr, sizeof hr, "0x%08lX", static_cast<unsigned long>(h1));
                    out.push_back(Json::array({utf8(f), utf8(nm), utf8(rp), hr}));
                }
            }
            si.Reset();
        }
    }
    if (com) ::CoUninitialize();
    return out;
}

}  // namespace orbit::cleaner
