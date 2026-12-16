// pdu_registry.py, ported: see orbit/registry_clean.h. Python's names and order are kept so the two can
// be compared finding by finding (native/tools/parity/check_registry.py).
#include "orbit/registry_clean.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <tuple>
#include <unordered_map>

#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/process.h"


namespace orbit::regclean {
namespace {

using std::wstring;
using fs::utf8;
using fs::wide;

constexpr REGSAM kView = KEY_WOW64_64KEY;
const wstring kClasses = L"Software\\Classes";
const wstring kCV = L"Microsoft\\Windows\\CurrentVersion";

// ---------------------------------------------------------------- Python's str helpers
bool is_space(wchar_t c) { return std::iswspace(c) != 0; }
wstring strip(const wstring& s, const wchar_t* chars = nullptr) {
    size_t a = 0, b = s.size();
    auto in = [&](wchar_t c) { return chars ? std::wcschr(chars, c) != nullptr && c : is_space(c); };
    while (a < b && in(s[a])) ++a;
    while (b > a && in(s[b - 1])) --b;
    return s.substr(a, b - a);
}
wstring rstrip(const wstring& s, wchar_t c) {
    size_t b = s.size();
    while (b && s[b - 1] == c) --b;
    return s.substr(0, b);
}
wstring lower(const wstring& s) { return fs::py_lower(s); }
bool starts_with(const wstring& s, const wstring& p) { return s.compare(0, p.size(), p) == 0; }
bool contains(const wstring& s, const wstring& p) { return s.find(p) != wstring::npos; }
wstring norm(const wstring& p) { return fs::normcase(fs::normpath(p)); }
bool under(const wstring& p, const wstring& root) { return p == root || starts_with(p, rstrip(root, L'\\') + L"\\"); }

// ---------------------------------------------------------------- the registry, as winreg reads it
HKEY root_of(const wstring& hive) {
    if (hive == L"HKCU") return HKEY_CURRENT_USER;
    if (hive == L"HKLM") return HKEY_LOCAL_MACHINE;
    return HKEY_CLASSES_ROOT;
}
wstring hive_name(const wstring& hive) {
    return hive == L"HKCU" ? L"HKEY_CURRENT_USER" : hive == L"HKLM" ? L"HKEY_LOCAL_MACHINE" : L"HKEY_CLASSES_ROOT";
}
wstring full_path(const wstring& hive, const wstring& path) { return hive_name(hive) + L"\\" + path; }

struct Key {
    HKEY h = nullptr;
    Key() = default;
    Key(const wstring& hive, const wstring& path, REGSAM access = KEY_READ) {
        if (RegOpenKeyExW(root_of(hive), path.c_str(), 0, access | (hive == L"HKCR" ? 0 : kView), &h) != ERROR_SUCCESS) h = nullptr;
    }
    ~Key() {
        if (h) RegCloseKey(h);
    }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

// A value as Python sees it: a str (REG_SZ / REG_EXPAND_SZ, cut at its first NUL), an int (DWORD,
// QWORD), or something else (truthy when non-empty).
struct Val {
    bool present = false, is_str = false, is_int = false, truthy = false;
    wstring s;
    long long i = 0;
};

Val decode(DWORD type, const BYTE* data, DWORD len) {
    Val v;
    v.present = true;
    switch (type) {
        case REG_SZ:
        case REG_EXPAND_SZ: {
            const auto* w = reinterpret_cast<const wchar_t*>(data);
            size_t n = len / sizeof(wchar_t), k = 0;
            while (k < n && w[k]) ++k;
            v.is_str = true;
            v.s.assign(w, k);
            v.truthy = !v.s.empty();
            break;
        }
        case REG_DWORD:
            if (len >= 4) {
                v.is_int = true;
                v.i = *reinterpret_cast<const std::uint32_t*>(data);
            }
            v.truthy = v.i != 0;
            break;
        case REG_DWORD_BIG_ENDIAN:
            if (len >= 4) {
                v.is_int = true;
                v.i = static_cast<long long>(std::uint32_t(data[0]) << 24 | std::uint32_t(data[1]) << 16 | std::uint32_t(data[2]) << 8 | data[3]);
            }
            v.truthy = v.i != 0;
            break;
        case REG_QWORD:
            if (len >= 8) {
                v.is_int = true;
                v.i = static_cast<long long>(*reinterpret_cast<const std::uint64_t*>(data));
            }
            v.truthy = v.i != 0;
            break;
        case REG_MULTI_SZ: {
            const auto* w = reinterpret_cast<const wchar_t*>(data);
            size_t n = len / sizeof(wchar_t);
            v.truthy = n > 0 && w[0] != 0;   // (an empty list is falsy)
            break;
        }
        default:
            v.truthy = len > 0;
    }
    return v;
}

Val query(HKEY k, const wstring& name) {
    DWORD type = 0, len = 0;
    if (RegQueryValueExW(k, name.c_str(), nullptr, &type, nullptr, &len) != ERROR_SUCCESS) return {};
    std::vector<BYTE> buf(len + 2);
    if (RegQueryValueExW(k, name.c_str(), nullptr, &type, buf.data(), &len) != ERROR_SUCCESS) return {};
    return decode(type, buf.data(), len);
}

// _value: a str or an int, else nothing
Val value(const wstring& hive, const wstring& path, const wstring& name = L"") {
    Key k(hive, path);
    if (!k) return {};
    Val v = query(k.h, name);
    if (!v.is_str && !v.is_int) return {};
    return v;
}
bool exists(const wstring& hive, const wstring& path) { return static_cast<bool>(Key(hive, path)); }
bool value_exists(const wstring& hive, const wstring& path, const wstring& name) {
    Key k(hive, path);
    return k && RegQueryValueExW(k.h, name.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}
std::vector<wstring> subkeys(const wstring& hive, const wstring& path) {
    std::vector<wstring> out;
    Key k(hive, path);
    if (!k) return out;
    wchar_t name[256];
    for (DWORD i = 0;; ++i) {
        DWORD n = 256;
        if (RegEnumKeyExW(k.h, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        out.emplace_back(name, n);
    }
    return out;
}
std::vector<std::pair<wstring, Val>> values(const wstring& hive, const wstring& path) {
    std::vector<std::pair<wstring, Val>> out;
    Key k(hive, path);
    if (!k) return out;
    DWORD max_name = 0, max_data = 0;
    RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &max_name, &max_data, nullptr, nullptr);
    std::vector<wchar_t> name(max_name + 2);
    std::vector<BYTE> data(max_data + 2);
    for (DWORD i = 0;; ++i) {
        DWORD n = static_cast<DWORD>(name.size()), len = static_cast<DWORD>(data.size()), type = 0;
        LONG rc = RegEnumValueW(k.h, i, name.data(), &n, nullptr, &type, data.data(), &len);
        if (rc == ERROR_MORE_DATA) {   // (it grew meanwhile)
            name.resize(name.size() * 2 + 256);
            data.resize(data.size() * 2 + 4096);
            --i;
            continue;
        }
        if (rc != ERROR_SUCCESS) break;
        out.emplace_back(wstring(name.data(), n), decode(type, data.data(), len));
    }
    return out;
}
std::optional<std::pair<DWORD, DWORD>> counts(const wstring& hive, const wstring& path) {
    Key k(hive, path);
    if (!k) return std::nullopt;
    DWORD subs = 0, vals = 0;
    RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, &subs, nullptr, nullptr, &vals, nullptr, nullptr, nullptr, nullptr);
    return std::make_pair(subs, vals);
}
std::string access_state(const wstring& hive, const wstring& path, bool whole_key) {
    HKEY h = nullptr;
    LONG rc = RegOpenKeyExW(root_of(hive), path.c_str(), 0, KEY_SET_VALUE | (whole_key ? DELETE : 0) | kView, &h);
    if (rc == ERROR_SUCCESS) {
        RegCloseKey(h);
        return "ok";
    }
    return rc == ERROR_ACCESS_DENIED ? "denied" : "ok";
}

// ---------------------------------------------------------------- paths
wstring windir() {
    auto r = fs::getenv(L"SystemRoot");
    if (r && !r->empty()) return *r;
    auto w = fs::getenv(L"windir");
    if (w && !w->empty()) return *w;
    return L"C:\\Windows";
}

struct PathCache {
    std::vector<wstring> roots;
    std::map<wstring, UINT> drives;
    bool ready = false;
};
PathCache& cache() {
    static thread_local PathCache c;
    return c;
}
void reset_cache() { cache() = PathCache{}; }

const std::wregex& unquoted_re() {
    static const std::wregex re(
        LR"(^(.+?\.(?:exe|com|bat|cmd|dll|cpl|scr|msc|vbs|vbe|js|jse|wsf|ps1|jar|py|pyw|ico|ocx|sys|tlb|olb))(?=$|[\s,]))",
        std::regex::icase);
    return re;
}

const std::set<wstring>& host_exes() {
    static const std::set<wstring> s = {L"cmd.exe",     L"powershell.exe", L"pwsh.exe",    L"wscript.exe", L"cscript.exe",
                                        L"mshta.exe",   L"msiexec.exe",    L"explorer.exe", L"conhost.exe", L"rundll32.exe",
                                        L"regsvr32.exe", L"dllhost.exe",   L"svchost.exe"};
    return s;
}

const std::set<wstring>& class_skip() {
    static const std::set<wstring> s = {
        L"*", L"clsid", L"interface", L"typelib", L"appid", L"applications", L"installer", L"local settings", L"wow6432node",
        L"directory", L"drive", L"folder", L"allfilesystemobjects", L"systemfileassociations", L"unknown", L"desktopbackground",
        L"librarylocation", L"libraryfolder", L"network", L"printers", L"mime", L"protocols", L"media type", L"kindmap",
        L"propertysystem", L"extensions", L"mscfile", L"exefile", L"batfile", L"cmdfile", L"comfile", L"lnkfile", L"piffile",
        L"regfile", L"inffile", L"dllfile", L"sysfile", L"ocxfile", L"cplfile", L"scrfile", L"msi.package", L"msi.patch",
        L"msiexec", L"internet.url", L"http", L"https", L"ftp", L"mailto", L"file", L"shell"};
    return s;
}

}  // namespace

bool windows_type(const wstring& progid) {
    static const std::wregex re(
        LR"(^(?:[a-z]+file|appx.*|windows\..*|microsoft\..*|msedge.*|ie\..*|wmp.*|paint\..*|shell\..*|photoviewer\..*|wordpad\..*|mspaint.*|notepad.*|wmplayer\..*|zune\..*|xbox.*|ms-.*|search.*|cabfolder|compressedfolder|camerafile|conferencelink|audiocd|dvd|msinfofile|htmlfile|mhtmlfile|xmlfile|giffile|jpegfile|pngfile|textfile)$)",
        std::regex::icase);
    return std::regex_search(progid, re);
}

std::optional<wstring> norm_guid(const wstring& s) {
    static const std::wregex re(LR"(^\{?([0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12})\}?$)");
    std::wsmatch m;
    const wstring t = strip(s);
    if (!std::regex_search(t, m, re)) return std::nullopt;
    wstring g = m[1].str();
    for (auto& c : g) c = static_cast<wchar_t>(std::towupper(c));
    return L"{" + g + L"}";
}

wstring resolve_path(const wstring& raw) {
    wstring p = fs::expandvars(strip(strip(strip(raw), L"\"")));
    for (const wchar_t* pre : {L"\\??\\", L"\\\\?\\"})
        if (starts_with(p, pre)) p = p.substr(std::wcslen(pre));
    if (starts_with(lower(p), L"\\systemroot\\")) p = windir() + p.substr(11);
    return p;
}

std::string path_state(const wstring& raw, bool flavours, bool windows_ok) {
    wstring p = resolve_path(raw);
    static const std::wregex drive_re(LR"(^[A-Za-z]:\\)");
    if (p.empty() || contains(p, L"%") || !std::regex_search(p, drive_re) || p.find_first_of(L"*?<>|\"") != wstring::npos)
        return "unknown";
    if (p.size() > 3) p = rstrip(p, L'\\');
    const wstring n = norm(p);
    PathCache& c = cache();
    if (!c.ready) {
        auto pf = fs::getenv(L"ProgramFiles"), pd = fs::getenv(L"ProgramData");
        for (const wstring& r : {windir(), fs::join(pf ? *pf : L"C:\\Program Files", L"WindowsApps"),
                                 fs::join({pd ? *pd : L"C:\\ProgramData", L"Microsoft", L"Windows Defender"})})
            if (!r.empty()) c.roots.push_back(norm(r));
        c.ready = true;
    }
    if (!windows_ok)
        for (auto& r : c.roots)
            if (under(n, r)) return "unknown";
    const wstring drive = n.substr(0, 3);
    auto it = c.drives.find(drive);
    if (it == c.drives.end()) it = c.drives.emplace(drive, GetDriveTypeW(drive.c_str())).first;
    if (it->second != DRIVE_FIXED) return "unknown";
    SetLastError(0);
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return "ok";
    const DWORD err = GetLastError();
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) return "unknown";
    if (flavours) {   // %ProgramFiles% means (x86) for 32-bit programs
        const wstring pf = L"\\program files\\", pf86 = L"\\program files (x86)\\";
        std::optional<wstring> alt;
        if (auto at = n.find(pf); at != wstring::npos) alt = n.substr(0, at) + pf86 + n.substr(at + pf.size());
        else if (auto at2 = n.find(pf86); at2 != wstring::npos) alt = n.substr(0, at2) + pf + n.substr(at2 + pf86.size());
        if (alt && path_state(*alt, false) != "missing") return "unknown";
    }
    return "missing";
}

std::optional<wstring> command_target(const wstring& cmd) {
    if (cmd.empty()) return std::nullopt;
    const wstring st = strip(cmd);
    wstring s = starts_with(st, L"\\??\\") || starts_with(st, L"\\SystemRoot") ? resolve_path(cmd) : fs::expandvars(st);
    wstring exe, rest;
    if (starts_with(s, L"\"")) {
        auto end = s.find(L'"', 1);
        if (end == wstring::npos) return std::nullopt;
        exe = s.substr(1, end - 1);
        rest = s.substr(end + 1);
    } else {
        std::wsmatch m;
        if (!std::regex_search(s, m, unquoted_re())) return std::nullopt;
        exe = m[1].str();
        rest = s.substr(static_cast<size_t>(m.length(0)));
    }
    exe = strip(exe);
    if (contains(exe, L"%") || !contains(exe, L"\\")) return std::nullopt;
    const wstring base = lower(fs::basename(exe));
    if (base == L"rundll32.exe") {   // the DLL it loads is the real target
        rest = strip(rest);
        wstring dll;
        if (starts_with(rest, L"\"")) {
            auto end = rest.find(L'"', 1);
            dll = end != wstring::npos && end > 0 ? rest.substr(1, end - 1) : L"";
        } else if (!rest.empty()) {
            auto cut = std::find_if(rest.begin(), rest.end(), [](wchar_t c) { return c == L',' || is_space(c); });
            dll = wstring(rest.begin(), cut);
        }
        if (!dll.empty() && contains(dll, L"\\") && !contains(dll, L"%")) return dll;
        return std::nullopt;
    }
    if (host_exes().count(base)) return std::nullopt;
    return exe;
}

namespace {

// ---------------------------------------------------------------- the software inventory
struct Inventory {
    std::vector<std::pair<wstring, std::optional<wstring>>> programs;
    Inventory() {
        for (auto& [hive, base] : std::vector<std::pair<wstring, wstring>>{{L"HKLM", L"SOFTWARE\\" + kCV + L"\\Uninstall"},
                                                                          {L"HKLM", L"SOFTWARE\\WOW6432Node\\" + kCV + L"\\Uninstall"},
                                                                          {L"HKCU", L"Software\\" + kCV + L"\\Uninstall"}}) {
            for (auto& name : subkeys(hive, base)) {
                const wstring p = base + L"\\" + name;
                Val disp = value(hive, p, L"DisplayName");
                if (!disp.is_str || strip(disp.s).empty()) continue;
                Val loc = value(hive, p, L"InstallLocation");
                std::optional<wstring> folder;
                if (loc.is_str && !strip(loc.s).empty() && path_state(loc.s) == "ok") {
                    folder = rstrip(norm(resolve_path(loc.s)), L'\\');
                    if (folder->size() <= 3) folder.reset();
                }
                programs.emplace_back(strip(disp.s), folder);
            }
        }
    }
    std::optional<wstring> owner(const wstring& path) const {
        if (path.empty()) return std::nullopt;
        const wstring n = norm(resolve_path(path));
        const std::pair<wstring, std::optional<wstring>>* best = nullptr;
        for (auto& pr : programs)
            if (pr.second && under(n, *pr.second) && (!best || pr.second->size() > best->second->size())) best = &pr;
        return best ? std::optional<wstring>(best->first) : std::nullopt;
    }
};

using Subs = std::function<std::vector<wstring>(const wstring&)>;
using Value = std::function<Val(const wstring&, const wstring&)>;

std::pair<std::string, std::optional<wstring>> verbs_state(const Subs& subs, const Value& val) {
    auto verbs = subs(L"shell");
    if (verbs.empty()) return {"unknown", std::nullopt};
    std::optional<wstring> missing;
    for (auto& verb : verbs) {
        const wstring sub = L"shell\\" + verb + L"\\command";
        if (val(sub, L"DelegateExecute").present) return {"ok", std::nullopt};
        Val cmd = val(sub, L"");
        if (!cmd.truthy) continue;
        auto tgt = cmd.is_str ? command_target(cmd.s) : std::nullopt;
        std::string st = tgt ? path_state(*tgt) : "unknown";
        if (st != "missing") return {"ok", std::nullopt};
        if (!missing) missing = tgt;
    }
    return missing ? std::make_pair(std::string("broken"), missing) : std::make_pair(std::string("unknown"), std::optional<wstring>());
}

struct Classes {
    std::unordered_map<wstring, std::pair<std::string, std::optional<wstring>>> memo;
    static bool exists_cr(const wstring& progid) {
        HKEY h = nullptr;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, progid.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return false;
        RegCloseKey(h);
        return true;
    }
    std::pair<std::string, std::optional<wstring>> state(const wstring& progid) {
        const wstring key = lower(progid);
        auto it = memo.find(key);
        if (it == memo.end()) it = memo.emplace(key, judge(progid, 0)).first;
        return it->second;
    }
    std::pair<std::string, std::optional<wstring>> judge(const wstring& progid, int depth) {
        if (progid.empty() || depth > 3) return {"unknown", std::nullopt};
        if (!exists_cr(progid)) return {"missing", std::nullopt};
        Val cur = value(L"HKCR", progid + L"\\CurVer");
        if (cur.is_str && !cur.s.empty() && lower(cur.s) != lower(progid)) {
            auto r = judge(cur.s, depth + 1);
            if (r.first != "missing") return r;
        }
        if (exists(L"HKCR", progid + L"\\CLSID")) return {"ok", std::nullopt};
        return verbs_state([&](const wstring& sub) { return subkeys(L"HKCR", progid + L"\\" + sub); },
                           [&](const wstring& sub, const wstring& name) { return value(L"HKCR", progid + L"\\" + sub, name); });
    }
    wstring friendly(const wstring& progid) {
        Val cmd;
        for (const wchar_t* verb : {L"open", L"edit", L"play"}) {
            cmd = value(L"HKCR", progid + L"\\shell\\" + verb + L"\\command");
            if (cmd.truthy) break;
        }
        auto exe = cmd.truthy && cmd.is_str ? command_target(cmd.s) : std::nullopt;
        if (exe) return fs::splitext(fs::basename(*exe)).first;
        Val name = value(L"HKCR", progid);
        if (name.is_str && !name.s.empty() && !starts_with(name.s, L"@")) return name.s;
        return progid;
    }
};

const std::map<std::string, const Rule*>& rule_by_key() {
    static const std::map<std::string, const Rule*> m = [] {
        std::map<std::string, const Rule*> r;
        for (auto& x : rules()) r[x.key] = &x;
        return r;
    }();
    return m;
}

Json issue(const std::string& cat, const wstring& hive, const wstring& path, const std::optional<wstring>& val, const wstring& title,
           const wstring& why, const std::optional<wstring>& target = std::nullopt, const Json& recheck = nullptr,
           const wstring& alt = L"", const std::string& kind = "Missing file", const std::optional<wstring>& group = std::nullopt,
           const std::optional<wstring>& service = std::nullopt) {
    wstring g = group ? *group : (target && !target->empty()) ? norm(resolve_path(*target)) : path;
    if (g.empty()) g = path;
    const wstring id = lower(full_path(hive, path) + L"|" + (val ? L"=" + *val : L""));
    return Json{{"cat", cat},
                {"hive", utf8(hive)},
                {"path", utf8(path)},
                {"value", val ? Json(utf8(*val)) : Json(nullptr)},
                {"title", utf8(title)},
                {"why", utf8(why)},
                {"target", target ? Json(utf8(*target)) : Json(nullptr)},
                {"alt", utf8(alt)},
                {"recheck", recheck},
                {"kind", kind},
                {"group", utf8(lower(g))},
                {"risk", rule_by_key().count(cat) ? rule_by_key().at(cat)->risk : "medium"},
                {"confidence", "high"},
                {"owner", nullptr},
                {"service", service ? Json(utf8(*service)) : Json(nullptr)},
                {"id", utf8(id)},
                {"machine", hive == L"HKLM"},
                {"tick", true}};
}
Json rc_missing(const wstring& t) { return {{"t", "missing"}, {"p", utf8(t)}}; }

using Out = std::vector<Json>;
struct Ctx {
    bool view32 = false, admin = false;
    Inventory inv;
    Classes cls;
};
using Check = std::function<void()>;

const wchar_t* kDot = L" \u00b7 ";

void openwith_values(Classes& cls, const wstring& hive, const wstring& path, const wstring& ext, Out& out) {
    for (auto& [vname, data] : values(hive, path)) {
        if (vname.empty() || windows_type(vname)) continue;
        auto [st, tgt] = cls.state(vname);
        if (st != "missing" && st != "broken") continue;
        wstring why = st == "missing" ? L"Suggests \u201c" + vname + L"\u201d, which no longer exists"
                                      : L"Suggests " + (fs::basename(tgt.value_or(L"")).empty() ? vname : fs::basename(tgt.value_or(L""))) +
                                            L", which is no longer there";
        out.push_back(issue("ext", hive, path, vname, ext + kDot + vname, why, tgt, Json{{"t", "progid"}, {"p", utf8(vname)}}, L"",
                            st == "missing" ? "Missing file type" : "Missing program", L"progid:" + lower(vname)));
    }
}

wstring alternative(Classes& cls, const wstring& hive, const wstring& ext, const wstring& broken) {
    std::vector<Val> cands;
    if (hive == L"HKCU") cands.push_back(value(L"HKLM", kClasses + L"\\" + ext));
    cands.push_back(value(L"HKCU", L"Software\\" + kCV + L"\\Explorer\\FileExts\\" + ext + L"\\UserChoice", L"ProgId"));
    for (const wchar_t* h : {L"HKCU", L"HKLM"})
        for (auto& [n, _d] : values(h, kClasses + L"\\" + ext + L"\\OpenWithProgids")) {
            Val v;
            v.present = v.is_str = true;
            v.s = n;
            v.truthy = !n.empty();
            cands.push_back(v);
        }
    std::set<wstring> seen;
    for (auto& c : cands) {
        if (!c.is_str || strip(c.s).empty() || lower(c.s) == lower(broken) || seen.count(lower(c.s))) continue;
        seen.insert(lower(c.s));
        if (cls.state(c.s).first == "ok") return cls.friendly(c.s);
    }
    return L"";
}

void rule_ext(Ctx& ctx, Out& out, const Check& check) {
    Classes& cls = ctx.cls;
    for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
        for (auto& name : subkeys(hive, kClasses)) {
            check();
            if (!starts_with(name, L".") || name.size() < 2) continue;
            const wstring ext_path = kClasses + L"\\" + name;
            Val prog = value(hive, ext_path);
            if (wstring(hive) == L"HKCU") {
                auto c = counts(hive, ext_path);
                if (c && c->first == 0 && c->second == 0) {
                    out.push_back(issue("ext", hive, ext_path, std::nullopt, name + L" files", L"An empty file type entry", std::nullopt,
                                        Json{{"t", "empty"}, {"h", utf8(hive)}, {"p", utf8(ext_path)}}, L"", "Orphaned entry"));
                    continue;
                }
            }
            if (prog.is_str && !strip(prog.s).empty() && !windows_type(strip(prog.s))) {
                const wstring p = strip(prog.s);
                auto [st, tgt] = cls.state(p);
                if (st == "missing" || st == "broken") {
                    wstring alt = alternative(cls, hive, name, p);
                    wstring why = st == "missing" ? L"Points to the file type \u201c" + p + L"\u201d, which no longer exists"
                                                  : L"Opens with " + tgt.value_or(L"None") + L", which is no longer there";
                    out.push_back(issue("ext", hive, ext_path, L"", name + L" files", why, tgt, Json{{"t", "progid"}, {"p", utf8(p)}}, alt,
                                        st == "missing" ? "Missing file type" : "Missing program", L"progid:" + lower(p)));
                }
            }
            openwith_values(cls, hive, ext_path + L"\\OpenWithProgids", name, out);
        }
    }
    const wstring fe = L"Software\\" + kCV + L"\\Explorer\\FileExts";
    for (auto& name : subkeys(L"HKCU", fe)) {
        check();
        if (starts_with(name, L".")) openwith_values(cls, L"HKCU", fe + L"\\" + name + L"\\OpenWithProgids", name, out);
    }
    for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {   // program file types and link handlers
        for (auto& name : subkeys(hive, kClasses)) {
            check();
            const wstring low = lower(name);
            if (starts_with(name, L".") || class_skip().count(low) || windows_type(name)) continue;
            const wstring path = kClasses + L"\\" + name;
            if (!exists(hive, path + L"\\shell") || exists(hive, path + L"\\CLSID")) continue;
            auto [st, tgt] = verbs_state([&](const wstring& sub) { return subkeys(hive, path + L"\\" + sub); },
                                         [&](const wstring& sub, const wstring& n) { return value(hive, path + L"\\" + sub, n); });
            if (st != "broken") continue;
            const bool link = value(hive, path, L"URL Protocol").present;
            Val label = value(hive, path);
            wstring title = name + (label.is_str && !label.s.empty() && !starts_with(label.s, L"@") && lower(label.s) != low ? kDot + label.s : L"");
            out.push_back(issue("ext", hive, path, std::nullopt, title,
                                wstring(link ? L"Link handler" : L"File type") + L" for " + tgt.value_or(L"None") + L", which is no longer there",
                                tgt, rc_missing(tgt.value_or(L"")), L"", "Missing program", L"progid:" + low));
        }
    }
}

void rule_shared(Ctx&, Out& out, const Check& check) {
    for (const wstring& base : {L"SOFTWARE\\" + kCV + L"\\SharedDLLs", L"SOFTWARE\\WOW6432Node\\" + kCV + L"\\SharedDLLs"})
        for (auto& [name, _d] : values(L"HKLM", base)) {
            check();
            if (path_state(name) == "missing")
                out.push_back(issue("shared", L"HKLM", base, name, fs::basename(name).empty() ? name : fs::basename(name),
                                    name + L" is no longer there", name, rc_missing(name)));
        }
}

std::optional<std::vector<std::pair<std::string, std::optional<wstring>>>> com_server_states(const wstring& hive, const wstring& clsid_path) {
    std::set<wstring> subs;
    for (auto& s : subkeys(hive, clsid_path)) subs.insert(lower(s));
    if (subs.count(L"treatas") || value(hive, clsid_path, L"AppID").present) return std::nullopt;
    std::vector<std::pair<std::string, std::optional<wstring>>> states;
    for (const wstring srv : {L"InprocServer32", L"LocalServer32", L"InprocHandler32"}) {
        if (!subs.count(lower(srv))) continue;
        const wstring p = clsid_path + L"\\" + srv;
        if (value(hive, p, L"Assembly").present || value(hive, p, L"Class").present) return std::nullopt;   // a .NET class
        Val raw = value(hive, p);
        if (!raw.is_str || strip(raw.s).empty()) continue;
        std::optional<wstring> tgt = srv == L"LocalServer32" ? command_target(raw.s) : std::optional<wstring>(resolve_path(raw.s));
        if (tgt && tgt->empty()) tgt.reset();
        states.emplace_back(tgt ? path_state(*tgt) : "unknown", tgt);
    }
    if (states.empty()) return std::nullopt;
    return states;
}

void rule_com(Ctx& ctx, Out& out, const Check& check) {
    struct View {
        wstring hive, base;
        std::optional<wstring> other;
    };
    std::vector<View> views = {{L"HKCU", kClasses + L"\\CLSID", std::nullopt},
                               {L"HKLM", kClasses + L"\\CLSID", kClasses + L"\\WOW6432Node\\CLSID"}};
    if (ctx.view32) views.push_back({L"HKLM", kClasses + L"\\WOW6432Node\\CLSID", kClasses + L"\\CLSID"});
    for (auto& v : views) {
        for (auto& name : subkeys(v.hive, v.base)) {
            check();
            auto guid = norm_guid(name);
            if (!guid) continue;
            const wstring path = v.base + L"\\" + name;
            auto states = com_server_states(v.hive, path);
            if (!states) continue;
            bool all_missing = std::all_of(states->begin(), states->end(), [](auto& s) { return s.first == "missing"; });
            if (!all_missing) continue;
            if (v.other && exists(v.hive, *v.other + L"\\" + name)) {
                auto alt = com_server_states(v.hive, *v.other + L"\\" + name);
                if (alt && std::any_of(alt->begin(), alt->end(), [](auto& s) { return s.first != "missing"; })) continue;
            }
            auto tgt = (*states)[0].second;
            Val label = value(v.hive, path);
            wstring title = label.is_str && !strip(label.s).empty() && !starts_with(label.s, L"@") ? label.s : *guid;
            out.push_back(issue("com", v.hive, path, std::nullopt, title,
                                *guid + L" runs " + tgt.value_or(L"None") + L", which is no longer there" +
                                    (contains(lower(v.base), L"wow6432node") ? L" (32-bit)" : L""),
                                tgt, rc_missing(tgt.value_or(L""))));
        }
    }
}

void rule_typelib(Ctx&, Out& out, const Check& check) {
    static const std::wregex lcid_re(L"[0-9a-fA-F]+");
    static const std::wregex res_re(LR"((\.\w+)\\\d+$)");
    for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
        const wstring base = kClasses + L"\\TypeLib";
        for (auto& name : subkeys(hive, base)) {
            check();
            auto guid = norm_guid(name);
            if (!guid) continue;
            for (auto& ver : subkeys(hive, base + L"\\" + name)) {
                const wstring vpath = base + L"\\" + name + L"\\" + ver;
                std::vector<wstring> files;
                for (auto& lcid : subkeys(hive, vpath)) {
                    if (!std::regex_match(lcid, lcid_re)) continue;
                    for (auto& plat : subkeys(hive, vpath + L"\\" + lcid)) {
                        Val raw = value(hive, vpath + L"\\" + lcid + L"\\" + plat);
                        if (raw.is_str && !strip(raw.s).empty())
                            files.push_back(std::regex_replace(resolve_path(raw.s), res_re, L"$1", std::regex_constants::format_first_only));
                    }
                }
                if (files.empty()) continue;
                if (std::all_of(files.begin(), files.end(), [](const wstring& f) { return path_state(f) == "missing"; })) {
                    Val label = value(hive, vpath);
                    wstring title = (label.is_str && !strip(label.s).empty() ? label.s : *guid) + L" " + ver;
                    Json ps = Json::array();
                    for (auto& f : files) ps.push_back(utf8(f));
                    out.push_back(issue("typelib", hive, vpath, std::nullopt, title, fs::basename(files[0]) + L" is no longer there", files[0],
                                        Json{{"t", "all_missing"}, {"ps", ps}, {"win", false}}));
                }
            }
        }
    }
}

void rule_apps(Ctx&, Out& out, const Check& check) {
    for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
        const wstring base = kClasses + L"\\Applications";
        for (auto& name : subkeys(hive, base)) {
            check();
            const wstring path = base + L"\\" + name;
            auto [st, tgt] = verbs_state([&](const wstring& sub) { return subkeys(hive, path + L"\\" + sub); },
                                         [&](const wstring& sub, const wstring& n) { return value(hive, path + L"\\" + sub, n); });
            if (st == "broken")
                out.push_back(issue("apps", hive, path, std::nullopt, name, L"Opens " + tgt.value_or(L"None") + L", which is no longer there", tgt,
                                    rc_missing(tgt.value_or(L"")), L"", "Missing program"));
        }
    }
}

