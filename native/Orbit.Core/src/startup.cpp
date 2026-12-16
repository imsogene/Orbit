#include "orbit/startup.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <softpub.h>
#include <mscat.h>
#include <taskschd.h>
#include <wintrust.h>
#include <xmllite.h>
#include <sddl.h>
#define SECURITY_WIN32
#include <security.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>

#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Management.Deployment.h>

#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/winutil.h"

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "xmllite.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "windowsapp.lib")

namespace orbit::startup {
namespace {

const wchar_t* kRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRun32 = L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kApproved = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved";
const wchar_t* kAppModel =
    L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\SystemAppData";

std::mutex g_lock;
std::optional<Places> g_places;

using fs::utf8;
using fs::wide;

std::string s8(const Json& e, const char* k) {
    return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : std::string();
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

struct Bstr {
    BSTR b = nullptr;
    Bstr() = default;
    explicit Bstr(const std::wstring& s) : b(SysAllocString(s.c_str())) {}
    ~Bstr() {
        if (b) SysFreeString(b);
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    BSTR* out() {
        if (b) SysFreeString(b);
        b = nullptr;
        return &b;
    }
    std::wstring str() const { return b ? std::wstring(b, SysStringLen(b)) : std::wstring(); }
};

struct Var {
    VARIANT v;
    Var() { VariantInit(&v); }
    explicit Var(const std::wstring& s) {
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(s.c_str());
    }
    ~Var() { VariantClear(&v); }
    Var(const Var&) = delete;
    Var& operator=(const Var&) = delete;
};

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[32];
        snprintf(buf, sizeof buf, " (%#010x)", static_cast<unsigned>(hr));
        throw std::runtime_error(std::string(what) + buf);
    }
}

winrt::com_ptr<ITaskService> task_service() {
    win::com_thread();
    winrt::com_ptr<ITaskService> svc;
    check(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(svc.put())),
          "Task Scheduler isn't available");
    Var empty1, empty2, empty3, empty4;
    check(svc->Connect(empty1.v, empty2.v, empty3.v, empty4.v), "couldn't connect to Task Scheduler");
    return svc;
}

std::wstring folder_path(const std::wstring& task_folder) {
    std::wstring p = task_folder;
    while (p.size() > 1 && p.back() == L'\\') p.pop_back();
    return p;
}

std::wstring user_sam() {
    wchar_t buf[512];
    ULONG n = 512;
    if (GetUserNameExW(NameSamCompatible, buf, &n)) return buf;
    return fs::env_or(L"USERDOMAIN") + L"\\" + fs::env_or(L"USERNAME");
}

std::string user_sid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return {};
    std::string out;
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    std::vector<std::uint8_t> buf(len);
    if (len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) {
        wchar_t* s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) {
            out = utf8(s);
            LocalFree(s);
        }
    }
    CloseHandle(tok);
    return out;
}

// shutil.which for a bare program name: PATH, with PATHEXT when it has no extension.
std::wstring which(const std::wstring& name) {
    std::vector<std::wstring> exts{L""};
    if (fs::splitext(name).second.empty()) {
        std::wstring pe = fs::env_or(L"PATHEXT", L".COM;.EXE;.BAT;.CMD");
        std::wstringstream ss(pe);
        std::wstring e;
        exts.clear();
        while (std::getline(ss, e, L';'))
            if (!e.empty()) exts.push_back(e);
    }
    std::wstringstream ps(fs::env_or(L"PATH"));
    std::wstring dir;
    while (std::getline(ps, dir, L';')) {
        if (dir.empty()) continue;
        for (auto& e : exts) {
            std::wstring p = fs::join(dir, name + e);
            if (fs::isfile(p)) return p;
        }
    }
    return {};
}

std::pair<std::wstring, std::wstring> shortcut_target(const std::wstring& lnk) {
    win::com_thread();
    winrt::com_ptr<IShellLinkW> sl;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(sl.put())))) return {};
    auto pf = sl.try_as<IPersistFile>();
    if (!pf || FAILED(pf->Load(lnk.c_str(), STGM_READ))) return {};
    wchar_t target[MAX_PATH * 4]{}, args[4096]{};
    sl->GetPath(target, static_cast<int>(std::size(target)), nullptr, 0);
    sl->GetArguments(args, static_cast<int>(std::size(args)));
    auto trim = [](std::wstring s) {
        size_t a = s.find_first_not_of(L" \t"), b = s.find_last_not_of(L" \t");
        return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
    };
    return {trim(target), trim(args)};
}

std::string entry_id(const std::wstring& source, const std::wstring& key) {
    return win::sha1_hex(utf8(source + L"|" + key)).substr(0, 16);
}

Json make_entry(const std::string& kind, const std::wstring& name, const std::wstring& command, const std::wstring& target,
                const std::wstring& source, const std::wstring& hive, const std::wstring& sub, const std::wstring& key) {
    Json e = Json::object();
    e["name"] = utf8(name);
    e["command"] = utf8(command);
    e["target"] = utf8(target);
    e["source"] = utf8(source);
    e["hive"] = utf8(hive);
    e["sub"] = utf8(sub);
    e["key"] = utf8(key);
    e["kind"] = kind;
    return e;
}

// Task Manager's flag: no value or an even first byte = on; odd = off.
bool approved_enabled(const std::wstring& hive, const std::wstring& sub, const std::wstring& name) {
    auto v = win::reg_get(hive, std::wstring(kApproved) + L"\\" + sub, name, places().reg_prefix);
    if (!v || v->type != REG_BINARY || v->data.empty()) return true;
    return !(v->data[0] & 1);
}

