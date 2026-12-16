#include "orbit/uninstall.h"

#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <thread>

#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Management.Deployment.h>

#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/process.h"
#include "orbit/programs.h"
#include "orbit/startup.h"
#include "orbit/tasks.h"
#include "orbit/winutil.h"

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shlwapi.lib")

namespace orbit::uninstall {
namespace {

using fs::utf8;
using fs::wide;

std::mutex g_lock;
std::optional<Options> g_opts;

const wchar_t* kUninstall = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";

std::string s8(const Json& e, const char* k) {
    return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : std::string();
}
std::wstring w(const Json& e, const char* k) { return wide(s8(e, k)); }

std::wstring strip(const std::wstring& s, const wchar_t* chars = L" \t\r\n\f\v") {
    size_t a = s.find_first_not_of(chars), b = s.find_last_not_of(chars);
    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
}

bool is_hklm(const Json& e) { return s8(e, "id").rfind("HKLM|", 0) == 0; }

// Opens a key the way the Python code does (a registry view), or the test copy under the prefix.
bool key_exists(bool hklm, const std::wstring& sub, REGSAM view) {
    const std::wstring& pre = options().reg_prefix;
    HKEY root = hklm ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring path = sub;
    if (!pre.empty()) {
        root = HKEY_CURRENT_USER;
        path = pre + (hklm ? L"\\HKLM\\" : L"\\") + sub;
        view = KEY_WOW64_64KEY;
    }
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ | view, &k) != ERROR_SUCCESS) return false;
    RegCloseKey(k);
    return true;
}

bool still_installed(const Json& e) {
    REGSAM view = static_cast<REGSAM>(e.value("view", std::uint64_t(KEY_WOW64_64KEY)));
    return key_exists(is_hklm(e), std::wstring(kUninstall) + L"\\" + w(e, "subkey"), view);
}

// ---- pdu_core's name rules ---------------------------------------------------------------------------

const std::set<std::wstring>& never_set() {
    static const std::set<std::wstring> s{
        L"windows", L"microsoft", L"common files", L"windowsapps", L"packages", L"temp", L"programs",
        L"microsoft shared", L"windows defender", L"windows nt", L"system32", L"installer", L"package cache",
        L"nvidia", L"nvidia corporation", L"intel", L"amd", L"realtek", L"google", L"mozilla", L"apple", L"adobe",
        L"oracle", L"java", L"python", L"steam", L"dotnet", L".net", L"reference assemblies", L"msbuild",
        L"internet explorer", L"windows kits", L"users", L"vstplugins", L"vst plugins", L"vst", L"vst2", L"vst3",
        L"vst3 presets", L"clap", L"aax", L"plug-ins", L"plugins", L"steinberg", L"presets", L"audio", L"fonts",
        L"documents", L"desktop", L"downloads", L"music", L"pictures", L"videos", L"saved games", L"onedrive",
        L"appdata", L"local", L"locallow", L"roaming", L"contacts", L"favorites", L"links", L"searches",
        L"3d objects", L"source", L"repos", L"projects", L"start menu", L"startup", L"my games", L"games", L"bin",
        L"lib", L"data", L"cache", L"update", L"updates", L"x64", L"x86"};
    return s;
}

const std::set<std::string>& filler() {
    static const std::set<std::string> s{"inc", "ltd", "llc", "corp", "corporation", "co", "company", "gmbh", "ag",
                                         "sa", "srl", "software", "technology", "technologies", "team", "vr", "the",
                                         "limited", "studio", "studios"};
    return s;
}

const char* const kTails[] = {"software", "application", "app", "desktop", "client", "service", "services",
                              "launcher", "suite", "standalone", "x64", "x86"};

std::vector<std::wstring> re_split(const std::wstring& s, const std::wregex& sep) {
    std::vector<std::wstring> out;
    std::wsregex_token_iterator it(s.begin(), s.end(), sep, -1), end;
    for (; it != end; ++it) out.push_back(*it);
    if (out.empty()) out.push_back(L"");
    return out;
}

std::set<std::string> pub_variants(const std::wstring& pub_in) {
    std::wstring pub = strip(pub_in);
    if (pub.empty()) return {};
    static const std::wregex sep(LR"([\s,&./-]+)");
    std::vector<std::string> words, core;
    for (auto& wd : re_split(pub, sep)) {
        std::string n = norm_name(wd);
        if (!n.empty()) words.push_back(n);
    }
    for (auto& wd : words)
        if (!filler().count(wd)) core.push_back(wd);
    std::set<std::string> out{norm_name(pub)};
    std::string joined;
    for (auto& c : core) joined += c;
    out.insert(joined);
    if (!core.empty()) out.insert(core[0]);
    std::set<std::string> keep;
    for (auto& v : out)
        if (v.size() >= 4) keep.insert(v);
    return keep;
}