void rule_fonts(Ctx&, Out& out, const Check& check) {
    const wstring fonts_dir = fs::join(windir(), L"Fonts");
    const wstring user_fonts = fs::join({fs::env_or(L"LOCALAPPDATA", L""), L"Microsoft", L"Windows", L"Fonts"});
    const wstring base = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts";
    for (const wchar_t* hive : {L"HKLM", L"HKCU"}) {
        for (auto& [name, data] : values(hive, base)) {
            check();
            if (!data.is_str || strip(data.s).empty()) continue;
            const wstring f = resolve_path(data.s);
            std::vector<wstring> cands = contains(f, L"\\") ? std::vector<wstring>{f} : std::vector<wstring>{fs::join(fonts_dir, f), fs::join(user_fonts, f)};
            if (std::all_of(cands.begin(), cands.end(), [](const wstring& c) { return path_state(c, true, true) == "missing"; })) {
                Json ps = Json::array();
                for (auto& c : cands) ps.push_back(utf8(c));
                out.push_back(issue("fonts", hive, base, name, name, fs::basename(f) + L" is no longer there", cands[0],
                                    Json{{"t", "all_missing"}, {"ps", ps}, {"win", true}}));
            }
        }
    }
}

void rule_apppaths(Ctx&, Out& out, const Check& check) {
    const wstring rel = kCV + L"\\App Paths";
    for (auto& [hive, base] : std::vector<std::pair<wstring, wstring>>{
             {L"HKLM", L"SOFTWARE\\" + rel}, {L"HKLM", L"SOFTWARE\\WOW6432Node\\" + rel}, {L"HKCU", L"Software\\" + rel}}) {
        for (auto& name : subkeys(hive, base)) {
            check();
            const wstring path = base + L"\\" + name;
            Val tgt = value(hive, path);
            if (!tgt.is_str || strip(tgt.s).empty()) continue;
            auto ct = command_target(tgt.s);
            const wstring exe = ct && !ct->empty() ? *ct : resolve_path(tgt.s);
            if (path_state(exe) == "missing")
                out.push_back(issue("apppaths", hive, path, std::nullopt, name, L"Points to " + exe + L", which is no longer there", exe,
                                    rc_missing(exe), L"", "Missing program"));
        }
    }
}