// ---- Store apps' startup tasks -----------------------------------------------------------------------

std::wstring attr(const std::wstring& tag, const wchar_t* name) {
    std::wregex re(std::wstring(L"\\b") + name + L"\\s*=\\s*\"([^\"]*)\"");
    std::wsmatch m;
    return std::regex_search(tag, m, re) ? m[1].str() : std::wstring();
}

std::wstring resolve_name(const std::wstring& shown, const std::wstring& full_name, const std::wstring& pkg_name,
                          const std::wstring& fallback) {
    if (shown.rfind(L"ms-resource:", 0) != 0) return shown.empty() ? fallback : shown;
    std::wstring res = shown.substr(12);
    std::wstring uri = res.rfind(L"//", 0) == 0 ? L"ms-resource:" + res
                       : res.find(L'/') != std::wstring::npos ? L"ms-resource://" + pkg_name + L"/" + res
                                                              : L"ms-resource://" + pkg_name + L"/resources/" + res;
    std::wstring src = L"@{" + full_name + L"? " + uri + L"}";
    wchar_t out[512]{};
    if (SUCCEEDED(SHLoadIndirectString(src.c_str(), out, 512, nullptr)) && out[0]) return out;
    return fallback;
}

void read_store(Json& out) {
    namespace wmd = winrt::Windows::Management::Deployment;
    win::com_thread();
    wmd::PackageManager pm;
    for (auto const& pkg : pm.FindPackagesForUser(L"")) {
        try {
            if (pkg.IsFramework() || pkg.IsResourcePackage()) continue;
            std::wstring root{pkg.InstalledPath()};
            std::ifstream f(std::filesystem::path(root) / L"AppxManifest.xml", std::ios::binary);
            if (!f) continue;
            std::string raw((std::istreambuf_iterator<char>(f)), {});
            if (raw.find("windows.startupTask") == std::string::npos) continue;
            std::wstring text = wide(raw);
            std::wregex ext(LR"(<(?:\w+:)?Extension\b[^>]*Category\s*=\s*"windows\.startupTask"[^>]*>([\s\S]*?)</(?:\w+:)?Extension>)");
            std::wregex task(LR"(<(?:\w+:)?StartupTask\b[^>]*>)");
            std::wstring family{pkg.Id().FamilyName()}, full{pkg.Id().FullName()}, pname{pkg.Id().Name()};
            std::wstring pkg_shown;
            try {
                pkg_shown = pkg.DisplayName();
            } catch (...) {
            }
            if (pkg_shown.empty()) pkg_shown = pname;
            for (std::wsregex_iterator it(text.begin(), text.end(), ext), end; it != end; ++it) {
                std::wstring open_tag = (*it)[0].str().substr(0, (*it)[0].str().find(L'>') + 1);
                std::wstring exe = attr(open_tag, L"Executable");
                if (exe.empty()) {   // the task starts its app's own program
                    std::wregex app(LR"(<(?:\w+:)?Application\b[^>]*>)");
                    auto upto = text.begin() + (*it).position(0);
                    for (std::wsregex_iterator a(text.begin(), upto, app), aend; a != aend; ++a)
                        exe = attr((*a)[0].str(), L"Executable");
                }
                if (exe.find(L'$') != std::wstring::npos) exe.clear();   // an unresolved build token
                std::wstring body = (*it)[1].str();
                std::wsmatch tm;
                if (!std::regex_search(body, tm, task)) continue;
                std::wstring id = attr(tm[0].str(), L"TaskId");
                if (id.empty()) continue;
                std::wstring shown = resolve_name(attr(tm[0].str(), L"DisplayName"), full, pname, pkg_shown);
                std::wstring target = exe.empty() ? std::wstring() : fs::join(root, exe);
                std::wstring key = family + L"!" + id;
                Json e = make_entry("store", shown, target, target, L"Store app", L"HKCU", L"", key);
                e["package"] = utf8(family);
                e["task"] = utf8(id);
                auto st = win::reg_get(L"HKCU", std::wstring(kAppModel) + L"\\" + family + L"\\" + id, L"State",
                                       places().reg_prefix);
                bool on;
                if (st && st->type == REG_DWORD && st->data.size() >= 4) {
                    std::uint32_t v = *reinterpret_cast<const std::uint32_t*>(st->data.data());
                    on = v == 2 || v == 4;
                    e["policy"] = v == 3 || v == 4;
                } else {
                    on = lower(attr(tm[0].str(), L"Enabled")) == L"true";
                }
                e["enabled"] = on;
                e["id"] = entry_id(L"Store app", key);
                out.push_back(std::move(e));
            }
        } catch (...) {
            // a package that can't be read: skipped
        }
    }
}

// ---- scheduled tasks that start at sign-in ----------------------------------------------------------

