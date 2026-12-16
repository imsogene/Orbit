// Ports of CPython 3.14's Windows file functions (Modules/posixmodule.c, Python/fileutils.c,
// Lib/ntpath.py, Lib/tempfile.py, Lib/glob.py). Checked against Python itself by the parity tests.
#include "orbit/fs.h"

#include <winioctl.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>

#include "orbit/pytext.h"

namespace orbit::fs {
namespace {

constexpr wchar_t kSep = L'\\';
constexpr wchar_t kAlt = L'/';

bool is_sep(wchar_t c) {
    return c == kSep || c == kAlt;
}

[[noreturn]] void raise(DWORD code, const std::wstring& path) {
    throw OsError(code, "[WinError " + std::to_string(code) + "] " + utf8(path));
}

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE v) : h(v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

HANDLE open_meta(const std::wstring& path, bool follow) {
    return ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
}

// The errors after which Python's stat / isdir look the file up in its folder's listing instead.
bool use_listing(DWORD e) {
    return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_CANT_ACCESS_FILE ||
           e == ERROR_INVALID_PARAMETER;
}

std::optional<WIN32_FIND_DATAW> find_one(const std::wstring& path) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileW(path.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    ::FindClose(h);
    return fd;
}

// The attributes of what path points to (links followed), or nullopt when it can't be reached.
std::optional<DWORD> followed_attrs(const std::wstring& path) {
    if (path.empty()) return std::nullopt;
    Handle h(open_meta(path, true));
    if (h.ok()) {
        FILE_BASIC_INFO bi{};
        if (::GetFileInformationByHandleEx(h.h, FileBasicInfo, &bi, sizeof bi)) return bi.FileAttributes;
        return std::nullopt;
    }
    const DWORD e = ::GetLastError();
    if (!use_listing(e)) return std::nullopt;
    const DWORD a = ::GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return std::nullopt;
    return a;
}

std::optional<DWORD> reparse_tag_of(const std::wstring& path) {
    if (path.empty()) return std::nullopt;
    Handle h(open_meta(path, false));
    if (!h.ok()) return std::nullopt;
    FILE_ATTRIBUTE_TAG_INFO ti{};
    if (!::GetFileInformationByHandleEx(h.h, FileAttributeTagInfo, &ti, sizeof ti)) return std::nullopt;
    if (!(ti.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return 0u;
    return ti.ReparseTag;
}

// GetFinalPathNameByHandle of the path, links followed (nt._getfinalpathname). Throws OsError.
std::wstring final_path(const std::wstring& path) {
    HANDLE raw = ::CreateFileW(path.c_str(), 0, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (raw == INVALID_HANDLE_VALUE) raise(::GetLastError(), path);
    Handle h(raw);
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetFinalPathNameByHandleW(h.h, buf.data(), static_cast<DWORD>(buf.size()), VOLUME_NAME_DOS);
        if (n == 0) raise(::GetLastError(), path);
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        buf.resize(n + 1);
    }
}

std::u32string u32(const std::wstring& w) {
    std::u32string out;
    out.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        char32_t c = w[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            ++i;
        }
        out.push_back(c);
    }
    return out;
}

std::wstring from_u32(const std::u32string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (char32_t c : s) {
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(static_cast<wchar_t>(0xD800 + (c >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 + (c & 0x3FF)));
        } else {
            out.push_back(static_cast<wchar_t>(c));
        }
    }
    return out;
}

}  // namespace

// ---- conversions ------------------------------------------------------------------------------

std::string utf8(const std::wstring& w) {
    return py::to_utf8(u32(w));
}

std::wstring wide(const std::string& s) {
    return from_u32(py::to_u32(s));
}

double filetime_to_unix(const FILETIME& ft) {
    // CPython: FILE_TIME_to_time_t_nsec, then seconds + nanoseconds * 1e-9 as a double.
    const std::int64_t in = static_cast<std::int64_t>((static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    const std::int64_t nsec = (in % 10000000) * 100;
    const std::int64_t sec = in / 10000000 - 11644473600LL;
    return static_cast<double>(sec) + static_cast<double>(nsec) * 1e-9;
}

bool py_less(const std::wstring& a, const std::wstring& b) {
    return u32(a) < u32(b);
}

std::wstring py_lower(const std::wstring& s) {
    return from_u32(py::lower(u32(s)));
}

// ---- entries ------------------------------------------------------------------------------------

bool Entry::is_symlink() const {
    return is_reparse() && reparse_tag == IO_REPARSE_TAG_SYMLINK;
}

bool Entry::is_junction() const {
    return is_reparse() && reparse_tag == IO_REPARSE_TAG_MOUNT_POINT;
}

bool Entry::is_dir() const {
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) && !is_symlink();
}

std::vector<Entry> scandir(const std::wstring& dir) {
    // As os.scandir: the folder's path + "\*" (no extra '\' after '\', '/' or ':'), every entry but
    // "." and "..", in the order Windows lists them.
    std::wstring base = dir.empty() ? L"." : dir;
    const wchar_t last = base.back();
    const std::wstring prefix = (last == kSep || last == kAlt || last == L':') ? base : base + kSep;
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileExW((prefix + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        raise(e == ERROR_FILE_NOT_FOUND ? ERROR_PATH_NOT_FOUND : e, dir);
    }
    std::vector<Entry> out;
    do {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
        Entry e;
        e.name = fd.cFileName;
        e.path = prefix + e.name;
        e.attrs = fd.dwFileAttributes;
        e.reparse_tag = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? fd.dwReserved0 : 0;
        e.size = (static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        e.mtime = filetime_to_unix(fd.ftLastWriteTime);
        e.atime = filetime_to_unix(fd.ftLastAccessTime);
        out.push_back(std::move(e));
    } while (::FindNextFileW(h, &fd));
    const DWORD e = ::GetLastError();
    ::FindClose(h);
    if (e != ERROR_NO_MORE_FILES) raise(e, dir);
    return out;
}

std::vector<std::wstring> listdir(const std::wstring& dir) {
    std::vector<std::wstring> names;
    for (auto& e : scandir(dir)) names.push_back(std::move(e.name));
    return names;
}

Stat stat(const std::wstring& path) {
    Handle h(open_meta(path, true));
    Stat s;
    if (h.ok()) {
        BY_HANDLE_FILE_INFORMATION bi{};
        if (!::GetFileInformationByHandle(h.h, &bi)) raise(::GetLastError(), path);
        s.attrs = bi.dwFileAttributes;
        s.size = (s.attrs & FILE_ATTRIBUTE_DIRECTORY) ? 0 : ((static_cast<std::uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow);
        s.mtime = filetime_to_unix(bi.ftLastWriteTime);
        s.atime = filetime_to_unix(bi.ftLastAccessTime);
        return s;
    }
    const DWORD e = ::GetLastError();
    if (!use_listing(e)) raise(e, path);
    const auto fd = find_one(path);   // (what the folder's listing says, as Python falls back to)
    if (!fd || (fd->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) raise(e, path);
    s.attrs = fd->dwFileAttributes;
    s.size = (s.attrs & FILE_ATTRIBUTE_DIRECTORY) ? 0 : ((static_cast<std::uint64_t>(fd->nFileSizeHigh) << 32) | fd->nFileSizeLow);
    s.mtime = filetime_to_unix(fd->ftLastWriteTime);
    s.atime = filetime_to_unix(fd->ftLastAccessTime);
    return s;
}

bool exists(const std::wstring& path) {
    return followed_attrs(path).has_value();
}

bool isdir(const std::wstring& path) {
    const auto a = followed_attrs(path);
    return a && (*a & FILE_ATTRIBUTE_DIRECTORY);
}

bool isfile(const std::wstring& path) {
    const auto a = followed_attrs(path);
    return a && !(*a & FILE_ATTRIBUTE_DIRECTORY);
}

bool islink(const std::wstring& path) {
    const auto t = reparse_tag_of(path);
    return t && *t == IO_REPARSE_TAG_SYMLINK;
}

bool isjunction(const std::wstring& path) {
    const auto t = reparse_tag_of(path);
    return t && *t == IO_REPARSE_TAG_MOUNT_POINT;
}

// ---- ntpath -------------------------------------------------------------------------------------

Root splitroot(const std::wstring& p) {
    std::wstring normp = p;
    std::replace(normp.begin(), normp.end(), kAlt, kSep);
    if (!normp.empty() && normp[0] == kSep) {
        if (normp.size() > 1 && normp[1] == kSep) {
            // UNC drives (\\server\share, \\?\UNC\server\share) and device drives (\\.\device, \\?\device)
            std::wstring head = normp.substr(0, 8);
            for (auto& c : head) c = static_cast<wchar_t>(std::towupper(c));
            const size_t start = head == L"\\\\?\\UNC\\" ? 8 : 2;
            const size_t index = normp.find(kSep, start);
            if (index == std::wstring::npos) return {p, L"", L""};
            const size_t index2 = normp.find(kSep, index + 1);
            if (index2 == std::wstring::npos) return {p, L"", L""};
            return {p.substr(0, index2), p.substr(index2, 1), p.substr(index2 + 1)};
        }
        return {L"", p.substr(0, 1), p.substr(1)};   // e.g. \Windows
    }
    if (normp.size() > 1 && normp[1] == L':') {
        if (normp.size() > 2 && normp[2] == kSep) return {p.substr(0, 2), p.substr(2, 1), p.substr(3)};
        return {p.substr(0, 2), L"", p.substr(2)};   // e.g. X:Windows
    }
    return {L"", L"", p};
}

std::pair<std::wstring, std::wstring> split(const std::wstring& path) {
    const Root r = splitroot(path);
    const std::wstring& p = r.tail;
    size_t i = p.size();
    while (i && !is_sep(p[i - 1])) --i;
    std::wstring head = p.substr(0, i), tail = p.substr(i);
    while (!head.empty() && is_sep(head.back())) head.pop_back();   // head.rstrip(seps)
    return {r.drive + r.root + head, tail};
}

std::wstring basename(const std::wstring& p) {
    return split(p).second;
}

std::wstring dirname(const std::wstring& p) {
    return split(p).first;
}

std::pair<std::wstring, std::wstring> splitext(const std::wstring& p) {
    // genericpath._splitext: the last dot after the last separator, ignoring leading dots.
    const size_t s1 = p.rfind(kSep), s2 = p.rfind(kAlt);
    const long long sep_index = (std::max)(s1 == std::wstring::npos ? -1LL : static_cast<long long>(s1),
                                           s2 == std::wstring::npos ? -1LL : static_cast<long long>(s2));
    const size_t d = p.rfind(L'.');
    const long long dot_index = d == std::wstring::npos ? -1LL : static_cast<long long>(d);
    if (dot_index > sep_index) {
        for (long long i = sep_index + 1; i < dot_index; ++i) {
            if (p[static_cast<size_t>(i)] != L'.') {
                return {p.substr(0, static_cast<size_t>(dot_index)), p.substr(static_cast<size_t>(dot_index))};
            }
        }
    }
    return {p, L""};
}

std::wstring join(const std::wstring& path, const std::wstring& other) {
    Root r = splitroot(path);
    std::wstring result_drive = r.drive, result_root = r.root, result_path = r.tail;
    const Root o = splitroot(other);
    auto lower = [](std::wstring s) {
        for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
        return s;
    };
    if (!o.root.empty()) {
        if (!o.drive.empty() || result_drive.empty()) result_drive = o.drive;
        result_root = o.root;
        result_path = o.tail;
    } else if (!o.drive.empty() && o.drive != result_drive) {
        if (lower(o.drive) != lower(result_drive)) {
            result_drive = o.drive;
            result_root = o.root;
            result_path = o.tail;
        } else {
            result_drive = o.drive;
            if (!result_path.empty() && !is_sep(result_path.back())) result_path += kSep;
            result_path += o.tail;
        }
    } else {
        if (!result_path.empty() && !is_sep(result_path.back())) result_path += kSep;
        result_path += o.tail;
    }
    if (!result_path.empty() && result_root.empty() && !result_drive.empty()) {
        const wchar_t last = result_drive.back();
        if (last != L':' && !is_sep(last)) return result_drive + kSep + result_path;
    }
    return result_drive + result_root + result_path;
}

std::wstring join(std::initializer_list<std::wstring> parts) {
    auto it = parts.begin();
    std::wstring out = it == parts.end() ? L"" : *it++;
    for (; it != parts.end(); ++it) out = join(out, *it);
    return out;
}

std::wstring normpath(const std::wstring& input) {
    if (input.empty()) return L".";
    std::wstring path = input;
    std::replace(path.begin(), path.end(), kAlt, kSep);
    const Root r = splitroot(path);
    const std::wstring prefix = r.drive + r.root;
    std::vector<std::wstring> comps;
    size_t start = 0;
    const std::wstring& t = r.tail;
    for (size_t i = 0; i <= t.size(); ++i) {
        if (i == t.size() || t[i] == kSep) {
            comps.push_back(t.substr(start, i - start));
            start = i + 1;
        }
    }
    size_t i = 0;
    while (i < comps.size()) {
        if (comps[i].empty() || comps[i] == L".") {
            comps.erase(comps.begin() + static_cast<std::ptrdiff_t>(i));
        } else if (comps[i] == L"..") {
            if (i > 0 && comps[i - 1] != L"..") {
                comps.erase(comps.begin() + static_cast<std::ptrdiff_t>(i - 1), comps.begin() + static_cast<std::ptrdiff_t>(i + 1));
                --i;
            } else if (i == 0 && !r.root.empty()) {
                comps.erase(comps.begin());
            } else {
                ++i;
            }
        } else {
            ++i;
        }
    }
    if (prefix.empty() && comps.empty()) comps.push_back(L".");
    std::wstring out = prefix;
    for (size_t k = 0; k < comps.size(); ++k) {
        if (k) out += kSep;
        out += comps[k];
    }
    return out;
}

std::wstring normcase(const std::wstring& s) {
    if (s.empty()) return s;
    std::wstring in = s;
    std::replace(in.begin(), in.end(), kAlt, kSep);
    const int n = ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, in.c_str(), static_cast<int>(in.size()), nullptr,
                                  0, nullptr, nullptr, 0);
    if (n <= 0) return in;
    std::wstring out(static_cast<size_t>(n), L'\0');
    ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, in.c_str(), static_cast<int>(in.size()), out.data(), n,
                    nullptr, nullptr, 0);
    return out;
}

bool isabs(const std::wstring& p) {
    // ntpath.isabs: a drive and a root, or a UNC / device path
    std::wstring s = p.substr(0, 3);
    std::replace(s.begin(), s.end(), kAlt, kSep);
    if (s.size() >= 2 && s[0] == kSep && s[1] == kSep) return true;
    return s.size() >= 3 && s[1] == L':' && s[2] == kSep;
}

std::wstring abspath(const std::wstring& p) {
    const std::wstring n = normpath(p);
    const DWORD need = ::GetFullPathNameW(n.c_str(), 0, nullptr, nullptr);
    if (need) {
        std::wstring out(need, L'\0');
        const DWORD got = ::GetFullPathNameW(n.c_str(), need, out.data(), nullptr);
        if (got && got < need) {
            out.resize(got);
            return out;
        }
    }
    return n;
}

std::wstring realpath(const std::wstring& input) {
    std::wstring path = normpath(input);
    const std::wstring prefix = L"\\\\?\\", unc_prefix = L"\\\\?\\UNC\\", new_unc_prefix = L"\\\\";
    if (normcase(path) == L"nul") return L"\\\\.\\NUL";
    const bool had_prefix = path.rfind(prefix, 0) == 0;
    if (!had_prefix && !isabs(path)) {
        wchar_t cwd[MAX_PATH * 4]{};
        ::GetCurrentDirectoryW(MAX_PATH * 4, cwd);
        path = join(cwd, path);
    }
    try {
        path = final_path(path);
    } catch (const OsError&) {
        // _getfinalpathname_nonstrict: resolve the longest part that exists, keep the rest as written
        std::wstring tail;
        std::wstring p = path;
        bool done = false;
        while (!p.empty()) {
            try {
                const std::wstring f = final_path(p);
                path = tail.empty() ? f : join(f, tail);
                done = true;
                break;
            } catch (const OsError&) {
                auto [head, name] = split(p);
                if (!head.empty() && name.empty()) {
                    path = head + tail;
                    done = true;
                    break;
                }
                tail = tail.empty() ? name : join(name, tail);
                p = head;
            }
        }
        if (!done) path = tail;
    }
    if (!had_prefix && path.rfind(prefix, 0) == 0) {
        const std::wstring spath = path.rfind(unc_prefix, 0) == 0 ? new_unc_prefix + path.substr(unc_prefix.size())
                                                                  : path.substr(prefix.size());
        try {
            if (final_path(spath) == path) path = spath;
        } catch (const OsError&) {
            path = spath;   // (Python keeps the short form when it can't be checked)
        }
    }
    return path;
}

std::optional<std::wstring> getenv(const wchar_t* name) {
    const DWORD n = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) {
        if (::GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
        return std::wstring();
    }
    std::wstring v(n, L'\0');
    const DWORD got = ::GetEnvironmentVariableW(name, v.data(), n);
    v.resize(got);
    return v;
}

std::wstring env_or(const wchar_t* name, const std::wstring& fallback) {
    auto v = getenv(name);
    return v ? *v : fallback;
}

std::wstring expanduser(const std::wstring& path) {
    if (path.empty() || path[0] != L'~') return path;
    size_t i = 1;
    while (i < path.size() && !is_sep(path[i])) ++i;
    std::wstring userhome;
    if (auto up = getenv(L"USERPROFILE")) {
        userhome = *up;
    } else if (auto hp = getenv(L"HOMEPATH")) {
        userhome = join(env_or(L"HOMEDRIVE"), *hp);
    } else {
        return path;
    }
    if (i != 1) {
        const std::wstring target = path.substr(1, i - 1);
        if (target != env_or(L"USERNAME")) {
            if (env_or(L"USERNAME") != basename(userhome)) return path;
            userhome = join(dirname(userhome), target);
        }
    }
    return userhome + path.substr(i);
}

std::wstring expandvars(const std::wstring& path) {
    // %name% and $name / ${name}; unknown names are left as they are (ntpath.expandvars).
    if (path.find(L'$') == std::wstring::npos && path.find(L'%') == std::wstring::npos) return path;
    auto word = [](wchar_t c) { return std::iswalnum(c) || c == L'_' || c == L'-'; };   // [-\\w]
    std::wstring out;
    size_t i = 0;
    while (i < path.size()) {
        const wchar_t c = path[i];
        if (c == L'\'') {   // text in single quotes is left as it is
            const size_t end = path.find(L'\'', i + 1);
            const size_t stop = end == std::wstring::npos ? path.size() : end + 1;
            out += path.substr(i, stop - i);
            i = stop;
            continue;
        }
        if (c == L'%') {
            if (i + 1 < path.size() && path[i + 1] == L'%') {
                out += L'%';
                i += 2;
                continue;
            }
            const size_t end = path.find(L'%', i + 1);
            if (end == std::wstring::npos) {
                out += path.substr(i);
                break;
            }
            const std::wstring name = path.substr(i + 1, end - i - 1);
            auto v = name.empty() ? std::nullopt : getenv(name.c_str());
            out += v ? *v : path.substr(i, end - i + 1);
            i = end + 1;
        } else if (c == L'$') {
            if (i + 1 < path.size() && path[i + 1] == L'$') {
                out += L'$';
                i += 2;
                continue;
            }
            if (i + 1 < path.size() && path[i + 1] == L'{') {
                const size_t end = path.find(L'}', i + 2);
                if (end == std::wstring::npos) {
                    out += path.substr(i);
                    break;
                }
                const std::wstring name = path.substr(i + 2, end - i - 2);
                auto v = name.empty() ? std::nullopt : getenv(name.c_str());
                out += v ? *v : path.substr(i, end - i + 1);
                i = end + 1;
            } else {
                size_t j = i + 1;
                while (j < path.size() && word(path[j])) ++j;
                const std::wstring name = path.substr(i + 1, j - i - 1);
                auto v = name.empty() ? std::nullopt : getenv(name.c_str());
                out += v ? *v : path.substr(i, j - i);
                i = j;
            }
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

std::wstring gettempdir() {
    // tempfile: TMPDIR, TEMP, TMP (when set and not empty), then the Windows defaults, then the
    // current folder; the first where a new file can be made.
    static const std::wstring cached = [] {
        std::vector<std::wstring> cands;
        for (const wchar_t* n : {L"TMPDIR", L"TEMP", L"TMP"}) {
            if (auto v = getenv(n); v && !v->empty()) cands.push_back(*v);
        }
        cands.push_back(expanduser(L"~\\AppData\\Local\\Temp"));
        cands.push_back(expandvars(L"%SYSTEMROOT%\\Temp"));
        for (const wchar_t* d : {L"c:\\temp", L"c:\\tmp", L"\\temp", L"\\tmp"}) cands.push_back(d);
        wchar_t cwd[MAX_PATH * 4]{};
        ::GetCurrentDirectoryW(MAX_PATH * 4, cwd);
        cands.push_back(cwd);
        for (auto dir : cands) {
            if (dir != L".") dir = abspath(dir);
            for (int seq = 0; seq < 100; ++seq) {
                wchar_t name[64];
                swprintf_s(name, L"orbit-%08lx%04x", static_cast<unsigned long>(::GetTickCount()), seq);
                const std::wstring f = join(dir, name);
                HANDLE h = ::CreateFileW(f.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                         FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    ::CloseHandle(h);
                    return dir;
                }
                if (::GetLastError() != ERROR_FILE_EXISTS) break;
            }
        }
        return std::wstring(cwd);
    }();
    return cached;
}

// ---- glob ---------------------------------------------------------------------------------------

namespace {
bool wild_match(const std::wstring& name, size_t i, const std::wstring& pat, size_t j) {
    while (j < pat.size()) {
        if (pat[j] == L'*') {
            while (j < pat.size() && pat[j] == L'*') ++j;
            if (j == pat.size()) return true;
            for (size_t k = i; k <= name.size(); ++k)
                if (wild_match(name, k, pat, j)) return true;
            return false;
        }
        if (i >= name.size()) return false;
        if (pat[j] != L'?' && pat[j] != name[i]) return false;
        ++i;
        ++j;
    }
    return i == name.size();
}
}  // namespace

std::vector<std::wstring> glob_names(const std::wstring& dir, const std::wstring& pattern) {
    std::vector<std::wstring> out;
    std::vector<Entry> entries;
    try {
        entries = scandir(dir.empty() ? L"." : dir);
    } catch (const OsError&) {
        return out;
    }
    const std::wstring pat = normcase(pattern);
    const bool hidden_ok = !pattern.empty() && pattern[0] == L'.';
    for (const auto& e : entries) {
        if (!hidden_ok && !e.name.empty() && e.name[0] == L'.') continue;
        if (wild_match(normcase(e.name), 0, pat, 0)) out.push_back(e.name);
    }
    return out;
}

std::wstring glob_escape(const std::wstring& p) {
    const Root r = splitroot(p);
    std::wstring out = r.drive;
    const std::wstring rest = r.root + r.tail;
    for (wchar_t c : rest) {
        if (c == L'*' || c == L'?' || c == L'[') {
            out += L'[';
            out += c;
            out += L']';
        } else {
            out += c;
        }
    }
    return out;
}

}  // namespace orbit::fs