void rule_help(Ctx&, Out& out, const Check& check) {
    for (const wchar_t* base : {L"SOFTWARE\\Microsoft\\Windows\\Help", L"SOFTWARE\\Microsoft\\Windows\\HTML Help",
                                L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\Help", L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\HTML Help"}) {
        for (auto& [name, data] : values(L"HKLM", base)) {
            check();
            if (name.empty() || !data.is_str || strip(data.s).empty()) continue;
            const wstring f = fs::join(resolve_path(data.s), name);
            if (path_state(f) == "missing")
                out.push_back(issue("help", L"HKLM", base, name, name, f + L" is no longer there", f, rc_missing(f)));
        }
    }
}

void rule_installer(Ctx&, Out& out, const Check& check) {
    const wstring base = L"SOFTWARE\\" + kCV + L"\\Installer\\Folders";
    for (auto& [name, _d] : values(L"HKLM", base)) {
        check();
        if (path_state(name) == "missing") {
            const wstring s = rstrip(name, L'\\');
            out.push_back(issue("installer", L"HKLM", base, name, fs::basename(s).empty() ? s : fs::basename(s), s + L" is no longer there", name,
                                rc_missing(name), L"", "Missing folder"));
        }
    }
}

void rule_obsolete(Ctx&, Out& out, const Check& check) {
    for (auto& [hive, base] : std::vector<std::pair<wstring, wstring>>{{L"HKLM", L"SOFTWARE\\" + kCV + L"\\Uninstall"},
                                                                      {L"HKLM", L"SOFTWARE\\WOW6432Node\\" + kCV + L"\\Uninstall"},
                                                                      {L"HKCU", L"Software\\" + kCV + L"\\Uninstall"}}) {
        for (auto& name : subkeys(hive, base)) {
            check();
            const wstring path = base + L"\\" + name;
            std::map<wstring, Val> vals;
            for (auto& [n, d] : values(hive, path)) vals[lower(n)] = d;   // (later duplicates win, as in a dict)
            auto get = [&](const wchar_t* k) { auto it = vals.find(k); return it == vals.end() ? Val{} : it->second; };
            Val disp = get(L"displayname"), us = get(L"uninstallstring");
            if (!disp.is_str || strip(disp.s).empty() || !us.is_str || strip(us.s).empty()) continue;
            Val sc = get(L"systemcomponent"), wi = get(L"windowsinstaller");
            if ((sc.is_int && sc.i == 1) || (wi.is_int && wi.i == 1) || get(L"parentkeyname").truthy || get(L"releasetype").truthy ||
                contains(lower(us.s), L"msiexec") || norm_guid(name))
                continue;
            auto exe = command_target(us.s);
            if (!exe || exe->empty() || path_state(*exe) != "missing") continue;
            Val loc = get(L"installlocation");
            if (loc.is_str && !strip(loc.s).empty() && path_state(loc.s) != "missing") continue;
            out.push_back(issue("obsolete", hive, path, std::nullopt, strip(disp.s),
                                L"Its uninstaller (" + fs::basename(*exe) + L") and folder are gone", exe, rc_missing(*exe), L"", "Orphaned entry"));
        }
    }
}