void read_tasks_in(ITaskFolder* folder, const std::wstring& own, Json& out) {
    Bstr path;
    folder->get_Path(path.out());
    std::wstring fp = lower(path.str());
    if (fp.rfind(L"\\microsoft", 0) == 0 || fp == lower(own)) return;
    winrt::com_ptr<IRegisteredTaskCollection> tasks;
    if (SUCCEEDED(folder->GetTasks(TASK_ENUM_HIDDEN, tasks.put()))) {
        LONG n = 0;
        tasks->get_Count(&n);
        for (LONG i = 1; i <= n; ++i) {
            winrt::com_ptr<IRegisteredTask> t;
            Var idx;
            idx.v.vt = VT_I4;
            idx.v.lVal = i;
            if (FAILED(tasks->get_Item(idx.v, t.put()))) continue;
            winrt::com_ptr<ITaskDefinition> def;
            if (FAILED(t->get_Definition(def.put()))) continue;
            winrt::com_ptr<ITriggerCollection> trig;
            bool logon = false;
            if (SUCCEEDED(def->get_Triggers(trig.put()))) {
                LONG tn = 0;
                trig->get_Count(&tn);
                for (LONG j = 1; j <= tn && !logon; ++j) {
                    winrt::com_ptr<ITrigger> tr;
                    TASK_TRIGGER_TYPE2 type{};
                    if (SUCCEEDED(trig->get_Item(j, tr.put())) && SUCCEEDED(tr->get_Type(&type)))
                        logon = type == TASK_TRIGGER_LOGON;
                }
            }
            if (!logon) continue;
            std::wstring exe, args;
            winrt::com_ptr<IActionCollection> acts;
            if (SUCCEEDED(def->get_Actions(acts.put()))) {
                LONG an = 0;
                acts->get_Count(&an);
                for (LONG j = 1; j <= an && exe.empty(); ++j) {
                    winrt::com_ptr<IAction> a;
                    if (FAILED(acts->get_Item(j, a.put()))) continue;
                    auto ex = a.try_as<IExecAction>();
                    if (!ex) continue;
                    Bstr p, ar;
                    ex->get_Path(p.out());
                    ex->get_Arguments(ar.out());
                    exe = p.str();
                    args = ar.str();
                }
            }
            if (exe.empty()) continue;
            Bstr name, tpath;
            t->get_Name(name.out());
            t->get_Path(tpath.out());
            VARIANT_BOOL en = VARIANT_FALSE;
            t->get_Enabled(&en);
            std::wstring cmd = L"\"" + exe + L"\"" + (args.empty() ? L"" : L" " + args);
            std::wstring target = fs::expandvars(exe.size() > 1 && exe.front() == L'"' ? exe.substr(1, exe.size() - 2) : exe);
            if (!target.empty() && fs::dirname(target).empty()) {
                std::wstring w = which(target);
                if (!w.empty()) target = w;
            }
            Json e = make_entry("task", name.str(), cmd, target, L"Scheduled task", L"", L"", tpath.str());
            e["enabled"] = en != VARIANT_FALSE;
            e["readonly"] = true;
            e["id"] = entry_id(L"Scheduled task", tpath.str());
            out.push_back(std::move(e));
        }
    }
    winrt::com_ptr<ITaskFolderCollection> subs;
    if (SUCCEEDED(folder->GetFolders(0, subs.put()))) {
        LONG n = 0;
        subs->get_Count(&n);
        for (LONG i = 1; i <= n; ++i) {
            winrt::com_ptr<ITaskFolder> sub;
            Var idx;
            idx.v.vt = VT_I4;
            idx.v.lVal = i;
            if (SUCCEEDED(subs->get_Item(idx.v, sub.put()))) read_tasks_in(sub.get(), own, out);
        }
    }
}

void read_tasks(Json& out) {
    auto svc = task_service();
    winrt::com_ptr<ITaskFolder> root;
    check(svc->GetFolder(Bstr(L"\\").b, root.put()), "couldn't open Task Scheduler's folders");
    read_tasks_in(root.get(), folder_path(places().task_folder), out);
}

// ---- signatures -------------------------------------------------------------------------------------

std::wstring signer_of(HANDLE state) {
    std::wstring out;
    CRYPT_PROVIDER_DATA* pd = WTHelperProvDataFromStateData(state);
    if (!pd) return out;
    CRYPT_PROVIDER_SGNR* sg = WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0);
    if (!sg || !sg->csCertChain || !sg->pasCertChain || !sg->pasCertChain[0].pCert) return out;
    wchar_t name[512]{};
    CertGetNameStringW(sg->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 512);
    return name;
}

LONG trust(WINTRUST_DATA& wd, std::wstring& signer) {
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    wd.cbStruct = sizeof wd;
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    LONG rc = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
    if (wd.hWVTStateData) signer = signer_of(wd.hWVTStateData);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wd);
    return rc;
}

// A file signed through a Windows catalog (most of Windows' own programs).
std::optional<LONG> catalog_trust_with(const std::wstring& path, const wchar_t* alg, std::wstring& signer) {
    HCATADMIN admin = nullptr;
    if (!CryptCATAdminAcquireContext2(&admin, nullptr, alg, nullptr, 0)) return std::nullopt;
    std::optional<LONG> result;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD n = 0;
        CryptCATAdminCalcHashFromFileHandle2(admin, f, &n, nullptr, 0);
        std::vector<BYTE> hash(n);
        if (n && CryptCATAdminCalcHashFromFileHandle2(admin, f, &n, hash.data(), 0)) {
            HCATINFO cat = CryptCATAdminEnumCatalogFromHash(admin, hash.data(), n, 0, nullptr);
            if (cat) {
                CATALOG_INFO ci{};
                ci.cbStruct = sizeof ci;
                if (CryptCATCatalogInfoFromContext(cat, &ci, 0)) {
                    std::wstring tag;
                    for (DWORD i = 0; i < n; ++i) {
                        wchar_t b[3];
                        swprintf_s(b, L"%02X", hash[i]);
                        tag += b;
                    }
                    WINTRUST_CATALOG_INFO wc{};
                    wc.cbStruct = sizeof wc;
                    wc.pcwszCatalogFilePath = ci.wszCatalogFile;
                    wc.pcwszMemberFilePath = path.c_str();
                    wc.pcwszMemberTag = tag.c_str();
                    wc.hMemberFile = f;
                    wc.pbCalculatedFileHash = hash.data();
                    wc.cbCalculatedFileHash = n;
                    wc.hCatAdmin = admin;
                    WINTRUST_DATA wd{};
                    wd.dwUnionChoice = WTD_CHOICE_CATALOG;
                    wd.pCatalog = &wc;
                    result = trust(wd, signer);
                }
                CryptCATAdminReleaseCatalogContext(admin, cat, 0);
            }
        }
        CloseHandle(f);
    }
    CryptCATAdminReleaseContext(admin, 0);
    return result;
}