std::pair<std::set<std::string>, std::set<std::string>> name_variants(const Json& e) {
    std::wstring name = w(e, "name");
    static const std::wregex strip_re(LR"(\(.*?\)|\bv?\d+(\.\d+)+\b|\bversion\b.*$)", std::regex::icase);
    std::wstring raw = std::regex_replace(name, strip_re, L" ");
    std::set<std::string> full{norm_name(name)};
    static const std::wregex wsep(LR"([\s:_]+)");
    std::vector<std::wstring> words;
    for (auto& wd : re_split(raw, wsep))
        if (!norm_name(wd).empty()) words.push_back(wd);
    static const std::wregex psep(LR"([\s,&./-]+)");
    std::set<std::string> pubw;
    for (auto& wd : re_split(w(e, "publisher"), psep)) {
        std::string n = norm_name(wd);
        if (!n.empty() && !filler().count(n)) pubw.insert(n);
    }
    size_t i = 0;
    while (words.size() >= 1 && i < words.size() - 1 && pubw.count(norm_name(words[i]))) ++i;
    std::wstring rest;
    for (size_t j = i; j < words.size(); ++j) rest += (j > i ? L" " : L"") + words[j];
    std::set<std::string> shrt{norm_name(rest)};
    for (auto* group : {&full, &shrt}) {
        std::vector<std::string> snap(group->begin(), group->end());
        for (auto& v : snap)
            for (const char* tail : kTails) {
                std::string t(tail);
                if (v.size() >= t.size() && v.compare(v.size() - t.size(), t.size(), t) == 0 && v.size() - t.size() >= 4)
                    group->insert(v.substr(0, v.size() - t.size()));
            }
    }
    std::set<std::string> f2, s2;
    for (auto& v : full)
        if (v.size() >= 4) f2.insert(v);
    for (auto& v : shrt)
        if (v.size() >= 4) s2.insert(v);
    for (auto& v : f2) s2.insert(v);
    return {f2, s2};
}

bool shares(const std::set<std::string>& a, const std::set<std::string>& b) {
    for (auto& x : a)
        if (b.count(x)) return true;
    return false;
}

