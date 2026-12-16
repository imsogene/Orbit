// Port of pdu_core's Purge (PURGE_KINDS .. remove_tree) and Installers (INSTALLER_EXTS .. find_installers),
// including Python zipfile's reading of an archive's file names (central directory, ZIP64, cp437 or
// UTF-8 names, '\' made '/', cut at a NUL) for "Installer archive".
#include "orbit/purge.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "orbit/fs.h"
#include "orbit/pytext.h"
#include "orbit/settings.h"

namespace orbit::purge {
namespace {

using fs::utf8;
using std::wstring;

struct Kind {
    const char* label;
    std::vector<const wchar_t*> need;   // empty: always
};
const std::map<wstring, Kind>& kinds() {
    static const std::map<wstring, Kind> k = {
        {L"node_modules", {"Node packages", {L"package.json"}}},
        {L"target", {"Rust build", {L"Cargo.toml"}}},
        {L".gradle", {"Gradle cache", {}}},
        {L"build", {"Build output", {L"package.json", L"build.gradle", L"build.gradle.kts", L"CMakeLists.txt", L"pyproject.toml",
                                    L"setup.py", L"pubspec.yaml"}}},
        {L"dist", {"Build output", {L"package.json", L"pyproject.toml", L"setup.py", L"vite.config.js", L"vite.config.ts"}}},
        {L".next", {"Next.js build", {L"package.json"}}},
        {L".nuxt", {"Nuxt build", {L"package.json"}}},
        {L".angular", {"Angular cache", {L"angular.json"}}},
        {L".turbo", {"Turborepo cache", {}}},
        {L".parcel-cache", {"Parcel cache", {}}},
        {L"__pycache__", {"Python bytecode", {}}},
        {L".pytest_cache", {"Pytest cache", {}}},
        {L".mypy_cache", {"Mypy cache", {}}},
        {L".tox", {"Tox environments", {}}},
        {L"obj", {".NET build", {L"*.csproj"}}},
        {L"bin", {".NET build", {L"*.csproj"}}},
        {L".venv", {"Python environment", {L"pyvenv.cfg@self"}}},
        {L"venv", {"Python environment", {L"pyvenv.cfg@self"}}},
    };
    return k;
}
constexpr double kRecentDays = 7;
const std::set<wstring> kSkipDirs = {L"windows", L"program files", L"program files (x86)", L"programdata", L"appdata",
                                     L"$recycle.bin", L"system volume information", L".git", L".hg", L".svn"};

bool is_link(const fs::Entry& e) {   // _is_link: a symlink or a junction
    return e.is_symlink() || e.is_junction();
}

double floordiv(double vx, double wx) {   // Python's float //
    double mod = std::fmod(vx, wx);
    double div = (vx - mod) / wx;
    if (mod != 0.0 && ((wx < 0) != (mod < 0))) div -= 1.0;
    if (div != 0.0) {
        double fl = std::floor(div);
        if (div - fl > 0.5) fl += 1.0;
        return fl;
    }
    return std::copysign(0.0, vx / wx);
}

std::string purge_kind(const wstring& parent, const wstring& name, const wstring& path) {
    const auto it = kinds().find(name);
    if (it == kinds().end()) return "";
    const Kind& k = it->second;
    if (k.need.empty()) return k.label;
    for (const wchar_t* n_raw : k.need) {
        const wstring n = n_raw;
        if (n.size() > 5 && n.compare(n.size() - 5, 5, L"@self") == 0) {
            if (fs::isfile(fs::join(path, n.substr(0, n.size() - 5)))) return k.label;
        } else if (n.find(L'*') != wstring::npos) {
            if (!fs::glob_names(parent, n).empty()) return k.label;
        } else if (fs::exists(fs::join(parent, n))) {
            return k.label;
        }
    }
    return "";
}

struct SizeAge {
    std::uint64_t total = 0;
    double newest = 0;
    bool complete = true;
};

SizeAge dir_size_age(const wstring& path, const std::atomic<bool>* cancel, double limit_s = 20.0) {
    SizeAge r;
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<wstring> stack{path};
    while (!stack.empty()) {
        const wstring p = stack.back();
        stack.pop_back();
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(p);
        } catch (const fs::OsError&) {
            continue;
        }
        for (const auto& e : entries) {
            if (cancel && cancel->load()) throw Cancelled();
            if (is_link(e)) continue;
            r.newest = (std::max)(r.newest, e.mtime);
            if (e.is_dir()) stack.push_back(e.path);
            else r.total += e.size;
        }
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > limit_s) {
            r.complete = false;
            return r;
        }
    }
    return r;
}