// Newer catalogs hash with SHA-256, older ones with SHA-1.
std::optional<LONG> catalog_trust(const std::wstring& path, std::wstring& signer) {
    if (auto r = catalog_trust_with(path, BCRYPT_SHA256_ALGORITHM, signer)) return r;
    return catalog_trust_with(path, BCRYPT_SHA1_ALGORITHM, signer);
}

}  // namespace

// ---- places -----------------------------------------------------------------------------------------

Places Places::from_system() {
    Places p;
    std::wstring appdata = fs::env_or(L"APPDATA"), progdata = fs::env_or(L"ProgramData", L"C:\\ProgramData");
    p.user_folder = fs::join(appdata, L"Microsoft\\Windows\\Start Menu\\Programs\\Startup");
    p.common_folder = fs::join(progdata, L"Microsoft\\Windows\\Start Menu\\Programs\\StartUp");
    p.startup_info = fs::join(fs::env_or(L"SystemRoot", L"C:\\Windows"), L"System32\\wdi\\LogFiles\\StartupInfo");
    return p;
}

const Places& places() {
    std::lock_guard lock(g_lock);
    if (!g_places) g_places = Places::from_system();
    return *g_places;
}
void set_places(const Places& p) {
    std::lock_guard lock(g_lock);
    g_places = p;
}
void reset_places() {
    std::lock_guard lock(g_lock);
    g_places.reset();
}

// ---- reading ----------------------------------------------------------------------------------------

std::wstring startup_target(const std::wstring& command) {
    std::wstring cmd = command;
    size_t a = cmd.find_first_not_of(L" \t\r\n"), b = cmd.find_last_not_of(L" \t\r\n");
    cmd = a == std::wstring::npos ? std::wstring() : cmd.substr(a, b - a + 1);
    cmd = fs::expandvars(cmd);
    std::wstring path;
    if (!cmd.empty() && cmd[0] == L'"') {
        path = cmd.substr(1, cmd.find(L'"', 1) == std::wstring::npos ? std::wstring::npos : cmd.find(L'"', 1) - 1);
    } else {
        static const std::wregex re(LR"(^(.+?\.(?:exe|com|bat|cmd|vbs|js|ps1|lnk))(?=\s|$))", std::regex::icase);
        std::wsmatch m;
        if (std::regex_search(cmd, m, re))
            path = m[1].str();
        else
            path = cmd.substr(0, cmd.find(L' '));
    }
    if (!path.empty() && fs::dirname(path).empty()) {   // e.g. "rundll32.exe ..."
        std::wstring w = which(path);
        if (!w.empty()) path = w;
    }
    return path;
}

Json read_entries() {
    const Places& pl = places();
    Json out = Json::array();
    struct Src {
        const wchar_t* hive;
        const wchar_t* run;
        std::wstring folder;
        const wchar_t* sub;
        const wchar_t* label;
    };
    const Src sources[] = {
        {L"HKCU", kRun, L"", L"Run", L"Registry (you)"},
        {L"HKLM", kRun, L"", L"Run", L"Registry (all users)"},
        {L"HKLM", kRun32, L"", L"Run32", L"Registry (32-bit)"},
        {L"HKCU", nullptr, pl.user_folder, L"StartupFolder", L"Folder (you)"},
        {L"HKLM", nullptr, pl.common_folder, L"StartupFolder", L"Folder (all users)"},
    };
    for (const auto& s : sources) {
        if (s.run) {
            for (auto& [name, v] : win::reg_values(s.hive, s.run, pl.reg_prefix)) {
                if (name.empty() || (v.type != REG_SZ && v.type != REG_EXPAND_SZ)) continue;
                std::wstring cmd = win::reg_string(v);
                Json e = make_entry("run", name, cmd, startup_target(cmd), s.label, s.hive, s.sub, name);
                e["reg_key"] = utf8(s.run);
                out.push_back(std::move(e));
            }
        } else if (!s.folder.empty() && fs::isdir(s.folder)) {
            std::vector<std::wstring> names;
            try {
                names = fs::listdir(s.folder);
            } catch (const std::exception&) {
            }
            std::sort(names.begin(), names.end(), fs::py_less);
            for (auto& fn : names) {
                std::wstring full = fs::join(s.folder, fn);
                if (lower(fn) == L"desktop.ini" || !fs::isfile(full)) continue;
                std::wstring target = full, args;
                if (lower(fs::splitext(fn).second) == L".lnk") std::tie(target, args) = shortcut_target(full);
                std::wstring cmd = target.empty() ? full : (L"\"" + target + L"\" " + args);
                while (!cmd.empty() && cmd.back() == L' ') cmd.pop_back();
                Json e = make_entry("folder", fs::splitext(fn).first, cmd, target.empty() ? full : target, s.label, s.hive,
                                    s.sub, fn);
                e["file"] = utf8(full);
                out.push_back(std::move(e));
            }
        }
    }
    for (auto& e : out) {
        e["enabled"] = approved_enabled(wide(s8(e, "hive")), wide(s8(e, "sub")), wide(s8(e, "key")));
        e["id"] = entry_id(wide(s8(e, "source")), wide(s8(e, "key")));
    }
    if (pl.store) {
        try {
            read_store(out);
        } catch (...) {
        }
    }
    if (pl.tasks) {
        try {
            read_tasks(out);
        } catch (...) {
        }
    }
    for (auto& e : out) {
        e["publisher"] = "";
        e["verified"] = "Not checked";
        e["verify_kind"] = "muted";
        std::wstring t = wide(s8(e, "target"));
        e["missing"] = !t.empty() && !fs::exists(t);
        if (!e.contains("readonly")) e["readonly"] = false;
        e["delay"] = 0;
        e["group"] = s8(e, "kind") == "task" ? "tasks" : s8(e, "kind") == "store" ? "store" : "apps";
    }
    return out;
}