void rule_startup(Ctx&, Out& out, const Check& check) {
    for (auto& [hive, base] : std::vector<std::pair<wstring, wstring>>{
             {L"HKCU", L"Software\\" + kCV + L"\\Run"}, {L"HKCU", L"Software\\" + kCV + L"\\RunOnce"},
             {L"HKLM", L"SOFTWARE\\" + kCV + L"\\Run"}, {L"HKLM", L"SOFTWARE\\" + kCV + L"\\RunOnce"},
             {L"HKLM", L"SOFTWARE\\WOW6432Node\\" + kCV + L"\\Run"}, {L"HKLM", L"SOFTWARE\\WOW6432Node\\" + kCV + L"\\RunOnce"}}) {
        for (auto& [name, data] : values(hive, base)) {
            check();
            if (name.empty() || !data.is_str) continue;
            auto exe = command_target(data.s);
            if (exe && !exe->empty() && path_state(*exe) == "missing")
                out.push_back(issue("startup", hive, base, name, name, L"Starts " + *exe + L", which is no longer there", exe, rc_missing(*exe), L"",
                                    "Missing program"));
        }
    }
}

void rule_menuorder(Ctx&, Out& out, const Check& check) {
    const wstring path = L"Software\\" + kCV + L"\\Explorer\\MenuOrder";
    check();
    if (exists(L"HKCU", path))
        out.push_back(issue("menuorder", L"HKCU", path, std::nullopt, L"Start Menu order",
                            L"The old Start menu's saved order; Windows rebuilds it if needed", std::nullopt,
                            Json{{"t", "exists"}, {"h", "HKCU"}, {"p", utf8(path)}}, L"", "Obsolete cache"));
}

