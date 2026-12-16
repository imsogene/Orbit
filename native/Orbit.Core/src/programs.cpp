// Port of pdu_core.read_installed_programs. Registry values are taken as Python's winreg gives
// them (REG_SZ up to its first NUL, REG_DWORD / REG_QWORD as numbers, REG_MULTI_SZ as a list, other
// types as bytes), and str() / .strip() / .lower() / the regular expressions behave as in Python.
#include "orbit/programs.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

#include "orbit/fs.h"
#include "orbit/pytext.h"

namespace orbit::programs {
namespace {

using fs::utf8;

// A registry value as winreg returns it.
struct Value {
    enum class Kind { None, Str, Int, List, Bytes } kind = Kind::None;
    std::u32string s;
    std::uint64_t n = 0;
    std::vector<std::u32string> list;
    std::string bytes;
};

std::u32string u32(const std::wstring& w) {
    return py::to_u32(utf8(w));
}

std::optional<Value> query(HKEY key, const wchar_t* name) {
    DWORD type = 0, size = 0;
    if (::RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS) return std::nullopt;
    std::vector<BYTE> data(size + 4, 0);
    DWORD got = size;
    if (::RegQueryValueExW(key, name, nullptr, &type, data.data(), &got) != ERROR_SUCCESS) return std::nullopt;
    Value v;
    switch (type) {
        case REG_SZ:
        case REG_EXPAND_SZ: {
            const auto* w = reinterpret_cast<const wchar_t*>(data.data());
            const size_t chars = got / sizeof(wchar_t);
            v.kind = Value::Kind::Str;
            v.s = u32(std::wstring(w, wcsnlen(w, chars)));
            break;
        }
        case REG_DWORD:
            v.kind = Value::Kind::Int;
            v.n = got >= 4 ? *reinterpret_cast<const DWORD*>(data.data()) : 0;
            break;
        case REG_QWORD:
            v.kind = Value::Kind::Int;
            v.n = got >= 8 ? *reinterpret_cast<const std::uint64_t*>(data.data()) : 0;
            break;
        case REG_MULTI_SZ: {
            v.kind = Value::Kind::List;
            const auto* w = reinterpret_cast<const wchar_t*>(data.data());
            const size_t chars = got / sizeof(wchar_t);
            size_t i = 0;
            while (i < chars && w[i]) {
                const size_t len = wcsnlen(w + i, chars - i);
                v.list.push_back(u32(std::wstring(w + i, len)));
                i += len + 1;
            }
            break;
        }
        default:
            if (got == 0) return Value{};   // (None)
            v.kind = Value::Kind::Bytes;
            v.bytes.assign(reinterpret_cast<const char*>(data.data()), got);
            break;
    }
    return v;
}

std::string bytes_repr(const std::string& b) {
    const bool sq = b.find('\'') != std::string::npos, dq = b.find('"') != std::string::npos;
    const char q = (sq && !dq) ? '"' : '\'';
    std::string out = "b";
    out += q;
    char buf[8];
    for (unsigned char c : b) {
        if (c == static_cast<unsigned char>(q) || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c < 0x20 || c >= 0x7f) {
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
        } else out += static_cast<char>(c);
    }
    out += q;
    return out;
}

// str(value or "")
std::u32string str_or_empty(const std::optional<Value>& v) {
    if (!v) return {};
    switch (v->kind) {
        case Value::Kind::None: return {};
        case Value::Kind::Str: return v->s;
        case Value::Kind::Int: return v->n ? py::to_u32(std::to_string(v->n)) : std::u32string();
        case Value::Kind::List: {
            if (v->list.empty()) return {};
            std::string s = "[";
            for (size_t i = 0; i < v->list.size(); ++i) {
                if (i) s += ", ";
                s += py::repr(std::string_view(py::to_utf8(v->list[i])));
            }
            return py::to_u32(s + "]");
        }
        case Value::Kind::Bytes: return v->bytes.empty() ? std::u32string() : py::to_u32(bytes_repr(v->bytes));
    }
    return {};
}

bool truthy(const std::optional<Value>& v) {
    return !str_or_empty(v).empty();
}

bool equals_one(const std::optional<Value>& v) {
    return v && v->kind == Value::Kind::Int && v->n == 1;
}

std::u32string strip(const std::u32string& s) {
    return py::strip(s);
}

bool is_hex(char32_t c) {
    return (c >= U'0' && c <= U'9') || (c >= U'a' && c <= U'f') || (c >= U'A' && c <= U'F');
}

// GUID_RE at position i: {8-4-4-4-12 hex}; returns its length or 0.
size_t guid_at(const std::u32string& s, size_t i) {
    static const int groups[] = {8, 4, 4, 4, 12};
    size_t p = i;
    if (p >= s.size() || s[p] != U'{') return 0;
    ++p;
    for (int g = 0; g < 5; ++g) {
        for (int k = 0; k < groups[g]; ++k, ++p)
            if (p >= s.size() || !is_hex(s[p])) return 0;
        if (g < 4) {
            if (p >= s.size() || s[p] != U'-') return 0;
            ++p;
        }
    }
    if (p >= s.size() || s[p] != U'}') return 0;
    return p + 1 - i;
}

bool guid_fullmatch(const std::u32string& s) {
    return guid_at(s, 0) == s.size() && !s.empty();
}

// re.search(r"(?i)msiexec(?:\.exe)?\"?\s+/[ix]\s*(GUID)", uninstall).group(1)
std::optional<std::u32string> msiexec_guid(const std::u32string& s) {
    for (size_t start = 0; start < s.size(); ++start) {
        if (!py::re_startswith_ci(std::u32string_view(s).substr(start), "msiexec")) continue;
        size_t p = start + 7;
        // (?:\.exe)? then "? : try with and without, as the regex engine backtracks
        for (int with_exe = 1; with_exe >= 0; --with_exe) {
            size_t q = p;
            if (with_exe) {
                if (!py::re_startswith_ci(std::u32string_view(s).substr(q), ".exe")) continue;
                q += 4;
            }
            for (int with_quote = 1; with_quote >= 0; --with_quote) {
                size_t r = q;
                if (with_quote) {
                    if (r >= s.size() || s[r] != U'"') continue;
                    ++r;
                }
                size_t ws = r;
                while (ws < s.size() && py::isspace(s[ws])) ++ws;
                if (ws == r || ws >= s.size() || s[ws] != U'/') continue;   // \s+ then /
                ++ws;
                if (ws >= s.size() || !(py::re_ieq(s[ws], 'i') || py::re_ieq(s[ws], 'x'))) continue;
                ++ws;
                while (ws < s.size() && py::isspace(s[ws])) ++ws;
                if (const size_t len = guid_at(s, ws)) return s.substr(ws, len);
            }
        }
    }
    return std::nullopt;
}

// UPDATE_RE.match: ^(KB\d{6,}|(Security|Hotfix|Update) (Update )?for ) with re.I
bool is_update_name(const std::u32string& n) {
    const std::u32string_view s(n);
    if (py::re_startswith_ci(s, "kb")) {
        size_t d = 2;
        while (d < s.size() && py::digit_value(s[d]) >= 0) ++d;
        if (d - 2 >= 6) return true;
    }
    for (const char* w : {"security ", "hotfix ", "update "}) {
        if (!py::re_startswith_ci(s, w)) continue;
        const size_t p = std::string_view(w).size();
        if (py::re_startswith_ci(s.substr(p), "for ")) return true;
        if (py::re_startswith_ci(s.substr(p), "update for ")) return true;
    }
    return false;
}

bool is_risky(const std::u32string& text) {
    for (const char* w : {"visual c++", ".net", "redistributable", "runtime", "webview2", "windows", "driver", "nvidia",
                          "intel(r)", "amd ", "realtek", "chipset", "framework"})
        if (py::re_contains_ci(text, w)) return true;
    return false;
}

std::u32string fmt_date(const std::optional<Value>& raw) {
    const std::u32string s = strip(str_or_empty(raw));
    if (s.size() != 8 || !std::all_of(s.begin(), s.end(), [](char32_t c) { return py::digit_value(c) >= 0; })) return {};
    return s.substr(0, 4) + U"-" + s.substr(4, 2) + U"-" + s.substr(6, 2);
}

std::string j(const std::u32string& s) {
    return py::to_utf8(s);
}

}  // namespace

Json read_installed_programs() {
    struct View {
        HKEY hive;
        REGSAM view;
        const char* name;
        std::uint64_t hive_value;   // winreg's constant for it
    };
    const View views[] = {{HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, "HKLM", 18446744071562067970ull},
                          {HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, "HKLM", 18446744071562067970ull},
                          {HKEY_CURRENT_USER, KEY_WOW64_64KEY, "HKCU", 18446744071562067969ull},
                          {HKEY_CURRENT_USER, KEY_WOW64_32KEY, "HKCU", 18446744071562067969ull}};
    Json out = Json::array();
    std::set<std::tuple<std::u32string, std::u32string, std::u32string>> seen;
    for (const auto& v : views) {
        HKEY root = nullptr;
        if (::RegOpenKeyExW(v.hive, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | v.view, &root) !=
            ERROR_SUCCESS)
            continue;
        for (DWORD i = 0;; ++i) {
            wchar_t sub_buf[256];
            DWORD sub_len = 256;
            if (::RegEnumKeyExW(root, i, sub_buf, &sub_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            const std::wstring sub_w(sub_buf, sub_len);
            HKEY k = nullptr;
            if (::RegOpenKeyExW(root, sub_w.c_str(), 0, KEY_READ | v.view, &k) != ERROR_SUCCESS) continue;
            struct Close {
                HKEY k;
                ~Close() { ::RegCloseKey(k); }
            } close{k};
            const std::u32string name = strip(str_or_empty(query(k, L"DisplayName")));
            if (name.empty() || equals_one(query(k, L"SystemComponent")) || truthy(query(k, L"ParentKeyName"))) continue;
            const std::u32string rel = py::lower(str_or_empty(query(k, L"ReleaseType")));
            if (rel == U"update" || rel == U"hotfix" || rel == U"security update" || rel == U"service pack") continue;
            if (is_update_name(name)) continue;
            const std::u32string uninstall = strip(str_or_empty(query(k, L"UninstallString")));
            const std::u32string quiet = strip(str_or_empty(query(k, L"QuietUninstallString")));
            const std::u32string sub = u32(sub_w);
            std::optional<std::u32string> guid;
            if (guid_fullmatch(sub) && (equals_one(query(k, L"WindowsInstaller")) || py::lower(uninstall).find(U"msiexec") != std::u32string::npos)) {
                guid = sub;
            } else {
                guid = msiexec_guid(uninstall);
            }
            if (uninstall.empty() && quiet.empty() && !guid) continue;
            const std::u32string ver = strip(str_or_empty(query(k, L"DisplayVersion")));
            const std::u32string pub = strip(str_or_empty(query(k, L"Publisher")));
            if (!seen.insert({py::lower(name), ver, py::lower(pub)}).second) continue;
            const auto size = query(k, L"EstimatedSize");
            std::u32string site;
            for (const wchar_t* key : {L"URLUpdateInfo", L"URLInfoAbout", L"HelpLink"}) {
                const auto u = query(k, key);
                if (!truthy(u)) continue;
                const std::u32string t = strip(str_or_empty(u));
                const std::u32string tl = py::lower(t);
                if (tl.rfind(U"http://", 0) == 0 || tl.rfind(U"https://", 0) == 0) {
                    site = t;
                    break;
                }
            }
            Json e = Json::object();
            e["id"] = std::string(v.name) + "|" + std::to_string(v.view) + "|" + j(sub);
            e["name"] = j(name);
            e["version"] = j(ver);
            e["publisher"] = j(pub);
            e["date"] = j(fmt_date(query(k, L"InstallDate")));
            e["size_kb"] = (size && size->kind == Value::Kind::Int) ? Json(size->n) : Json(0);
            e["uninstall"] = j(uninstall);
            e["quiet"] = j(quiet);
            e["guid"] = guid ? Json(j(*guid)) : Json();
            e["no_remove"] = equals_one(query(k, L"NoRemove"));
            e["risky"] = is_risky(name + U" " + pub);
            e["hive"] = v.hive_value;
            e["view"] = static_cast<std::uint64_t>(v.view);
            e["subkey"] = j(sub);
            e["location"] = j(strip(str_or_empty(query(k, L"InstallLocation"))));
            e["site"] = j(site);
            e["icon"] = j(strip(str_or_empty(query(k, L"DisplayIcon"))));
            out.push_back(std::move(e));
        }
        ::RegCloseKey(root);
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        return py::lower(py::to_u32(a["name"].get<std::string>())) < py::lower(py::to_u32(b["name"].get<std::string>()));
    });
    return out;
}

}  // namespace orbit::programs