Json verify_file(const std::wstring& path) {
    Json r = {{"status", ""}, {"kind", "bad"}, {"signer", ""}, {"company", ""}};
    if (path.empty() || !fs::isfile(path)) {
        r["status"] = "File missing";
        return r;
    }
    r["company"] = utf8(win::file_version_string(path, L"CompanyName"));
    std::wstring signer;
    WINTRUST_FILE_INFO fi{};
    fi.cbStruct = sizeof fi;
    fi.pcwszFilePath = path.c_str();
    WINTRUST_DATA wd{};
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    LONG rc = trust(wd, signer);
    if (rc == TRUST_E_NOSIGNATURE || rc == TRUST_E_SUBJECT_FORM_UNKNOWN || rc == TRUST_E_PROVIDER_UNKNOWN) {
        std::wstring cat_signer;
        if (auto c = catalog_trust(path, cat_signer)) {
            rc = *c;
            signer = cat_signer;
        }
    }
    r["signer"] = utf8(signer);
    switch (static_cast<unsigned long>(rc)) {
    case ERROR_SUCCESS:
        r["status"] = "Signed";
        r["kind"] = "good";
        break;
    case static_cast<unsigned long>(TRUST_E_NOSIGNATURE):
    case static_cast<unsigned long>(TRUST_E_SUBJECT_FORM_UNKNOWN):
    case static_cast<unsigned long>(TRUST_E_PROVIDER_UNKNOWN):
        r["status"] = "Not signed";
        r["kind"] = "warn";
        break;
    case static_cast<unsigned long>(TRUST_E_BAD_DIGEST):
    case static_cast<unsigned long>(CRYPT_E_HASH_VALUE):
        r["status"] = "Bad signature";
        break;
    case static_cast<unsigned long>(CERT_E_UNTRUSTEDROOT):
    case static_cast<unsigned long>(CERT_E_CHAINING):
    case static_cast<unsigned long>(TRUST_E_EXPLICIT_DISTRUST):
    case static_cast<unsigned long>(CERT_E_UNTRUSTEDTESTROOT):
        r["status"] = "Untrusted signer";
        break;
    default:
        r["status"] = "Can't verify";
        break;
    }
    return r;
}

void verify(Json& entries, const std::atomic<bool>* cancel) {
    // each program once, several at a time (hashing big files is most of the time)
    std::vector<std::wstring> paths;
    std::map<std::wstring, size_t> index;
    for (auto& e : entries) {
        std::wstring t = wide(s8(e, "target"));
        if (index.try_emplace(lower(t), paths.size()).second) paths.push_back(t);
    }
    std::vector<Json> results(paths.size());
    std::atomic<size_t> next{0};
    auto work = [&] {
        for (size_t i; (i = next++) < paths.size();) {
            if (cancel && cancel->load()) return;
            results[i] = verify_file(paths[i]);
        }
    };
    const size_t n = (std::min)(paths.size(), size_t(6));
    std::vector<std::thread> pool;
    for (size_t i = 0; i < n; ++i) pool.emplace_back(work);
    for (auto& t : pool) t.join();
    if (cancel && cancel->load()) return;
    for (auto& e : entries) {
        const Json& r = results[index[lower(wide(s8(e, "target")))]];
        std::string pub = s8(r, "signer").empty() ? s8(r, "company") : s8(r, "signer");
        e["publisher"] = pub;
        e["verified"] = r["status"];
        e["verify_kind"] = r["kind"];
    }
}

// ---- startup impact ---------------------------------------------------------------------------------