// ---- zip file names (Python's zipfile) ---------------------------------------------------------

const char32_t kCp437High[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

std::uint16_t le16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
std::uint32_t le32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t le64(const unsigned char* p) {
    return static_cast<std::uint64_t>(le32(p)) | (static_cast<std::uint64_t>(le32(p + 4)) << 32);
}

struct BadZip : std::runtime_error {
    BadZip() : std::runtime_error("bad zip") {}
};

// Every name in a zip's central directory, as zipfile.ZipFile(path).namelist() gives them; throws
// BadZip / fs::OsError where Python's zipfile raises (BadZipFile / OSError / UnicodeDecodeError).
std::vector<std::u32string> zip_names(const wstring& path) {
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw fs::OsError(::GetLastError(), utf8(path));
    struct Close {
        HANDLE h;
        ~Close() { ::CloseHandle(h); }
    } close{f};
    LARGE_INTEGER size{};
    ::GetFileSizeEx(f, &size);
    const std::uint64_t fsize = static_cast<std::uint64_t>(size.QuadPart);
    auto read_at = [&](std::uint64_t off, size_t n) {
        std::vector<unsigned char> b(n);
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(off);
        DWORD got = 0;
        if (!::SetFilePointerEx(f, li, nullptr, FILE_BEGIN) || !::ReadFile(f, b.data(), static_cast<DWORD>(n), &got, nullptr)) {
            throw fs::OsError(::GetLastError(), utf8(path));
        }
        b.resize(got);
        return b;
    };
    if (fsize < 22) throw BadZip();
    // End of central directory: the last 22 bytes, or searched for in the last 64 KB (a comment).
    std::uint64_t eocd = 0;
    std::vector<unsigned char> rec = read_at(fsize - 22, 22);
    if (rec.size() == 22 && le32(rec.data()) == 0x06054b50 && le16(rec.data() + 20) == 0) {
        eocd = fsize - 22;
    } else {
        const std::uint64_t start = fsize > 65535 + 22 ? fsize - 65535 - 22 : 0;
        const auto tail = read_at(start, static_cast<size_t>(fsize - start));
        size_t found = std::string::npos;
        for (size_t i = tail.size() >= 4 ? tail.size() - 4 + 1 : 0; i-- > 0;) {
            if (tail[i] == 'P' && i + 4 <= tail.size() && le32(&tail[i]) == 0x06054b50) {
                found = i;
                break;
            }
        }
        if (found == std::string::npos || found + 22 > tail.size()) throw BadZip();
        eocd = start + found;
        rec.assign(tail.begin() + static_cast<std::ptrdiff_t>(found), tail.begin() + static_cast<std::ptrdiff_t>(found + 22));
    }
    std::uint64_t count = le16(rec.data() + 10), cd_size = le32(rec.data() + 12), cd_offset = le32(rec.data() + 16);
    std::uint64_t location = eocd;
    // ZIP64: the locator just before the end record points at the ZIP64 end record.
    if (eocd >= 20) {
        const auto loc = read_at(eocd - 20, 20);
        if (loc.size() == 20 && le32(loc.data()) == 0x07064b50) {
            if (eocd < 20 + 56) throw BadZip();
            const auto z = read_at(eocd - 20 - 56, 56);
            if (z.size() != 56 || le32(z.data()) != 0x06064b50) throw BadZip();
            count = le64(z.data() + 32);
            cd_size = le64(z.data() + 40);
            cd_offset = le64(z.data() + 48);
            location = eocd - 20 - 56;
        }
    }
    if (cd_size > location) throw BadZip();
    const std::uint64_t cd_start = location - cd_size;   // (= concat + offset: works for prefixed archives too)
    (void)cd_offset;
    const auto cd = read_at(cd_start, static_cast<size_t>(cd_size));
    std::vector<std::u32string> names;
    size_t p = 0;
    while (p < cd.size()) {
        if (p + 46 > cd.size() || le32(&cd[p]) != 0x02014b50) throw BadZip();
        const std::uint16_t flags = le16(&cd[p + 8]);
        const size_t nlen = le16(&cd[p + 28]), elen = le16(&cd[p + 30]), clen = le16(&cd[p + 32]);
        if (p + 46 + nlen > cd.size()) throw BadZip();
        const std::string raw(reinterpret_cast<const char*>(&cd[p + 46]), nlen);
        std::u32string name;
        if (flags & 0x800) {
            if (!py::valid_utf8(raw)) throw BadZip();   // (UnicodeDecodeError)
            name = py::to_u32(raw);
        } else {
            for (unsigned char c : raw) name.push_back(c < 0x80 ? static_cast<char32_t>(c) : kCp437High[c - 0x80]);
        }
        const size_t nul = name.find(U'\0');
        if (nul != std::u32string::npos) name.resize(nul);
        std::replace(name.begin(), name.end(), U'\\', U'/');
        names.push_back(std::move(name));
        p += 46 + nlen + elen + clen;
    }
    (void)count;
    return names;
}

bool has_installer_marks(const wstring& path) {
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::string head(1 << 20, '\0');
    DWORD got = 0;
    const BOOL ok = ::ReadFile(f, head.data(), static_cast<DWORD>(head.size()), &got, nullptr);
    ::CloseHandle(f);
    if (!ok) return false;
    head.resize(got);
    for (const char* m : {"Inno Setup Setup Data", "Nullsoft Install System", "InstallShield", "WixBundleManifest",
                          "Setup Factory", "InstallAware"})
        if (head.find(m) != std::string::npos) return true;
    return false;
}

bool setup_word(const std::u32string& s) {   // _SETUP_WORD_RE: (setup|install|redist), re.I
    return py::re_contains_ci(s, "setup") || py::re_contains_ci(s, "install") || py::re_contains_ci(s, "redist");
}

bool ends_with(const std::u32string& s, const std::u32string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace

std::vector<wstring> purge_roots() {
    const wstring home = fs::expanduser(L"~");
    std::set<wstring> seen;
    std::vector<wstring> out;
    for (const wchar_t* n : {L"source", L"Projects", L"projects", L"dev", L"Dev", L"code", L"Code", L"GitHub", L"repos", L"src",
                             L"Documents", L"Desktop", L"workspace", L"Work"}) {
        const wstring p = fs::join(home, n);
        const wstring key = fs::normcase(p);
        if (!seen.count(key) && fs::isdir(p)) {
            seen.insert(key);
            out.push_back(p);
        }
    }
    return out;
}

Json find_project_artifacts(const std::vector<wstring>& roots, const std::atomic<bool>* cancel,
                            const std::function<void(const wstring&, size_t)>& progress, int max_depth) {
    std::vector<Json> out;
    std::set<wstring> seen;
    const double now = unix_now();
    for (const auto& root : roots) {
        std::vector<std::pair<wstring, int>> stack{{root, 0}};
        while (!stack.empty()) {
            const auto [path, depth] = stack.back();
            stack.pop_back();
            if (progress) progress(path, out.size());
            std::vector<fs::Entry> entries;
            try {
                entries = fs::scandir(path);
            } catch (const fs::OsError&) {
                continue;
            }
            for (const auto& e : entries) {
                if (cancel && cancel->load()) throw Cancelled();
                if (is_link(e) || !e.is_dir()) continue;
                const wstring key = fs::normcase(e.path);
                if (seen.count(key) || kSkipDirs.count(fs::py_lower(e.name))) continue;
                const std::string kind = purge_kind(path, e.name, e.path);
                if (!kind.empty()) {
                    seen.insert(key);
                    const SizeAge sa = dir_size_age(e.path, cancel);
                    if (sa.total == 0) continue;
                    Json a = Json::object();
                    a["project"] = utf8(path);
                    a["path"] = utf8(e.path);
                    a["name"] = utf8(e.name);
                    a["kind"] = kind;
                    a["size"] = sa.total;
                    a["newest"] = sa.newest;
                    a["complete"] = sa.complete;
                    a["recent"] = sa.newest == 0.0 || now - sa.newest < kRecentDays * 86400;
                    a["keep"] = kind == "Python environment";
                    out.push_back(std::move(a));
                } else if (depth < max_depth && !(e.name.size() && e.name[0] == L'.')) {
                    stack.push_back({e.path, depth + 1});
                }
            }
        }
    }
    // The Python app sorts with key (-(its project's total size), project, -size), but it adds the
    // totals up from the list being sorted, which list.sort() shows as empty while it sorts: every
    // total is 0. So the order it really gives, kept here, is by project, then biggest first.
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        const auto pa = py::to_u32(a["project"].get<std::string>()), pb = py::to_u32(b["project"].get<std::string>());
        if (pa != pb) return pa < pb;
        return a["size"].get<std::int64_t>() > b["size"].get<std::int64_t>();
    });
    Json j = Json::array();
    for (auto& a : out) j.push_back(std::move(a));
    return j;
}