std::int64_t folder_size(const std::wstring& path, size_t limit = 20000) {
    std::int64_t total = 0;
    size_t n = 0;
    std::vector<std::wstring> stack{path};
    while (!stack.empty()) {
        std::wstring dir = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring nm = fd.cFileName;
            if (nm == L"." || nm == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) stack.push_back(dir + L"\\" + nm);
            } else {
                total += (static_cast<std::int64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                if (++n >= limit) {
                    FindClose(h);
                    return total;
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return total;
}

bool shortcut_points_into(const std::wstring& lnk, const std::wstring& folder) {
    std::ifstream f(std::filesystem::path(lnk), std::ios::binary);
    if (!f) return false;
    std::string raw(64 * 1024, '\0');
    f.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    raw.resize(static_cast<size_t>(f.gcount()));
    std::wstring want = folder;
    while (!want.empty() && (want.back() == L'\\' || want.back() == L'/')) want.pop_back();
    want = fs::normcase(want) + L"\\";
    std::wstring latin;
    for (unsigned char c : raw) latin += static_cast<wchar_t>(c);
    if (fs::py_lower(latin).find(want) != std::wstring::npos) return true;
    std::wstring u16(reinterpret_cast<const wchar_t*>(raw.data()), raw.size() / 2);
    return fs::py_lower(u16).find(want) != std::wstring::npos;
}

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return fs::dirname(buf);
}

// ---- Store apps ---------------------------------------------------------------------------------------

void read_store(Json& out) {
    namespace wmd = winrt::Windows::Management::Deployment;
    namespace wam = winrt::Windows::ApplicationModel;
    win::com_thread();
    wmd::PackageManager pm;
    for (auto const& pkg : pm.FindPackagesForUser(L"")) {
        try {
            if (pkg.IsFramework() || pkg.IsResourcePackage() || pkg.IsBundle()) continue;
            if (pkg.SignatureKind() == wam::PackageSignatureKind::System) continue;
            // parts of Windows that are packaged like apps: removing them breaks the Store or winget
            static const wchar_t* const keep[] = {L"Microsoft.WindowsStore", L"Microsoft.DesktopAppInstaller",
                                                  L"Microsoft.StorePurchaseApp", L"Microsoft.GamingServices",
                                                  L"Microsoft.MicrosoftEdge", L"Microsoft.MicrosoftEdge.Stable",
                                                  L"Microsoft.Services.Store.Engagement", L"Microsoft.SecHealthUI"};
            std::wstring pname{pkg.Id().Name()};
            if (std::any_of(std::begin(keep), std::end(keep), [&](const wchar_t* k) { return _wcsicmp(k, pname.c_str()) == 0; }))
                continue;
            // only what Windows lists as an app (no shell extensions or background helpers), but
            // media codecs and other extensions, which Settings lists too, stay
            bool listed = false;
            try {
                listed = pkg.GetAppListEntries().Size() > 0;
            } catch (...) {
            }
            if (!listed && pname.find(L"Extension") == std::wstring::npos) continue;
            std::wstring shown;
            try {
                shown = pkg.DisplayName();
            } catch (...) {
            }
            if (shown.empty() || shown.rfind(L"ms-resource:", 0) == 0) continue;
            auto id = pkg.Id();
            auto v = id.Version();
            Json e = Json::object();
            e["id"] = "msix|" + utf8(std::wstring(id.FullName()));
            e["name"] = utf8(shown);
            e["version"] = std::to_string(v.Major) + "." + std::to_string(v.Minor) + "." + std::to_string(v.Build) + "." +
                           std::to_string(v.Revision);
            std::wstring pub;
            try {
                pub = pkg.PublisherDisplayName();
            } catch (...) {
            }
            e["publisher"] = utf8(pub);
            std::string date;
            try {
                auto t = winrt::clock::to_file_time(pkg.InstalledDate());
                FILETIME ft{static_cast<DWORD>(t.value & 0xFFFFFFFF), static_cast<DWORD>(t.value >> 32)}, lt;
                SYSTEMTIME st;
                if (FileTimeToLocalFileTime(&ft, &lt) && FileTimeToSystemTime(&lt, &st)) {
                    char buf[16];
                    snprintf(buf, sizeof buf, "%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
                    date = buf;
                }
            } catch (...) {
            }
            e["date"] = date;
            e["size_kb"] = 0;
            e["uninstall"] = "";
            e["quiet"] = "";
            e["guid"] = nullptr;
            e["no_remove"] = false;
            static const std::wregex risky_re(
                LR"(visual c\+\+|\.net|redistributable|runtime|webview2|windows|driver|nvidia|intel\(r\)|amd |realtek|chipset|framework)",
                std::regex::icase);
            e["risky"] = std::regex_search(shown + L" " + pub, risky_re);
            std::wstring loc;
            try {
                loc = pkg.InstalledPath();
            } catch (...) {
            }
            e["location"] = utf8(loc);
            e["site"] = "";
            std::wstring logo;
            try {
                if (auto u = pkg.Logo()) {   // file:///C:/Program%20Files/WindowsApps/...
                    wchar_t path[MAX_PATH * 2]{};
                    DWORD n = static_cast<DWORD>(std::size(path));
                    if (SUCCEEDED(PathCreateFromUrlW(u.AbsoluteUri().c_str(), path, &n, 0))) logo = path;
                }
            } catch (...) {
            }
            e["icon"] = utf8(logo);
            e["kind"] = "store";
            e["package"] = utf8(std::wstring(id.FullName()));
            e["family"] = utf8(std::wstring(id.FamilyName()));
            out.push_back(std::move(e));
        } catch (...) {
        }
    }
}

// ---- icons ----------------------------------------------------------------------------------------------

std::optional<std::pair<std::wstring, int>> parse_icon_ref(const std::wstring& ref) {
    std::wstring s = strip(fs::expandvars(strip(ref)));
    if (s.empty()) return std::nullopt;
    int idx = 0;
    static const std::wregex re(LR"(^(.*?),\s*(-?\d+)\s*$)");
    std::wsmatch m;
    if (std::regex_match(s, m, re)) {
        const std::wstring head = m[1].str(), num = m[2].str();   // (copied before s changes)
        const std::wstring hs = strip(head);
        if (hs.empty() || hs.back() != L':') {
            s = head;
            try {
                idx = std::stoi(num);
            } catch (const std::exception&) {
                idx = 0;   // out of range
            }
        }
    }
    s = strip(strip(strip(s), L"\""));
    std::wstring ext = fs::py_lower(fs::splitext(s).second);
    if (s.empty() || !fs::isfile(s) || (ext != L".exe" && ext != L".ico" && ext != L".dll")) return std::nullopt;
    return std::pair<std::wstring, int>{s, idx};
}

std::set<std::string> name_tokens(const std::wstring& s) {
    static const std::set<std::string> noise{"the", "x64", "x86", "64", "32", "bit", "version", "edition", "for",
                                             "and", "inc", "ltd", "llc", "corporation", "corp", "software", "audio",
                                             "app", "windows", "win", "pc", "pro", "v", "de", "by"};
    std::set<std::string> out;
    std::string low = utf8(fs::py_lower(s)), cur;
    auto flush = [&] {
        if (!cur.empty() && !noise.count(cur) && cur.find_first_not_of("0123456789") != std::string::npos) out.insert(cur);
        cur.clear();
    };
    for (char c : low) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            cur += c;
        else
            flush();
    }
    flush();
    return out;
}

std::wstring msi_product_icon(const std::wstring& guid) {
    std::wstring g;
    for (wchar_t c : guid)
        if (c != L'{' && c != L'}' && c != L'-') g += c;
    if (g.size() != 32) return {};
    auto rev = [&](size_t a, size_t n) { return std::wstring(g.rbegin() + static_cast<long>(g.size() - a - n), g.rbegin() + static_cast<long>(g.size() - a)); };
    std::wstring packed = rev(0, 8) + rev(8, 4) + rev(12, 4);
    for (size_t i = 16; i < 32; i += 2) {
        packed += g[i + 1];
        packed += g[i];
    }
    for (auto& c : packed) c = static_cast<wchar_t>(std::towupper(c));
    for (auto [hive, path] : {std::pair<const wchar_t*, std::wstring>{L"HKLM", L"SOFTWARE\\Classes\\Installer\\Products\\" + packed},
                              {L"HKCU", L"Software\\Microsoft\\Installer\\Products\\" + packed}}) {
        if (auto v = win::reg_get(hive, path, L"ProductIcon", L"")) {
            std::wstring s = win::reg_string(*v);
            if (!s.empty()) return s;
        }
    }
    return {};
}

std::wstring main_exe(const std::wstring& folder, const std::wstring& name, const std::wstring& publisher) {
    if (folder.empty() || !fs::isdir(folder)) return {};
    auto want = name_tokens(name);
    for (auto& t : name_tokens(publisher)) want.erase(t);
    if (want.empty()) want = name_tokens(name);
    static const std::wregex skip(
        LR"(unins|uninst|setup|install|update|updater|crash|report|helper|redist|vc_?redist|dxsetup|elevat|service|svc|agent|cleanup|repair|register|activat|regsvr|notif|squirrel|7z|unzip)",
        std::regex::icase);
    std::vector<std::wstring> found, dirs{folder};
    try {
        for (auto& d : fs::scandir(folder)) {
            if (!d.is_dir() && fs::py_lower(d.name).size() > 4 && fs::py_lower(fs::splitext(d.name).second) == L".exe")
                found.push_back(d.path);
            else if (d.is_dir() && dirs.size() < 12)
                dirs.push_back(d.path);
        }
        for (size_t i = 1; i < dirs.size(); ++i) {
            for (auto& d : fs::scandir(dirs[i]))
                if (!d.is_dir() && fs::py_lower(fs::splitext(d.name).second) == L".exe") found.push_back(d.path);
            if (found.size() > 200) break;
        }
    } catch (const std::exception&) {
    }
    std::wstring best;
    double best_score = 0;
    std::wstring top = folder;
    while (!top.empty() && (top.back() == L'\\' || top.back() == L'/')) top.pop_back();
    for (auto& p : found) {
        std::wstring stem = fs::splitext(fs::basename(p)).first;
        if (std::regex_search(stem, skip)) continue;
        auto toks = name_tokens(stem);
        if (toks.empty()) toks.insert(utf8(fs::py_lower(stem)));
        double score = 0;
        for (auto& t : toks) score += want.count(t) ? 1 : 0;
        std::string ls = utf8(fs::py_lower(stem));
        for (auto& t : want)
            if (ls.find(t) != std::string::npos) {
                score += 0.5;
                break;
            }
        if (fs::dirname(p) == top) score += 0.1;
        if (score > best_score) {
            best = p;
            best_score = score;
        }
    }
    return best_score >= 1.0 ? best : std::wstring();
}

std::wstring uninstaller_exe(const std::wstring& cmd) {
    std::wstring s = strip(fs::expandvars(strip(cmd)));
    static const std::wregex q(LR"(^"([^"]+)\")");
    static const std::wregex e(LR"(^(.+?\.exe)\b)", std::regex::icase);
    std::wsmatch m;
    std::wstring p;
    if (std::regex_search(s, m, q) || std::regex_search(s, m, e)) p = m[1].str();
    std::wstring lp = fs::py_lower(p);
    if (p.empty() || lp.find(L"msiexec") != std::wstring::npos || lp.find(L"rundll32") != std::wstring::npos ||
        !fs::isfile(p))
        return {};
    return p;
}

}  // namespace

// ---- options ---------------------------------------------------------------------------------------------

const Options& options() {
    std::lock_guard lock(g_lock);
    if (!g_opts) g_opts = Options{};
    return *g_opts;
}
void set_options(const Options& o) {
    std::lock_guard lock(g_lock);
    g_opts = o;
}
void reset_options() {
    std::lock_guard lock(g_lock);
    g_opts.reset();
}

std::string norm_name(const std::wstring& s) {
    static const std::wregex re(LR"(\(.*?\)|\bv?\d+(\.\d+)+\b|\b(x64|x86|64-bit|32-bit|version)\b)");
    std::wstring t = std::regex_replace(fs::py_lower(s), re, L" ");
    std::string out;
    for (wchar_t c : t)
        if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) out += static_cast<char>(c);
    return out;
}

bool never_offered(const std::wstring& name) {
    static const std::set<std::string> normed = [] {
        std::set<std::string> s;
        for (auto& n : never_set()) {
            std::string v = norm_name(n);
            if (!v.empty()) s.insert(v);
        }
        return s;
    }();
    if (never_set().count(fs::py_lower(name))) return true;
    size_t a = name.find_first_not_of(L'.');
    return normed.count(norm_name(a == std::wstring::npos ? L"" : name.substr(a))) > 0;
}

// ---- programs ----------------------------------------------------------------------------------------------

Json read_programs() {
    Json out = programs::read_installed_programs();
    for (auto& e : out) e["kind"] = "win32";
    if (options().store) {
        try {
            read_store(out);
        } catch (...) {
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        return fs::py_less(fs::py_lower(w(a, "name")), fs::py_lower(w(b, "name")));
    });
    return out;
}

void measure_sizes(Json& progs, const std::atomic<bool>* cancel, const std::function<void(size_t, size_t)>& progress) {
    // each folder once (several programs can share one), a few at a time
    // a folder several programs point at (a shared root) says nothing about any one of them
    std::map<std::wstring, int> users;
    for (auto& e : progs) {
        std::wstring loc = strip(strip(w(e, "location")), L"\"");
        if (loc.size() > 3) ++users[fs::normcase(loc)];
    }
    std::vector<std::wstring> folders;
    std::map<std::wstring, size_t> index;
    for (auto& e : progs) {
        std::wstring loc = strip(strip(w(e, "location")), L"\"");
        if (loc.size() <= 3 || users[fs::normcase(loc)] > 1 || !fs::isdir(loc)) continue;
        std::wstring key = fs::normcase(loc);
        if (index.try_emplace(key, folders.size()).second) folders.push_back(loc);
    }
    std::vector<std::int64_t> sizes(folders.size(), -1);
    std::atomic<size_t> next{0}, done{0};
    auto work = [&] {
        for (size_t i; (i = next++) < folders.size();) {
            if (cancel && cancel->load()) return;
            sizes[i] = folder_size(folders[i], 200000);
            ++done;
        }
    };
    std::vector<std::thread> pool;
    for (size_t i = 0; i < (std::min)(folders.size(), size_t(4)); ++i) pool.emplace_back(work);
    while (done.load() < folders.size() && !(cancel && cancel->load())) {
        if (progress) progress(done.load(), folders.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    for (auto& t : pool) t.join();
    for (auto& e : progs) {
        std::wstring loc = strip(strip(w(e, "location")), L"\"");
        auto it = index.find(fs::normcase(loc));
        if (loc.size() <= 3 || it == index.end() || sizes[it->second] <= 0) continue;
        std::int64_t kb = sizes[it->second] / 1024;
        e["size_measured"] = kb;
        if (kb > 0) e["size_kb"] = kb;
    }
}

Json icon_source(const Json& e) {
    if (s8(e, "kind") == "store") {
        std::wstring logo = w(e, "icon");
        if (logo.empty()) return nullptr;
        // the logo file named in the manifest comes in scale variants (Logo.scale-200.png)
        if (fs::isfile(logo)) return {{"path", utf8(logo)}, {"index", 0}, {"kind", "logo"}};
        auto [stem, ext] = fs::splitext(logo);
        for (const wchar_t* sc : {L".scale-200", L".scale-150", L".scale-125", L".scale-100", L".targetsize-48",
                                  L".targetsize-256", L".scale-400"}) {
            std::wstring p = stem + sc + ext;
            if (fs::isfile(p)) return {{"path", utf8(p)}, {"index", 0}, {"kind", "logo"}};
        }
        return nullptr;
    }
    std::set<std::wstring> tried;
    auto grab = [&](const std::wstring& ref, const char* kind) -> Json {
        auto p = parse_icon_ref(ref);
        if (!p || tried.count(fs::normcase(p->first) + L"," + std::to_wstring(p->second))) return nullptr;
        tried.insert(fs::normcase(p->first) + L"," + std::to_wstring(p->second));
        return {{"path", utf8(p->first)}, {"index", p->second}, {"kind", kind}};
    };
    Json got = grab(w(e, "icon"), "own");
    if (got.is_null() && e.contains("guid") && e["guid"].is_string()) got = grab(msi_product_icon(w(e, "guid")), "own");
    if (got.is_null()) {
        std::wstring loc = w(e, "location");
        if (loc.empty()) {
            std::wstring u = uninstaller_exe(w(e, "uninstall"));
            std::wstring d = fs::py_lower(fs::dirname(u));
            bool bad = d.size() >= 8 && (d.compare(d.size() - 8, 8, L"\\windows") == 0 ||
                                         (d.size() >= 11 && d.compare(d.size() - 11, 11, L"programdata") == 0));
            loc = !u.empty() && !bad ? fs::dirname(u) : L"";
        }
        got = grab(main_exe(loc, w(e, "name"), w(e, "publisher")), "own");
    }
    if (got.is_null()) got = grab(uninstaller_exe(w(e, "uninstall")), "uninst");
    return got;
}

// ---- uninstalling ---------------------------------------------------------------------------------------------

std::wstring uninstall_command(const Json& e) {
    if (e.contains("guid") && e["guid"].is_string() && !s8(e, "guid").empty())
        return L"msiexec.exe /x " + w(e, "guid") + L" /qb /norestart";
    std::wstring q = w(e, "quiet");
    return q.empty() ? w(e, "uninstall") : q;
}

Json run_uninstall(const Json& e) {
    if (s8(e, "kind") == "store") {
        namespace wmd = winrt::Windows::Management::Deployment;
        win::com_thread();
        try {
            wmd::PackageManager pm;
            auto r = pm.RemovePackageAsync(winrt::to_hstring(s8(e, "package"))).get();
            if (SUCCEEDED(r.ExtendedErrorCode()))
                return {{"status", "removed"}, {"detail", ""}};
            std::string why = winrt::to_string(r.ErrorText());
            return {{"status", "failed"}, {"detail", why.empty() ? std::string("Windows couldn't remove it") : why}};
        } catch (const winrt::hresult_error& ex) {
            return {{"status", "failed"}, {"detail", winrt::to_string(ex.message())}};
        }
    }
    std::wstring cmd = uninstall_command(e);
    if (strip(cmd).empty()) return {{"status", "failed"}, {"detail", "it has no uninstaller"}};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    // helpers that ask to leave the job may (else their CreateProcess would fail); they're then
    // followed through the registry like before
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring line = cmd;
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                        nullptr, nullptr, &si, &pi)) {
        DWORD err = GetLastError();
        if (job) CloseHandle(job);
        if (err == ERROR_ELEVATION_REQUIRED) return {{"status", "failed"}, {"detail", "it needs administrator rights"}};
        return {{"status", "failed"}, {"detail", "its uninstaller couldn't be started (error " + std::to_string(err) + ")"}};
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    const auto start = std::chrono::steady_clock::now();
    const auto limit = std::chrono::minutes(30);
    DWORD rc = 0;
    if (WaitForSingleObject(pi.hProcess, static_cast<DWORD>(std::chrono::milliseconds(limit).count())) != WAIT_OBJECT_0) {
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        return {{"status", "failed"}, {"detail", "timed out after 30 minutes (the uninstaller may still be open)"}};
    }
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    // every helper it started (in the job) has to finish too
    while (job && std::chrono::steady_clock::now() - start < limit) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acc{};
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &acc, sizeof acc, nullptr) ||
            acc.ActiveProcesses == 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (job) CloseHandle(job);
    for (int i = 0; i < 30 && still_installed(e); ++i) std::this_thread::sleep_for(std::chrono::seconds(1));
    if (!still_installed(e)) return {{"status", "removed"}, {"detail", rc == 3010 || rc == 1641 ? "restart needed" : ""}};
    if (rc == 1602 || rc == 1223) return {{"status", "cancelled"}, {"detail", "cancelled in the uninstaller"}};
    char buf[96];
    snprintf(buf, sizeof buf, "still installed after the uninstaller finished (exit code %#x)", rc);
    return {{"status", "failed"}, {"detail", buf}};
}

// ---- leftovers --------------------------------------------------------------------------------------------------

Json find_leftovers(const Json& removed, const Json& installed) {
    const Options& opt = options();
    std::vector<std::wstring> keep_locs;
    std::set<std::string> keep_pubs, keep_names;
    for (auto& e : installed) {
        if (!s8(e, "location").empty()) keep_locs.push_back(fs::normcase(fs::abspath(w(e, "location"))));
        for (auto& v : pub_variants(w(e, "publisher"))) keep_pubs.insert(v);
        keep_names.insert(norm_name(w(e, "name")));
    }
    const std::wstring app_dir = fs::normcase(opt.app_dir.empty() ? exe_dir() : opt.app_dir);
    std::wstring home = fs::env_or(L"USERPROFILE");
    if (home.empty()) home = fs::expanduser(L"~");
    const std::wstring docs = fs::join(home, L"Documents");
    std::vector<std::wstring> personal;
    for (auto& d : {docs, fs::join(home, L"Saved Games"), fs::join(docs, L"My Games")})
        if (fs::isdir(d)) personal.push_back(d);
    std::vector<std::wstring> roots;
    for (const wchar_t* v : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432", L"ProgramData", L"LOCALAPPDATA", L"APPDATA"})
        roots.push_back(fs::env_or(v));
    roots.push_back(fs::join({home, L"AppData", L"LocalLow"}));
    {
        std::vector<std::wstring> uniq;
        for (auto& r : roots)
            if (!r.empty() && std::find(uniq.begin(), uniq.end(), r) == uniq.end() && fs::isdir(r)) uniq.push_back(r);
        roots = uniq;
    }
    std::set<std::wstring> protect;
    auto prot = [&](const std::wstring& p) {
        if (!p.empty()) protect.insert(fs::normcase(fs::abspath(p)));
    };
    for (auto& p : roots) prot(p);
    for (auto& p : personal) prot(p);
    prot(fs::env_or(L"SystemRoot", L"C:\\Windows"));
    prot(home);
    prot(fs::expanduser(L"~"));
    prot(fs::join(home, L"Desktop"));
    prot(fs::join(home, L"AppData"));
    std::vector<std::wstring> menus, desktops;
    for (const wchar_t* v : {L"APPDATA", L"ProgramData"})
        menus.push_back(fs::join({fs::env_or(v), L"Microsoft", L"Windows", L"Start Menu", L"Programs"}));
    std::wstring onedrive = fs::env_or(L"OneDrive");
    desktops = {fs::join(home, L"Desktop"), fs::join(fs::env_or(L"PUBLIC", L"C:\\Users\\Public"), L"Desktop"),
                fs::join(onedrive.empty() ? fs::join(home, L"OneDrive") : onedrive, L"Desktop")};
    for (auto& p : menus) prot(p);
    for (auto& p : desktops) prot(p);

    Json out = Json::array();
    std::set<std::wstring> seen;
    std::map<std::wstring, std::vector<std::wstring>> listing;
    auto kids = [&](const std::wstring& d) -> const std::vector<std::wstring>& {
        auto it = listing.find(d);
        if (it == listing.end()) {
            std::vector<std::wstring> names;
            try {
                names = fs::listdir(d);
            } catch (const std::exception&) {
            }
            it = listing.emplace(d, std::move(names)).first;
        }
        return it->second;
    };
    const std::wstring sep = L"\\";
    auto starts = [](const std::wstring& s, const std::wstring& p) { return s.compare(0, p.size(), p) == 0; };
    auto safe = [&](const std::wstring& path, bool folder) {
        std::wstring p = fs::normcase(fs::abspath(path));
        if (seen.count(p) || protect.count(p) || p.size() <= 3) return false;
        if (!(folder ? fs::isdir(path) : fs::isfile(path))) return false;
        if (folder && never_offered(fs::basename(p))) return false;
        if (p == app_dir || starts(app_dir, p + sep)) return false;
        for (auto& loc : keep_locs)
            if (loc == p || starts(loc, p + sep) || starts(p, loc + sep)) return false;
        return true;
    };
    auto add = [&](const std::wstring& path, const std::string& why, const char* kind = "folder", bool tick = true) {
        bool folder = std::string(kind) == "folder";
        if (!safe(path, folder)) return;
        seen.insert(fs::normcase(fs::abspath(path)));
        std::int64_t size = 0;
        if (folder) {
            size = folder_size(path);
        } else {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa))
                size = (static_cast<std::int64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        }
        out.push_back({{"kind", kind}, {"path", utf8(path)}, {"why", why}, {"size", size}, {"tick", tick}});
    };
    auto in = [](const std::set<std::string>& s, const std::string& v) { return s.count(v) > 0; };
    std::vector<std::wstring> trusted_locs;   // install folders named after a removed program

    for (auto& e : removed) {
        if (s8(e, "kind") == "store") continue;   // Windows removes a Store app's files itself
        auto [full, shrt] = name_variants(e);
        auto pubs = pub_variants(w(e, "publisher"));
        const std::string name = s8(e, "name");
        if (full.empty() || shares(full, keep_names)) continue;
        std::wstring loc = strip(w(e, "location"));
        loc = strip(loc, L"\"");
        while (!loc.empty() && (loc.back() == L'\\' || loc.back() == L'/')) loc.pop_back();
        if (!loc.empty() && in(shrt, norm_name(fs::basename(loc)))) {
            add(loc, name + "'s install folder");
            trusted_locs.push_back(loc);
        } else {
            loc.clear();
        }
        std::vector<std::wstring> all_roots = roots;
        all_roots.insert(all_roots.end(), personal.begin(), personal.end());
        for (auto& root : all_roots) {
            bool mine = std::find(personal.begin(), personal.end(), root) != personal.end();
            std::string why = mine ? name + "'s files in your " + utf8(fs::basename(root)) + " (may hold saves or projects)"
                                   : "Named after " + name;
            for (auto& d : kids(root)) {
                size_t a = d.find_first_not_of(L'.');
                std::string nd = norm_name(a == std::wstring::npos ? L"" : d.substr(a));
                std::wstring fp = fs::join(root, d);
                if (in(full, nd)) {
                    add(fp, why, "folder", !mine);
                } else if (in(pubs, nd) && fs::isdir(fp)) {
                    const auto subs = kids(fp);
                    for (auto& s : subs)
                        if (in(shrt, norm_name(s))) add(fs::join(fp, s), why, "folder", !mine);
                    bool only = !subs.empty();
                    for (auto& s : subs) only = only && in(shrt, norm_name(s));
                    if (!mine && !shares(pubs, keep_pubs) && only)
                        add(fp, s8(e, "publisher") + "'s folder (only held " + name + ")");
                }
            }
        }
        for (auto& d : kids(home))
            if (!d.empty() && d[0] == L'.' && in(full, norm_name(d))) add(fs::join(home, d), "Named after " + name);
        for (auto& menu : menus) {
            for (auto& d : kids(menu)) {
                std::wstring p = fs::join(menu, d), stem = fs::splitext(d).first;
                if (fs::isdir(p)) {
                    bool hit = in(full, norm_name(stem));
                    if (!hit && in(pubs, norm_name(stem)) && !shares(pubs, keep_pubs)) {
                        const auto subs = kids(p);
                        bool only = !subs.empty();
                        for (auto& s : subs) only = only && in(shrt, norm_name(fs::splitext(s).first));
                        hit = only;
                    }
                    if (hit) add(p, name + "'s Start menu folder");
                } else if (fs::py_lower(d).size() >= 4 && fs::py_lower(d).compare(fs::py_lower(d).size() - 4, 4, L".lnk") == 0 &&
                           (in(full, norm_name(stem)) || (!loc.empty() && shortcut_points_into(p, loc)))) {
                    add(p, name + "'s Start menu shortcut", "file");
                }
            }
        }
        for (auto& desk : desktops) {
            for (auto& d : kids(desk)) {
                std::wstring p = fs::join(desk, d);
                std::wstring ld = fs::py_lower(d);
                if (ld.size() >= 4 && ld.compare(ld.size() - 4, 4, L".lnk") == 0 &&
                    (in(full, norm_name(fs::splitext(d).first)) || (!loc.empty() && shortcut_points_into(p, loc))))
                    add(p, name + "'s desktop shortcut", "file");
            }
        }
        // registry: Software\Publisher\Program, and the uninstall entry if it was left behind
        std::vector<std::wstring> pkeys;
        for (auto& k : {strip(w(e, "publisher")), w(e, "name").substr(0, w(e, "name").find(L' '))})
            if (!k.empty() && std::find(pkeys.begin(), pkeys.end(), k) == pkeys.end()) pkeys.push_back(k);
        static const std::wregex bare_re(LR"(\s*\(.*?\)|\s+v?\d+(\.\d+)+.*$)");
        std::wstring bare = strip(std::regex_replace(w(e, "name"), bare_re, L""));
        for (bool hklm : {false, true}) {
            for (const wchar_t* base : {L"Software", L"Software\\WOW6432Node"}) {
                for (auto& pkey : pkeys) {
                    if (never_offered(pkey) || in(keep_names, norm_name(pkey))) continue;
                    std::vector<std::wstring> subs{std::wstring(base) + L"\\" + pkey + L"\\" + w(e, "name")};
                    std::wstring sb = std::wstring(base) + L"\\" + pkey + L"\\" + bare;
                    if (sb != subs[0]) subs.push_back(sb);
                    for (auto& sub : subs) {
                        if (!key_exists(hklm, sub, KEY_WOW64_64KEY)) continue;
                        std::wstring path = std::wstring(hklm ? L"HKLM" : L"HKCU") + L"\\" + sub;
                        if (seen.insert(fs::py_lower(path)).second)
                            out.push_back({{"kind", "registry"}, {"path", utf8(path)}, {"why", "Settings of " + name},
                                           {"size", 0}, {"tick", true}});
                    }
                }
            }
        }
        if (!s8(e, "subkey").empty() && still_installed(e)) {
            std::wstring key = kUninstall;
            if (e.value("view", std::uint64_t(0)) == KEY_WOW64_32KEY && is_hklm(e))
                key = L"SOFTWARE\\WOW6432Node\\" + key.substr(9);   // as reg.exe sees it
            out.push_back({{"kind", "registry"},
                           {"path", utf8(std::wstring(is_hklm(e) ? L"HKLM" : L"HKCU") + L"\\" + key + L"\\" + w(e, "subkey"))},
                           {"why", name + " is still listed as installed"},
                           {"size", 0},
                           {"tick", true}});
        }
    }
    // a folder or file inside another offered folder goes with it: list only the outer one
    std::vector<std::wstring> folders;
    for (auto& it : out)
        if (s8(it, "kind") == "folder") folders.push_back(fs::normcase(fs::abspath(w(it, "path"))));
    Json kept = Json::array();
    for (auto& it : out) {
        bool inner = false;
        if (s8(it, "kind") != "registry") {
            std::wstring p = fs::normcase(fs::abspath(w(it, "path")));
            for (auto& f : folders) inner = inner || starts(p, f + sep);
        }
        if (!inner) kept.push_back(it);
    }

    // new: services and scheduled tasks that ran a program from a removed program's folder
    if (opt.services_tasks && !removed.empty()) {
        std::vector<std::wstring> gone = folders;
        for (auto& l : trusted_locs) gone.push_back(fs::normcase(fs::abspath(l)));
        auto inside = [&](const std::wstring& exe) {
            if (exe.empty()) return false;
            std::wstring p = fs::normcase(fs::abspath(exe));
            for (auto& f : gone)
                if (starts(p, f + sep)) return true;
            return false;
        };
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE);
        if (scm) {
            DWORD need = 0, count = 0, resume = 0;
            EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, nullptr, 0, &need, &count,
                                  &resume, nullptr);
            std::vector<BYTE> buf(need + 4096);
            resume = 0;
            if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buf.data(),
                                      static_cast<DWORD>(buf.size()), &need, &count, &resume, nullptr)) {
                auto* svcs = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
                for (DWORD i = 0; i < count; ++i) {
                    SC_HANDLE s = OpenServiceW(scm, svcs[i].lpServiceName, SERVICE_QUERY_CONFIG);
                    if (!s) continue;
                    DWORD n2 = 0;
                    QueryServiceConfigW(s, nullptr, 0, &n2);
                    std::vector<BYTE> cb(n2 + 16);
                    if (n2 && QueryServiceConfigW(s, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data()), n2, &n2)) {
                        auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data());
                        std::wstring exe = startup::startup_target(cfg->lpBinaryPathName ? cfg->lpBinaryPathName : L"");
                        if (inside(exe))
                            kept.push_back({{"kind", "service"},
                                            {"path", utf8(svcs[i].lpServiceName)},
                                            {"why", "A service (" + utf8(svcs[i].lpDisplayName) + ") that ran " + utf8(exe)},
                                            {"size", 0},
                                            {"tick", false}});
                    }
                    CloseServiceHandle(s);
                }
            }
            CloseServiceHandle(scm);
        }
        for (auto& t : tasks::exec_tasks()) {
            std::wstring exe = startup::startup_target(L"\"" + strip(t.exe, L" \"") + L"\"");
            if (inside(exe))
                kept.push_back({{"kind", "task"},
                                {"path", utf8(t.path)},
                                {"why", "A scheduled task that ran " + utf8(exe)},
                                {"size", 0},
                                {"tick", false}});
        }
    }
    return kept;
}