std::map<std::string, Usage> parse_startup_info(const std::string& xml) {
    std::map<std::string, Usage> out;
    winrt::com_ptr<IXmlReader> rd;
    if (FAILED(CreateXmlReader(__uuidof(IXmlReader), rd.put_void(), nullptr))) return out;
    winrt::com_ptr<IStream> st;
    st.attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(xml.data()), static_cast<UINT>(xml.size())));
    if (!st || FAILED(rd->SetInput(st.get()))) return out;
    rd->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
    // The open elements, tracked here (XmlLite reports end elements one level deeper than their
    // start): each with the program name when it's a process element.
    std::vector<std::wstring> open;   // open[i]: element at depth i ("" = not a program)
    std::wstring child, units, text;  // the CpuUsage / DiskUsage being read, right under a program
    auto key = [](const std::wstring& n) { return utf8(fs::py_lower(fs::expandvars(n))); };
    XmlNodeType nt;
    while (rd->Read(&nt) == S_OK) {
        if (nt == XmlNodeType_Element) {
            const wchar_t* local_p = nullptr;
            rd->GetLocalName(&local_p, nullptr);
            const std::wstring loc = lower(local_p ? local_p : L"");   // (the pointer dies when the reader moves)
            const BOOL empty = rd->IsEmptyElement();
            std::wstring name, unit;
            if (rd->MoveToFirstAttribute() == S_OK) {
                do {
                    const wchar_t* an = nullptr;
                    const wchar_t* av = nullptr;
                    rd->GetLocalName(&an, nullptr);
                    rd->GetValue(&av, nullptr);
                    if (an && av && std::wstring(an) == L"Name") name = av;
                    if (an && av && std::wstring(an) == L"Units") unit = av;
                } while (rd->MoveToNextAttribute() == S_OK);
                rd->MoveToElement();
            }
            const std::wstring lname = lower(name);
            const bool exe = lname.size() >= 4 && lname.compare(lname.size() - 4, 4, L".exe") == 0;
            if (exe) out.try_emplace(key(name));
            if (!open.empty() && !open.back().empty() && (loc == L"cpuusage" || loc == L"diskusage") && !empty) {
                child = loc;
                units = lower(unit);
                text.clear();
            }
            if (!empty) open.push_back(exe ? name : L"");
        } else if ((nt == XmlNodeType_Text || nt == XmlNodeType_CDATA) && !child.empty()) {
            const wchar_t* v = nullptr;
            rd->GetValue(&v, nullptr);
            if (v) text += v;
        } else if (nt == XmlNodeType_EndElement) {
            if (open.empty()) continue;
            open.pop_back();
            if (!child.empty() && !open.empty() && !open.back().empty()) {
                std::wstring t = text;
                size_t a2 = t.find_first_not_of(L" \t\r\n");
                t = a2 == std::wstring::npos ? L"0" : t.substr(a2);
                size_t b2 = t.find_last_not_of(L" \t\r\n");
                t = t.substr(0, b2 + 1);
                wchar_t* end = nullptr;
                double val = std::wcstod(t.c_str(), &end);
                if (end != t.c_str() && *end == L'\0') {   // float() takes the whole text or nothing
                    Usage& u = out[key(open.back())];
                    if (child == L"cpuusage")
                        u.cpu += val / (units == L"ms" ? 1e3 : units == L"s" ? 1.0 : 1e6);
                    else
                        u.disk += val * (units == L"kb" ? 1024.0 : units == L"mb" ? 1048576.0 : 1.0);
                }
            }
            child.clear();
        }
    }
    return out;
}