void rule_mui(Ctx&, Out& out, const Check& check) {
    static const std::wregex re(LR"(^(.+?\.exe)\.(FriendlyAppName|ApplicationCompany)$)", std::regex::icase);
    const wstring base = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache";
    for (auto& [name, data] : values(L"HKCU", base)) {
        check();
        if (name.empty() || starts_with(name, L"@")) continue;
        std::wsmatch m;
        if (!std::regex_search(name, m, re)) continue;
        const wstring exe = m[1].str();
        if (path_state(exe) == "missing") {
            const bool friendly = lower(m[2].str()) == L"friendlyappname";
            const wstring shown = friendly && data.is_str && !data.s.empty() ? data.s : fs::basename(exe);
            out.push_back(issue("mui", L"HKCU", base, name, shown + (friendly ? L"" : L" (company)"), exe + L" is no longer there", exe,
                                rc_missing(exe), L"", "Obsolete cache"));
        }
    }
}

void rule_sounds(Ctx&, Out& out, const Check& check) {
    const wstring base = L"AppEvents\\Schemes\\Apps";
    for (auto& app : subkeys(L"HKCU", base))
        for (auto& ev : subkeys(L"HKCU", base + L"\\" + app)) {
            check();
            for (auto& scheme : subkeys(L"HKCU", base + L"\\" + app + L"\\" + ev)) {
                const wstring path = base + L"\\" + app + L"\\" + ev + L"\\" + scheme;
                Val wav = value(L"HKCU", path);
                if (wav.is_str && !strip(wav.s).empty() && path_state(wav.s) == "missing")
                    out.push_back(issue("sounds", L"HKCU", path, L"", ev + L" (" + app + L")",
                                        L"Plays " + resolve_path(wav.s) + L", which is no longer there", resolve_path(wav.s), rc_missing(wav.s)));
            }
        }
}

void rule_services(Ctx&, Out& out, const Check& check) {
    const wstring base = L"SYSTEM\\CurrentControlSet\\Services";
    for (auto& name : subkeys(L"HKLM", base)) {
        check();
        const wstring path = base + L"\\" + name;
        Val typ = value(L"HKLM", path, L"Type"), start = value(L"HKLM", path, L"Start"), img = value(L"HKLM", path, L"ImagePath");
        if (!typ.is_int || !(typ.i & 0x30) || (typ.i & 0x0F) || !img.is_str) continue;   // drivers and odd entries: never
        if (start.is_int && (start.i == 0 || start.i == 1)) continue;                       // boot and system start: never
        auto exe = command_target(img.s);
        if (exe && !exe->empty() && path_state(*exe) == "missing") {
            Val disp = value(L"HKLM", path, L"DisplayName");
            const wstring title = disp.is_str && !disp.s.empty() && !starts_with(disp.s, L"@") ? disp.s : name;
            out.push_back(issue("services", L"HKLM", path, std::nullopt, title, L"Runs " + *exe + L", which is no longer there", exe,
                                rc_missing(*exe), L"", "Missing program", std::nullopt, name));
        }
    }
}

using Analyser = void (*)(Ctx&, Out&, const Check&);
const std::map<std::string, Analyser>& analysers() {
    static const std::map<std::string, Analyser> m = {
        {"ext", rule_ext},         {"shared", rule_shared},     {"com", rule_com},           {"typelib", rule_typelib},
        {"apps", rule_apps},       {"fonts", rule_fonts},       {"apppaths", rule_apppaths}, {"help", rule_help},
        {"installer", rule_installer}, {"obsolete", rule_obsolete}, {"startup", rule_startup}, {"menuorder", rule_menuorder},
        {"mui", rule_mui},         {"sounds", rule_sounds},     {"services", rule_services}};
    return m;
}

std::string s_(const Json& o, const char* k) { return o.contains(k) && o[k].is_string() ? o[k].get<std::string>() : std::string(); }
wstring ws_(const Json& o, const char* k) { return wide(s_(o, k)); }