Json remove_leftover(const Json& it) {
    const std::string kind = s8(it, "kind");
    const std::wstring path = w(it, "path");
    if (kind == "folder" || kind == "file") {
        cleaner::recycle(path);
        return {{"type", "recycle"}, {"path", utf8(path)}};
    }
    auto export_key = [&](const std::wstring& key) {
        // test keys live under the prefix
        std::wstring mapped = key;
        const std::wstring& pre = options().reg_prefix;
        if (!pre.empty()) {
            bool hklm = key.rfind(L"HKLM\\", 0) == 0;
            mapped = L"HKCU\\" + pre + (hklm ? L"\\HKLM\\" : L"\\") + key.substr(5);
        }
        std::wstring file = win::backup_file(mapped, L".reg");
        auto r = run_cmd({"reg", "export", utf8(mapped), utf8(file), "/y"}, std::chrono::seconds(60));
        if (r.exit_code != 0 || !fs::isfile(file))
            throw std::runtime_error("couldn't back the key up first, so it was left alone: " +
                                     (r.err.empty() ? r.out : r.err).substr(0, 200));
        return std::pair{mapped, file};
    };
    if (kind == "registry") {
        auto [mapped, file] = export_key(path);
        auto r = run_cmd({"reg", "delete", utf8(mapped), "/f"}, std::chrono::seconds(60));
        if (r.exit_code != 0) {
            std::string why = r.err.empty() ? r.out : r.err;
            if (why.find("denied") != std::string::npos) throw std::runtime_error("admin");
            throw std::runtime_error(why.substr(0, 200).empty() ? "Windows refused" : why.substr(0, 200));
        }
        return {{"type", "reg"}, {"file", utf8(file)}};
    }
    if (kind == "service") {
        auto [mapped, file] = export_key(L"HKLM\\SYSTEM\\CurrentControlSet\\Services\\" + path);
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        SC_HANDLE s = scm ? OpenServiceW(scm, path.c_str(), DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS) : nullptr;
        DWORD err = s ? 0 : GetLastError();
        if (s) {
            SERVICE_STATUS st{};
            ControlService(s, SERVICE_CONTROL_STOP, &st);
            if (!DeleteService(s)) err = GetLastError();
            CloseServiceHandle(s);
        }
        if (scm) CloseServiceHandle(scm);
        if (err == ERROR_ACCESS_DENIED) throw std::runtime_error("admin");
        if (err) throw std::runtime_error("Windows refused (error " + std::to_string(err) + ")");
        return {{"type", "reg"}, {"file", utf8(file)}};
    }
    if (kind == "task") {
        std::wstring xml = tasks::task_xml(path);
        if (xml.empty()) throw std::runtime_error("couldn't read the task to back it up, so it was left alone");
        std::wstring file = win::backup_file(L"task_" + path, L".xml");
        {
            std::ofstream f(std::filesystem::path(file), std::ios::binary);
            f.write("\xFF\xFE", 2);
            f.write(reinterpret_cast<const char*>(xml.data()), static_cast<std::streamsize>(xml.size() * 2));
            if (!f) throw std::runtime_error("couldn't save a backup first, so it was left alone");
        }
        tasks::delete_task(path);
        return {{"type", "task"}, {"file", utf8(file)}, {"path", utf8(path)}};
    }
    throw std::runtime_error("unknown leftover");
}

}  // namespace orbit::uninstall