std::pair<std::map<std::string, Usage>, std::string> boot_impact() {
    const std::wstring folder = places().startup_info;
    std::vector<std::pair<double, std::wstring>> files;
    try {
        for (auto& e : fs::scandir(folder)) {
            std::wstring n = lower(e.name);
            if (n.size() > 4 && n.compare(n.size() - 4, 4, L".xml") == 0) files.emplace_back(e.mtime, e.path);
        }
    } catch (const std::exception&) {
        DWORD a = GetFileAttributesW(folder.c_str());
        return {{}, a != INVALID_FILE_ATTRIBUTES ? "admin" : "missing"};
    }
    std::wstring sid = wide(user_sid());
    std::vector<std::pair<double, std::wstring>> mine;
    for (auto& f : files) {
        std::wstring b = fs::basename(f.second);
        if (!sid.empty() && b.size() >= sid.size() && _wcsnicmp(b.c_str(), sid.c_str(), sid.size()) == 0) mine.push_back(f);
    }
    if (mine.empty()) mine = files;
    std::sort(mine.begin(), mine.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (auto& f : mine) {
        std::ifstream in(std::filesystem::path(f.second), std::ios::binary);
        if (!in) {
            if (GetLastError() == ERROR_ACCESS_DENIED) return {{}, "admin"};
            continue;
        }
        std::string data((std::istreambuf_iterator<char>(in)), {});
        auto parsed = parse_startup_info(data);
        if (!parsed.empty()) return {parsed, ""};
    }
    return {{}, "missing"};
}

std::string impact_level(const Usage* m) {
    if (!m) return "";
    if (m->cpu > 1 || m->disk > double(3 << 20)) return "High";
    if (m->cpu >= 0.3 || m->disk >= double(300 << 10)) return "Medium";
    return "Low";
}

const Usage* match_impact(const Json& e, const std::map<std::string, Usage>& impact, Usage& sum) {
    if (impact.empty()) return nullptr;
    std::string exe = utf8(fs::py_lower(fs::expandvars(wide(s8(e, "target")))));
    if (auto it = impact.find(exe); it != impact.end()) return &it->second;
    std::string base = utf8(fs::basename(wide(exe)));
    if (base.empty()) return nullptr;
    bool any = false;
    sum = {};
    for (auto& [k, v] : impact) {
        if (utf8(fs::basename(wide(k))) == base) {
            sum.cpu += v.cpu;
            sum.disk += v.disk;
            any = true;
        }
    }
    return any ? &sum : nullptr;
}

void add_impact(Json& entries) {
    auto [impact, why] = boot_impact();
    for (auto& e : entries) {
        Usage sum;
        const Usage* m = match_impact(e, impact, sum);
        e["impact"] = impact_level(m);
        e["cpu"] = m ? m->cpu : 0.0;
        e["disk"] = m ? m->disk : 0.0;
        e["impact_note"] = why;
    }
}

// ---- delays -----------------------------------------------------------------------------------------

std::map<std::string, int> delays() {
    std::map<std::string, int> found;
    try {
        auto svc = task_service();
        winrt::com_ptr<ITaskFolder> folder;
        if (FAILED(svc->GetFolder(Bstr(folder_path(places().task_folder)).b, folder.put()))) return found;
        winrt::com_ptr<IRegisteredTaskCollection> tasks;
        if (FAILED(folder->GetTasks(TASK_ENUM_HIDDEN, tasks.put()))) return found;
        LONG n = 0;
        tasks->get_Count(&n);
        static const std::wregex idre(L"startup-id:([0-9a-f]{16})");
        static const std::wregex dre(LR"(PT(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?)");
        for (LONG i = 1; i <= n; ++i) {
            winrt::com_ptr<IRegisteredTask> t;
            Var idx;
            idx.v.vt = VT_I4;
            idx.v.lVal = i;
            if (FAILED(tasks->get_Item(idx.v, t.put()))) continue;
            winrt::com_ptr<ITaskDefinition> def;
            if (FAILED(t->get_Definition(def.put()))) continue;
            winrt::com_ptr<IRegistrationInfo> info;
            Bstr desc;
            if (SUCCEEDED(def->get_RegistrationInfo(info.put()))) info->get_Description(desc.out());
            std::wstring d = desc.str();
            std::wsmatch m;
            if (!std::regex_search(d, m, idre)) continue;
            std::string id = utf8(m[1].str());
            winrt::com_ptr<ITriggerCollection> trig;
            winrt::com_ptr<ITrigger> first;
            if (FAILED(def->get_Triggers(trig.put())) || FAILED(trig->get_Item(1, first.put()))) continue;
            auto logon = first.try_as<ILogonTrigger>();
            if (!logon) continue;
            Bstr delay;
            logon->get_Delay(delay.out());
            std::wstring ds = delay.str();
            std::wsmatch dm;
            if (std::regex_match(ds, dm, dre)) {
                auto num = [&](int g) { return dm[g].matched ? std::stoi(dm[g].str()) : 0; };
                found[id] = num(1) * 3600 + num(2) * 60 + num(3);
            }
        }
    } catch (const std::exception&) {
    }
    return found;
}

void add_delays(Json& entries) {
    auto d = delays();
    for (auto& e : entries)
        if (auto it = d.find(s8(e, "id")); it != d.end()) e["delay"] = it->second;
}

namespace {
std::wstring task_name(const Json& e) {
    std::wstring n = wide(s8(e, "name"));
    // re.sub(r'[\\/:*?"<>|]+', " ", name): a run becomes one space
    std::wstring collapsed;
    for (size_t i = 0; i < n.size(); ++i) {
        bool bad = std::wstring(L"\\/:*?\"<>|").find(n[i]) != std::wstring::npos;
        if (bad) {
            if (collapsed.empty() || collapsed.back() != L'\x01') collapsed += L'\x01';
        } else {
            collapsed += n[i];
        }
    }
    for (auto& c : collapsed)
        if (c == L'\x01') c = L' ';
    size_t a = collapsed.find_first_not_of(L" \t\r\n"), b = collapsed.find_last_not_of(L" \t\r\n");
    collapsed = a == std::wstring::npos ? L"" : collapsed.substr(a, b - a + 1);
    return L"Delayed start - " + collapsed.substr(0, 120);
}

// (program, arguments) the entry runs (pdu_core._startup_command_parts).
std::pair<std::wstring, std::wstring> command_parts(const Json& e) {
    std::wstring cmd = wide(s8(e, "command")), target = wide(s8(e, "target")), rest;
    size_t a = cmd.find_first_not_of(L" \t\r\n"), b = cmd.find_last_not_of(L" \t\r\n");
    cmd = a == std::wstring::npos ? L"" : cmd.substr(a, b - a + 1);
    if (!cmd.empty() && cmd[0] == L'"') {
        size_t q = cmd.find(L'"', 1);
        rest = q == std::wstring::npos ? L"" : cmd.substr(q + 1);
    } else if (!target.empty() && lower(cmd).rfind(lower(target), 0) == 0) {
        rest = cmd.substr(target.size());
    } else {
        size_t sp = cmd.find(L' ');
        rest = sp == std::wstring::npos ? L"" : cmd.substr(sp + 1);
    }
    a = rest.find_first_not_of(L" \t\r\n");
    b = rest.find_last_not_of(L" \t\r\n");
    rest = a == std::wstring::npos ? L"" : rest.substr(a, b - a + 1);
    return {fs::expandvars(target), rest};
}
}  // namespace

void set_delay(Json& e, int seconds) {
    const std::string kind = s8(e, "kind");
    if (kind != "run" && kind != "folder") throw std::runtime_error("only Run-key and Startup-folder entries can be delayed");
    auto svc = task_service();
    const std::wstring fpath = folder_path(places().task_folder);
    const std::wstring name = task_name(e);
    winrt::com_ptr<ITaskFolder> folder;
    if (seconds) {
        auto [exe, args] = command_parts(e);
        if (exe.empty()) throw std::runtime_error("couldn't tell which program this entry starts");
        if (FAILED(svc->GetFolder(Bstr(fpath).b, folder.put()))) {
            winrt::com_ptr<ITaskFolder> root;
            check(svc->GetFolder(Bstr(L"\\").b, root.put()), "couldn't open Task Scheduler");
            Var sddl;
            check(root->CreateFolder(Bstr(fpath).b, sddl.v, folder.put()), "Task Scheduler refused the folder");
        }
        winrt::com_ptr<ITaskDefinition> def;
        check(svc->NewTask(0, def.put()), "Task Scheduler refused the task");
        const std::wstring user = user_sam();
        winrt::com_ptr<IRegistrationInfo> info;
        check(def->get_RegistrationInfo(info.put()), "Task Scheduler refused the task");
        info->put_Description(Bstr(L"Started after sign-in by Orbit. startup-id:" + wide(s8(e, "id"))).b);
        winrt::com_ptr<ITriggerCollection> trig;
        winrt::com_ptr<ITrigger> tr;
        check(def->get_Triggers(trig.put()), "Task Scheduler refused the task");
        check(trig->Create(TASK_TRIGGER_LOGON, tr.put()), "Task Scheduler refused the trigger");
        auto logon = tr.as<ILogonTrigger>();
        logon->put_UserId(Bstr(user).b);
        logon->put_Delay(Bstr(L"PT" + std::to_wstring(seconds) + L"S").b);
        winrt::com_ptr<IActionCollection> acts;
        winrt::com_ptr<IAction> act;
        check(def->get_Actions(acts.put()), "Task Scheduler refused the task");
        check(acts->Create(TASK_ACTION_EXEC, act.put()), "Task Scheduler refused the action");
        auto ex = act.as<IExecAction>();
        ex->put_Path(Bstr(exe).b);
        if (!args.empty()) ex->put_Arguments(Bstr(args).b);
        winrt::com_ptr<IPrincipal> pr;
        check(def->get_Principal(pr.put()), "Task Scheduler refused the task");
        pr->put_UserId(Bstr(user).b);
        pr->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
        pr->put_RunLevel(TASK_RUNLEVEL_LUA);
        winrt::com_ptr<ITaskSettings> st;
        check(def->get_Settings(st.put()), "Task Scheduler refused the task");
        st->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
        st->put_StopIfGoingOnBatteries(VARIANT_FALSE);
        st->put_ExecutionTimeLimit(Bstr(L"PT0S").b);   // no time limit (else stopped after 72 hours)
        st->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
        winrt::com_ptr<IRegisteredTask> reg;
        Var u(user), pw, sddl;
        check(folder->RegisterTaskDefinition(Bstr(name).b, def.get(), TASK_CREATE_OR_UPDATE, u.v, pw.v,
                                             TASK_LOGON_INTERACTIVE_TOKEN, sddl.v, reg.put()),
              "Task Scheduler refused the task");
        set_enabled(e, false);
        e["delay"] = seconds;
    } else {
        if (SUCCEEDED(svc->GetFolder(Bstr(fpath).b, folder.put()))) {
            HRESULT hr = folder->DeleteTask(Bstr(name).b, 0);
            if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) check(hr, "Task Scheduler refused");
        }
        e["delay"] = 0;
    }
}