std::vector<Json> validate(std::vector<Json> issues, Ctx& ctx) {
    std::vector<Json> keep;
    for (auto& i : issues) {
        auto own = i["target"].is_string() ? ctx.inv.owner(ws_(i, "target")) : std::nullopt;
        i["owner"] = own ? Json(utf8(*own)) : Json(nullptr);
        if (own) i["confidence"] = "medium";   // its program is still installed: maybe moved or updating
        bool locked = false;
        if (!i["service"].is_null()) {
            if (!ctx.admin) locked = true;
        } else if (access_state(ws_(i, "hive"), ws_(i, "path"), i["value"].is_null()) == "denied") {
            if (i["machine"].get<bool>() && !ctx.admin)
                locked = true;
            else
                continue;   // protected by Windows: never offered
        }
        if (locked) i["locked"] = true;
        i["tick"] = s_(i, "risk") == "low" && s_(i, "confidence") == "high" && !locked;
        keep.push_back(std::move(i));
    }
    std::map<std::string, int> deps;
    for (auto& i : keep) ++deps[s_(i, "group")];
    for (auto& i : keep) i["deps"] = deps[s_(i, "group")] - 1;
    return keep;
}

bool recheck_ok(const Json& rc) {
    if (rc.is_null()) return true;
    const std::string t = s_(rc, "t");
    if (t == "missing") return path_state(ws_(rc, "p")) == "missing";
    if (t == "empty") {
        auto c = counts(ws_(rc, "h"), ws_(rc, "p"));
        return c && c->first == 0 && c->second == 0;
    }
    if (t == "progid") {
        Classes fresh;
        auto st = fresh.state(ws_(rc, "p")).first;
        return st == "missing" || st == "broken";
    }
    if (t == "all_missing") {
        const bool win = rc.value("win", false);
        for (auto& p : rc["ps"])
            if (path_state(wide(p.get<std::string>()), true, win) != "missing") return false;
        return true;
    }
    if (t == "exists") return exists(ws_(rc, "h"), ws_(rc, "p"));
    return true;
}

std::string stamp(const char* fmt) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::string f = fmt;
    auto put = [&](const char* k, int v, int w) {
        auto at = f.find(k);
        if (at != std::string::npos) f.replace(at, 2, std::format("{:0{}}", v, w));
    };
    put("%Y", t.wYear, 4);
    put("%m", t.wMonth, 2);
    put("%d", t.wDay, 2);
    put("%H", t.wHour, 2);
    put("%M", t.wMinute, 2);
    put("%S", t.wSecond, 2);
    return f;
}

void prune(const wstring& folder, const wstring& prefix, size_t keep = 20) {
    std::vector<wstring> names;
    try {
        for (auto& n : fs::listdir(folder))
            if (starts_with(n, prefix) && n.size() >= 4 && n.substr(n.size() - 4) == L".txt") names.push_back(n);
    } catch (...) {
        return;
    }
    std::sort(names.begin(), names.end());
    for (size_t i = 0; i + keep < names.size(); ++i) DeleteFileW(fs::join(folder, names[i]).c_str());
}

}  // namespace

const std::vector<Rule>& rules() {
    static const std::vector<Rule> r = {
        {"ext", "File extensions", "low", "file types, Open with entries and links that point to programs that are gone"},
        {"shared", "Shared DLLs", "low", "shared file counters for files that are gone"},
        {"com", "ActiveX / COM", "medium", "components whose program file is gone"},
        {"typelib", "Type libraries", "medium", "type libraries whose file is gone"},
        {"apps", "Applications", "low", "programs listed for Open with that are gone"},
        {"fonts", "Fonts", "low", "fonts whose file is gone"},
        {"apppaths", "Application paths", "low", "Run-box shortcuts to programs that are gone"},
        {"help", "Help files", "low", "help files that are gone"},
        {"installer", "Installer", "low", "folders Windows Installer tracks that are gone"},
        {"obsolete", "Obsolete software", "medium", "programs listed as installed whose files are gone"},
        {"startup", "Startup entries", "low", "programs set to start with Windows that are gone"},
        {"menuorder", "Start Menu ordering", "low", "the old Start menu's saved order, which Windows rebuilds"},
        {"mui", "MUI cache", "low", "remembered names of programs that are gone"},
        {"sounds", "Sound events", "low", "sounds set to play files that are gone"},
        {"services", "Windows services", "high", "services whose program file is gone"},
    };
    return r;
}

Json scan(const std::atomic<bool>* cancel, const std::function<void(const std::string&, const Json&)>& on_step,
          const std::vector<std::string>& ignore, const std::vector<std::string>& rule_keys,
          const std::function<void(const std::string&)>& log) {
    auto say = [&](const std::string& s) {
        if (log) log(s);
    };
    reset_cache();
    const auto t0 = std::chrono::steady_clock::now();
    auto check = [&] {
        if (cancel && cancel->load()) throw Cancelled();
    };
    // steps 1-2
    const wstring nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    Val pname = value(L"HKLM", nt, L"ProductName"), cbn = value(L"HKLM", nt, L"CurrentBuildNumber"), dv = value(L"HKLM", nt, L"DisplayVersion");
    wstring name = pname.truthy && pname.is_str ? pname.s : L"Windows";
    int build = cbn.is_str ? _wtoi(cbn.s.c_str()) : 0;
    if (build >= 22000) {
        auto at = name.find(L"Windows 10");
        if (at != wstring::npos) name.replace(at, 10, L"Windows 11");
    }
    wstring arch = fs::env_or(L"PROCESSOR_ARCHITEW6432", L"");
    if (arch.empty()) arch = fs::env_or(L"PROCESSOR_ARCHITECTURE", L"AMD64");
    for (auto& c : arch) c = static_cast<wchar_t>(std::towupper(c));
    const bool os64 = arch == L"AMD64" || arch == L"ARM64" || arch == L"IA64";
    BOOL admin_flag = FALSE;
    {
        SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
        PSID group = nullptr;
        if (AllocateAndInitializeSid(&nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &group)) {
            CheckTokenMembership(nullptr, group, &admin_flag);
            FreeSid(group);
        }
    }
    Ctx ctx;
    ctx.admin = admin_flag != FALSE;
    ctx.view32 = os64 && exists(L"HKLM", L"SOFTWARE\\WOW6432Node");
    const wstring windows = strip(name + L" " + (dv.is_str ? dv.s : L""));
    Json env = {{"windows", utf8(windows)}, {"build", build}, {"arch", utf8(arch)}, {"view32", ctx.view32}, {"admin", ctx.admin},
                {"user", utf8(fs::env_or(L"USERNAME", L"?"))}, {"domain", utf8(fs::env_or(L"USERDOMAIN", L""))}};
    say(utf8(windows) + " (build " + std::to_string(build) + "), " + utf8(arch));
    std::vector<const Rule*> chosen;
    for (auto& r : rules())
        if (rule_keys.empty() || std::find(rule_keys.begin(), rule_keys.end(), r.key) != rule_keys.end()) chosen.push_back(&r);
    say("Loaded " + std::to_string(chosen.size()) + " cleaning rules");
    say("Software inventory: " + std::to_string(ctx.inv.programs.size()) + " installed programs");
    std::set<std::string> seen;
    for (auto& i : ignore) seen.insert(utf8(lower(wide(i))));
    std::vector<Json> all;
    for (const Rule* r : chosen) {
        check();
        Out part;
        analysers().at(r->key)(ctx, part, check);
        std::vector<Json> kept;
        for (auto& i : part)
            if (seen.insert(s_(i, "id")).second) kept.push_back(std::move(i));
        kept = validate(std::move(kept), ctx);
        Json arr = Json::array();
        for (auto& i : kept) arr.push_back(i);
        if (on_step) on_step(r->key, arr);
        for (auto& i : kept) all.push_back(std::move(i));
    }
    // the same leftover in two places: one row that fixes both
    std::vector<Json> merged;
    std::map<std::tuple<std::string, wstring, std::string, bool, bool>, size_t> by;
    for (auto& i : all) {
        auto k = std::make_tuple(s_(i, "cat"), lower(ws_(i, "title")), s_(i, "why"), i["machine"].get<bool>(), i.value("locked", false));
        auto it = by.find(k);
        if (it != by.end()) {
            Json& m = merged[it->second];
            if (!m.contains("also")) m["also"] = Json::array();
            m["also"].push_back(i);
        } else {
            by[k] = merged.size();
            merged.push_back(i);
        }
    }
    std::map<std::string, int> order;
    for (size_t n = 0; n < rules().size(); ++n) order[rules()[n].key] = static_cast<int>(n);
    std::stable_sort(merged.begin(), merged.end(), [&](const Json& a, const Json& b) {
        int oa = order.count(s_(a, "cat")) ? order[s_(a, "cat")] : 99, ob = order.count(s_(b, "cat")) ? order[s_(b, "cat")] : 99;
        if (oa != ob) return oa < ob;
        return fs::py_less(lower(ws_(a, "title")), lower(ws_(b, "title")));
    });
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // step 11: the report
    std::vector<std::string> lines = {"Orbit registry scan", std::string(19, '='), stamp("%Y-%m-%d %H:%M:%S"),
                                      "System: " + utf8(windows) + " (build " + std::to_string(build) + "), " + utf8(arch),
                                      "User: " + s_(env, "domain") + "\\" + s_(env, "user") + " (" + (ctx.admin ? "administrator" : "standard rights") + ")",
                                      std::string("Registry views: 64-bit") + (ctx.view32 ? " and 32-bit" : ""),
                                      "Installed programs: " + std::to_string(ctx.inv.programs.size()), std::format("Scan time: {:.1f} s", secs), ""};
    for (const Rule* r : chosen) {
        std::vector<const Json*> items;
        for (auto& i : merged)
            if (s_(i, "cat") == r->key) items.push_back(&i);
        lines.push_back(std::string("[") + r->title + "] " + std::to_string(items.size()) + " found, " + r->risk + " risk");
        for (auto* i : items) {
            auto loc = [](const Json& x) {
                return utf8(full_path(ws_(x, "hive"), ws_(x, "path"))) +
                       (x["value"].is_null() ? "" : "  value: " + (s_(x, "value").empty() ? std::string("(Default)") : s_(x, "value")));
            };
            lines.push_back("  - " + s_(*i, "title") + ": " + s_(*i, "why"));
            lines.push_back("      " + s_(*i, "kind") + "; confidence " + s_(*i, "confidence") + "; risk " + s_(*i, "risk") +
                            ((*i)["owner"].is_string() ? "; owner " + s_(*i, "owner") : "") +
                            ((*i).value("deps", 0) ? "; " + std::to_string((*i)["deps"].get<int>()) + " related" : ""));
            lines.push_back("      " + loc(*i));
            if (i->contains("also"))
                for (auto& a : (*i)["also"]) lines.push_back("      " + loc(a));
        }
        lines.push_back("");
    }
    std::string report;
    for (size_t k = 0; k < lines.size(); ++k) report += (k ? "\r\n" : "") + lines[k];
    Json issues = Json::array();
    for (auto& i : merged) issues.push_back(std::move(i));
    return {{"issues", issues}, {"report", report}, {"env", env}, {"seconds", secs}};
}