void remove_tree(const wstring& path) {
    // shutil.rmtree with an onexc that clears the read-only flag and tries once more. Links inside
    // are removed themselves, never followed; a link given as the folder itself is left alone.
    auto retry = [](const wstring& p, bool dir) {
        const DWORD a = ::GetFileAttributesW(p.c_str());
        if (a != INVALID_FILE_ATTRIBUTES) ::SetFileAttributesW(p.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
        const BOOL ok = dir ? ::RemoveDirectoryW(p.c_str()) : ::DeleteFileW(p.c_str());
        if (!ok) throw std::runtime_error("[WinError " + std::to_string(::GetLastError()) + "] " + utf8(p));
    };
    auto unlink = [&](const fs::Entry& e) {
        const bool dir_link = (e.attrs & FILE_ATTRIBUTE_DIRECTORY) && e.is_reparse();
        const BOOL ok = dir_link ? ::RemoveDirectoryW(e.path.c_str()) : ::DeleteFileW(e.path.c_str());
        if (!ok) retry(e.path, dir_link);
    };
    if (fs::islink(path) || fs::isjunction(path)) {
        const DWORD a = ::GetFileAttributesW(path.c_str());
        if (a != INVALID_FILE_ATTRIBUTES) ::SetFileAttributesW(path.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
        return;
    }
    std::function<void(const wstring&)> rm = [&](const wstring& dir) {
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(dir);
        } catch (const fs::OsError& e) {
            throw std::runtime_error(e.what());
        }
        for (const auto& e : entries) {
            if (e.is_dir() && !e.is_junction()) rm(e.path);
            else unlink(e);
        }
        if (!::RemoveDirectoryW(dir.c_str())) retry(dir, true);
    };
    rm(path);
}

std::vector<std::pair<wstring, std::string>> installer_roots() {
    const wstring home = fs::expanduser(L"~");
    std::vector<std::pair<wstring, std::string>> out;
    for (const auto& [name, label] : {std::pair{L"Downloads", "Downloads"}, std::pair{L"Desktop", "Desktop"},
                                      std::pair{L"Documents", "Documents"}}) {
        const wstring p = fs::join(home, name);
        if (fs::isdir(p)) out.push_back({p, label});
    }
    // The Downloads folder may have been moved.
    HKEY k = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders", 0,
                        KEY_READ, &k) == ERROR_SUCCESS) {
        wchar_t buf[4096]{};
        DWORD size = sizeof buf - sizeof(wchar_t), type = 0;
        const LONG rc = ::RegQueryValueExW(k, L"{374DE290-123F-4565-9164-39C4925E467B}", nullptr, &type,
                                           reinterpret_cast<BYTE*>(buf), &size);
        ::RegCloseKey(k);
        if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const wstring dl = fs::expandvars(wstring(buf, wcsnlen(buf, size / sizeof(wchar_t))));
            const bool known = std::any_of(out.begin(), out.end(), [&](const auto& x) { return fs::normcase(dl) == fs::normcase(x.first); });
            if (fs::isdir(dl) && !known) out.insert(out.begin(), {dl, "Downloads"});
        }
    }
    return out;
}