void set_enabled(Json& e, bool enabled) {
    const std::string kind = s8(e, "kind");
    const std::wstring prefix = places().reg_prefix;
    long rc = 0;
    if (kind == "run" || kind == "folder") {
        std::vector<std::uint8_t> data;
        if (enabled) {
            data.assign(12, 0);
            data[0] = 2;
        } else {
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            data = {3, 0, 0, 0};
            for (int i = 0; i < 4; ++i) data.push_back(static_cast<std::uint8_t>(ft.dwLowDateTime >> (8 * i)));
            for (int i = 0; i < 4; ++i) data.push_back(static_cast<std::uint8_t>(ft.dwHighDateTime >> (8 * i)));
        }
        rc = win::reg_set(wide(s8(e, "hive")), std::wstring(kApproved) + L"\\" + wide(s8(e, "sub")), wide(s8(e, "key")),
                          REG_BINARY, data, prefix);
    } else if (kind == "store") {
        if (e.value("policy", false)) throw std::runtime_error("set by your organisation's policy");
        std::uint32_t v = enabled ? 2 : 1;   // enabled / disabled by you
        std::vector<std::uint8_t> data(reinterpret_cast<std::uint8_t*>(&v), reinterpret_cast<std::uint8_t*>(&v) + 4);
        rc = win::reg_set(L"HKCU", std::wstring(kAppModel) + L"\\" + wide(s8(e, "package")) + L"\\" + wide(s8(e, "task")),
                          L"State", REG_DWORD, data, prefix);
    } else {
        throw std::runtime_error("this entry can only be looked at here");
    }
    if (rc == ERROR_ACCESS_DENIED) throw std::runtime_error("admin");
    if (rc != 0) throw std::runtime_error("Windows refused (error " + std::to_string(rc) + ")");
    e["enabled"] = enabled;
}

Json remove(const Json& e) {
    const std::string kind = s8(e, "kind");
    const std::wstring prefix = places().reg_prefix;
    if (kind == "folder") {
        cleaner::recycle(wide(s8(e, "file")));
        return {{"type", "recycle"}, {"path", s8(e, "file")}};
    }
    if (kind != "run") throw std::runtime_error("this entry can't be removed here");
    const std::wstring hive = wide(s8(e, "hive")), key = wide(s8(e, "reg_key")), name = wide(s8(e, "key"));
    auto v = win::reg_get(hive, key, name, prefix);
    if (!v) throw std::runtime_error("it's already gone");
    const std::wstring file = win::backup_file(L"startup_" + name, L".reg");
    if (!win::write_reg_file(file, win::long_hive(win::reg_path(hive, key, prefix)), name, *v))
        throw std::runtime_error("couldn't save a backup first, so it was left alone");
    long rc = win::reg_delete_value(hive, key, name, prefix);
    if (rc == ERROR_ACCESS_DENIED) throw std::runtime_error("admin");
    if (rc != 0) throw std::runtime_error("Windows refused (error " + std::to_string(rc) + ")");
    return {{"type", "reg"}, {"file", utf8(file)}};
}

Json find(const std::string& id) {
    Json all = read_entries();
    for (auto& e : all)
        if (s8(e, "id") == id) {
            add_delays(all);
            for (auto& x : all)
                if (s8(x, "id") == id) return x;
        }
    return nullptr;
}

}  // namespace orbit::startup