bool still_there(const Json& i) {
    const wstring h = ws_(i, "hive"), p = ws_(i, "path");
    if (i["value"].is_null()) {
        if (!exists(h, p)) return false;
    } else if (!value_exists(h, p, ws_(i, "value"))) {
        return false;
    }
    try {
        return recheck_ok(i.contains("recheck") ? i["recheck"] : Json());
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------- backups (regedit's .reg format)
namespace {
void hex_line(std::wstring& out, const std::wstring& head, const BYTE* data, DWORD len) {
    std::wstring line = head;
    for (DWORD i = 0; i < len; ++i) {
        wchar_t b[4];
        swprintf_s(b, L"%02x", data[i]);
        line += b;
        if (i + 1 < len) {
            line += L",";
            if (line.size() > 76) {
                out += line + L"\\\r\n";
                line = L"  ";
            }
        }
    }
    out += line + L"\r\n";
}
std::wstring quoted(const std::wstring& s) {
    std::wstring q = L"\"";
    for (wchar_t c : s) {
        if (c == L'\\' || c == L'"') q += L'\\';
        q += c;
    }
    return q + L"\"";
}
void export_rec(HKEY k, const std::wstring& full, std::wstring& out) {
    out += L"[" + full + L"]\r\n";
    DWORD max_name = 0, max_data = 0, nsub = 0, max_sub = 0;
    RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &nsub, &max_sub, nullptr, nullptr, &max_name, &max_data, nullptr, nullptr);
    std::vector<wchar_t> name(max_name + 2);
    std::vector<BYTE> data(max_data + 2);
    for (DWORD i = 0;; ++i) {
        DWORD n = static_cast<DWORD>(name.size()), len = static_cast<DWORD>(data.size()), type = 0;
        LONG rc = RegEnumValueW(k, i, name.data(), &n, nullptr, &type, data.data(), &len);
        if (rc == ERROR_MORE_DATA) {
            name.resize(name.size() * 2 + 256);
            data.resize(data.size() * 2 + 4096);
            --i;
            continue;
        }
        if (rc != ERROR_SUCCESS) break;
        const std::wstring vn(name.data(), n);
        const std::wstring head = vn.empty() ? L"@=" : quoted(vn) + L"=";
        const auto* w = reinterpret_cast<const wchar_t*>(data.data());
        const size_t wn = len / sizeof(wchar_t);
        bool plain = type == REG_SZ && wn > 0 && w[wn - 1] == 0 && std::wcslen(w) == wn - 1;
        if (plain)
            for (size_t c = 0; c + 1 < wn; ++c)
                if (w[c] == L'\r' || w[c] == L'\n') plain = false;
        if (plain) {
            out += head + quoted(std::wstring(w, wn - 1)) + L"\r\n";
        } else if (type == REG_DWORD && len == 4) {
            wchar_t b[16];
            swprintf_s(b, L"dword:%08x", *reinterpret_cast<const DWORD*>(data.data()));
            out += head + b + L"\r\n";
        } else if (type == REG_BINARY) {
            hex_line(out, head + L"hex:", data.data(), len);
        } else {
            wchar_t t[16];
            swprintf_s(t, L"hex(%x):", type);
            hex_line(out, head + t, data.data(), len);
        }
    }
    out += L"\r\n";
    std::vector<wchar_t> sub(max_sub + 2);
    std::vector<std::wstring> subs;
    for (DWORD i = 0;; ++i) {
        DWORD n = static_cast<DWORD>(sub.size());
        if (RegEnumKeyExW(k, i, sub.data(), &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        subs.emplace_back(sub.data(), n);
    }
    for (auto& s : subs) {
        HKEY c = nullptr;
        if (RegOpenKeyExW(k, s.c_str(), 0, KEY_READ, &c) != ERROR_SUCCESS) continue;
        export_rec(c, full + L"\\" + s, out);
        RegCloseKey(c);
    }
}
}  // namespace

std::string export_key(const std::wstring& hive, const std::wstring& path) {
    Key k(hive, path);
    if (!k) throw std::runtime_error("couldn't back up " + utf8(full_path(hive, path)) + ": it can't be read");
    std::wstring out;
    export_rec(k.h, full_path(hive, path), out);
    while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n')) out.pop_back();
    return utf8(out);
}

void write_reg(const std::wstring& file, const std::vector<std::string>& chunks) {
    std::wstring data = L"Windows Registry Editor Version 5.00\r\n\r\n";
    for (size_t i = 0; i < chunks.size(); ++i) data += (i ? L"\r\n\r\n" : L"") + wide(chunks[i]);
    data += L"\r\n";
    std::ofstream f(std::filesystem::path(file), std::ios::binary);
    f.write("\xFF\xFE", 2);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size() * sizeof(wchar_t)));
    if (!f) throw std::runtime_error("couldn't write the backup " + utf8(file));
}

std::wstring backups_folder() {
    const auto base = settings_path();
    std::filesystem::path dir = (base ? base->parent_path() : std::filesystem::temp_directory_path()) / L"Backups" / L"Registry";
    return dir.wstring();
}

std::wstring save_report(const std::string& text, const std::wstring& folder) {
    prune(folder, L"Scan-");
    try {
        std::filesystem::create_directories(folder);
        const std::wstring path = fs::join(folder, wide("Scan-" + stamp("%Y%m%d-%H%M%S") + ".txt"));
        std::ofstream f(std::filesystem::path(path), std::ios::binary);
        f << "\xEF\xBB\xBF" << text << "\r\n";
        return f ? path : L"";
    } catch (...) {
        return L"";
    }
}

// ---------------------------------------------------------------- fixing
namespace {

bool gone(const Json& i) {
    const wstring h = ws_(i, "hive"), p = ws_(i, "path");
    if (!i["service"].is_null()) {
        Val df = value(h, p, L"DeleteFlag");
        return !exists(h, p) || (df.is_int && df.i == 1);
    }
    return i["value"].is_null() ? !exists(h, p) : !value_exists(h, p, ws_(i, "value"));
}

std::string win_error(LONG rc) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(rc), 0,
                   reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring t = msg ? msg : L"error " + std::to_wstring(rc);
    LocalFree(msg);
    return utf8(strip(t));
}

// One change (pdu_registry._delete). Throws with the reason.
void delete_one(Json& i) {
    const wstring h = ws_(i, "hive"), p = ws_(i, "path");
    if (i["value"].is_string() && i["value"].get<std::string>().empty() && s_(i, "cat") == "ext") {
        auto c = counts(h, p);
        if (c && c->first == 0 && c->second == 1) i["value"] = nullptr;   // the broken link was all it held: the empty key helps no one
    }
    if (i["value"].is_null()) {
        const auto cut = p.find_last_of(L'\\');
        const wstring parent = cut == wstring::npos ? L"" : p.substr(0, cut), leaf = cut == wstring::npos ? p : p.substr(cut + 1);
        HKEY k = nullptr;
        LONG rc = RegOpenKeyExW(root_of(h), parent.c_str(), 0, KEY_ALL_ACCESS | kView, &k);
        if (rc != ERROR_SUCCESS) throw std::runtime_error(win_error(rc));
        rc = RegDeleteTreeW(k, leaf.c_str());
        RegCloseKey(k);
        if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) throw std::runtime_error(win_error(rc));
        if (exists(h, p)) {
            rc = RegDeleteKeyExW(root_of(h), p.c_str(), kView, 0);
            if (rc != ERROR_SUCCESS) throw std::runtime_error(win_error(rc));
        }
        return;
    }
    HKEY k = nullptr;
    LONG rc = RegOpenKeyExW(root_of(h), p.c_str(), 0, KEY_SET_VALUE | kView, &k);
    if (rc != ERROR_SUCCESS) throw std::runtime_error(win_error(rc));
    rc = RegDeleteValueW(k, ws_(i, "value").c_str());
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS) throw std::runtime_error(win_error(rc));
}