std::string installer_kind(const wstring& path, const wstring& name) {
    const std::u32string low = py::lower(py::to_u32(utf8(name)));
    if (py::re_startswith_ci(low, "unins") || py::re_contains_ci(low, "uninstall")) return "";   // a program's own uninstaller
    const wstring ext = fs::splitext(fs::wide(py::to_utf8(low))).second;
    static const std::map<wstring, const char*> exts = {{L".msi", "Windows Installer"}, {L".msix", "App package"},
                                                        {L".msixbundle", "App package"}, {L".appx", "App package"},
                                                        {L".appxbundle", "App package"}, {L".iso", "Disc image"},
                                                        {L".img", "Disc image"}};
    if (const auto it = exts.find(ext); it != exts.end()) return it->second;
    if (ext == L".exe") return setup_word(low) || has_installer_marks(path) ? "Setup program" : "";
    if (ext == L".zip") {
        std::vector<std::u32string> names;
        try {
            names = zip_names(path);
        } catch (...) {
            return "";   // unreadable or damaged: left alone
        }
        if (names.size() > 400) names.resize(400);
        for (auto n : names) {
            n = py::lower(n);
            if (ends_with(n, U".msi") || ends_with(n, U".msix")) return "Installer archive";
            if (ends_with(n, U".exe") && setup_word(py::to_u32(utf8(fs::basename(fs::wide(py::to_utf8(n))))))) return "Installer archive";
        }
    }
    return "";
}