void delete_service(const Json& i) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) throw std::runtime_error(win_error(static_cast<LONG>(GetLastError())));
    SC_HANDLE svc = OpenServiceW(scm, ws_(i, "service").c_str(), DELETE);
    DWORD err = svc ? 0 : GetLastError();
    if (svc) {
        if (!DeleteService(svc)) err = GetLastError();
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    if (err && err != ERROR_SERVICE_MARKED_FOR_DELETE && err != ERROR_SERVICE_DOES_NOT_EXIST) throw std::runtime_error(win_error(static_cast<LONG>(err)));
}

bool reg_import(const std::vector<std::string>& chunks, const std::wstring& folder) {
    const std::wstring tmp = fs::join(folder, wide(".rollback-" + stamp("%H%M%S") + ".reg"));
    bool ok = false;
    try {
        write_reg(tmp, chunks);
        ok = run_cmd({"reg", "import", utf8(tmp)}, std::chrono::seconds(120)).exit_code == 0;
    } catch (...) {
        ok = false;
    }
    DeleteFileW(tmp.c_str());
    return ok;
}

std::string location(const Json& i) {
    return utf8(full_path(ws_(i, "hive"), ws_(i, "path"))) +
           (i["value"].is_null() ? "" : "  value: " + (s_(i, "value").empty() ? std::string("(Default)") : s_(i, "value")));
}

}  // namespace

Json fix(const Json& chosen, const std::wstring& folder, const std::function<void(const std::string&)>& log) {
    auto say = [&](const std::string& s) {
        if (log) log(s);
    };
    std::vector<Json> issues;
    for (auto& i : chosen) {
        issues.push_back(i);
        if (i.contains("also"))
            for (auto& a : i["also"]) issues.push_back(a);
    }
    Json res = {{"backup", nullptr}, {"fixed", Json::array()}, {"skipped", Json::array()}, {"failed", Json::array()}, {"stopped", Json::array()},
                {"rolled_back", Json::array()}, {"unrecovered", Json::array()}, {"report", nullptr}};
    std::vector<Json> todo;
    for (auto& i : issues) (still_there(i) ? todo.push_back(i) : res["skipped"].push_back(i));   // step 14
    say("Rechecked " + std::to_string(issues.size()) + " entries: " + std::to_string(todo.size()) + " still need fixing");
    if (!todo.empty()) {
        // step 13: one backup of every key touched (any failure: nothing is removed)
        say("Backing up " + std::to_string(todo.size()) + " entries...");
        std::filesystem::create_directories(folder);
        std::map<std::string, std::string> chunks;
        std::vector<std::string> order;
        for (auto& i : todo) {
            const std::string key = utf8(full_path(ws_(i, "hive"), ws_(i, "path")));
            if (chunks.count(key)) continue;
            chunks[key] = export_key(ws_(i, "hive"), ws_(i, "path"));
            order.push_back(key);
        }
        const std::string st = stamp("%Y%m%d-%H%M%S");
        std::wstring dest = fs::join(folder, wide("Registry-" + st + ".reg"));
        for (int n = 2; GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES; ++n)
            dest = fs::join(folder, wide("Registry-" + st + "-" + std::to_string(n) + ".reg"));
        std::vector<std::string> all_chunks;
        for (auto& k : order) all_chunks.push_back(chunks[k]);
        write_reg(dest, all_chunks);
        res["backup"] = utf8(dest);
        say("Backup saved: " + utf8(dest));

        std::vector<std::string> group_order;
        std::map<std::string, std::vector<Json>> groups;
        for (auto& i : todo) {
            const std::string g = s_(i, "group");
            if (!groups.count(g)) group_order.push_back(g);
            groups[g].push_back(i);
        }
        for (auto& g : group_order) {   // step 15, a group at a time
            auto& items = groups[g];
            std::stable_sort(items.begin(), items.end(), [](const Json& a, const Json& b) {   // references before keys, services last
                auto rank = [](const Json& x) { return (x["value"].is_null() ? 2 : 0) + (x["service"].is_null() ? 0 : 1); };
                return rank(a) < rank(b);
            });
            std::vector<Json> done;
            for (size_t n = 0; n < items.size(); ++n) {
                Json& i = items[n];
                try {
                    if (!i["value"].is_null() && !value_exists(ws_(i, "hive"), ws_(i, "path"), ws_(i, "value"))) {
                        done.push_back(i);
                        continue;
                    }
                    if (!i["service"].is_null())
                        delete_service(i);
                    else
                        delete_one(i);
                    if (!gone(i)) throw std::runtime_error("it was still there afterwards");   // step 16
                    done.push_back(i);
                } catch (const std::exception& e) {   // step 18: the rest of the group left alone, its finished part put back
                    res["failed"].push_back(Json::array({i, std::string(e.what())}));
                    for (size_t k = n + 1; k < items.size(); ++k) res["stopped"].push_back(items[k]);
                    if (!done.empty()) {
                        std::vector<std::string> mine;
                        std::set<std::string> keys;
                        for (auto& d : done) keys.insert(utf8(full_path(ws_(d, "hive"), ws_(d, "path"))));
                        for (auto& k : order)
                            if (keys.count(k)) mine.push_back(chunks[k]);
                        const bool ok = reg_import(mine, folder);
                        for (auto& d : done) res[ok ? "rolled_back" : "unrecovered"].push_back(d);
                        say(ok ? "Rolled back " + std::to_string(done.size()) + " related change(s)"
                               : "Couldn't roll back " + std::to_string(done.size()) + " related change(s)");
                    }
                    done.clear();
                    break;
                }
            }
            for (auto& d : done) res["fixed"].push_back(d);   // step 17
        }
    }
    // step 19: the report
    std::vector<std::string> lines = {"Orbit registry fix", std::string(18, '='), stamp("%Y-%m-%d %H:%M:%S"),
                                      "Backup: " + (res["backup"].is_string() ? res["backup"].get<std::string>() : std::string("(nothing needed one)")), "",
                                      "Fixed: " + std::to_string(res["fixed"].size()),
                                      "Skipped (already gone or working again): " + std::to_string(res["skipped"].size()),
                                      "Failed: " + std::to_string(res["failed"].size()),
                                      "Stopped with a failed related change: " + std::to_string(res["stopped"].size()),
                                      "Rolled back: " + std::to_string(res["rolled_back"].size()),
                                      "Could not be rolled back: " + std::to_string(res["unrecovered"].size()), ""};
    auto row = [&](const std::string& tag, const Json& i, const std::string& extra = "") {
        const std::string cat = s_(i, "cat");
        std::string title = cat;
        for (auto& r : rules())
            if (cat == r.key) title = r.title;
        lines.push_back("[" + tag + "] " + title + ": " + s_(i, "title") + extra);
        lines.push_back("      " + location(i));
    };
    for (auto& i : res["fixed"]) row("fixed", i);
    for (auto& f : res["failed"]) row("FAILED", f[0], " (" + f[1].get<std::string>() + ")");
    for (auto& i : res["stopped"]) row("stopped", i);
    for (auto& i : res["rolled_back"]) row("rolled back", i);
    for (auto& i : res["unrecovered"]) row("NOT RECOVERED", i, " (restore it from the backup above)");
    for (auto& i : res["skipped"]) row("skipped", i);
    prune(folder, L"Report-");
    try {
        std::filesystem::create_directories(folder);
        const std::wstring path = fs::join(folder, wide("Report-" + stamp("%Y%m%d-%H%M%S") + ".txt"));
        std::ofstream f(std::filesystem::path(path), std::ios::binary);
        std::string text;
        for (auto& l : lines) text += l + "\r\n";
        f << "\xEF\xBB\xBF" << text;
        if (f) res["report"] = utf8(path);
    } catch (...) {
    }
    return res;
}

}  // namespace orbit::regclean