Json find_installers(const std::atomic<bool>* cancel, int max_depth) {
    std::vector<Json> out;
    const double now = unix_now();
    for (const auto& [root, label] : installer_roots()) {
        std::vector<std::pair<wstring, int>> stack{{root, 0}};
        while (!stack.empty()) {
            const auto [path, depth] = stack.back();
            stack.pop_back();
            std::vector<fs::Entry> entries;
            try {
                entries = fs::scandir(path);
            } catch (const fs::OsError&) {
                continue;
            }
            for (const auto& e : entries) {
                if (cancel && cancel->load()) throw Cancelled();
                if (is_link(e)) continue;
                if (e.is_dir()) {
                    if (depth < max_depth && !(e.name.size() && e.name[0] == L'.')) stack.push_back({e.path, depth + 1});
                    continue;
                }
                const std::string kind = installer_kind(e.path, e.name);
                if (kind.empty()) continue;
                Json a = Json::object();
                a["path"] = utf8(e.path);
                a["name"] = utf8(e.name);
                a["kind"] = kind;
                a["size"] = e.size;
                a["where"] = label;
                a["age_days"] = (std::max)(std::int64_t{0}, static_cast<std::int64_t>(std::trunc(floordiv(now - e.mtime, 86400))));
                out.push_back(std::move(a));
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) { return a["size"].get<std::int64_t>() > b["size"].get<std::int64_t>(); });
    Json j = Json::array();
    for (auto& a : out) j.push_back(std::move(a));
    return j;
}

}  // namespace orbit::purge
