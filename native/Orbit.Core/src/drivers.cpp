// Drivers (native/DRIVERS_ENGINE_PLAN.md): devices through SetupAPI, Windows Update through its COM
// interfaces, restore points through WMI, backups and roll back as the Python app made them.
#include <windows.h>
#include <initguid.h>
#include <devpkey.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <oleauto.h>
#include <shellapi.h>
#include <wbemidl.h>
#include <wuapi.h>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <thread>

#include <winrt/base.h>

#include "drivers_internal.h"
#include "orbit/app_info.h"
#include "orbit/drivers.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/process.h"
#include "orbit/settings.h"
#include "orbit/winutil.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "wbemuuid.lib")

namespace orbit::drivers {
namespace {

using winrt::com_ptr;

struct Stopped : std::runtime_error {
    Stopped() : std::runtime_error("Stopped") {}
};

std::string s(const Json& o, const char* key) {
    if (!o.is_object() || !o.contains(key)) return {};
    const Json& v = o[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    return {};
}

std::string hex32(long hr) { return std::format("{:#010x}", static_cast<unsigned long>(hr)); }

std::string plural(size_t n, const std::string& word) { return std::to_string(n) + " " + word + (n == 1 ? "" : "s"); }

std::string grouped(size_t n) {   // f"{n:,}"
    std::string v = std::to_string(n);
    for (int at = static_cast<int>(v.size()) - 3; at > 0; at -= 3) v.insert(static_cast<size_t>(at), ",");
    return v;
}

// text[:n] by characters (Python slices code points, not bytes)
std::string cut(const std::string& v, size_t n) {
    std::wstring w = fs::wide(v);
    size_t chars = 0, i = 0;
    for (; i < w.size() && chars < n; ++i, ++chars)
        if (IS_HIGH_SURROGATE(w[i]) && i + 1 < w.size()) ++i;
    return fs::utf8(w.substr(0, i));
}

std::string bstr(BSTR b) {
    std::string r = b ? fs::utf8(std::wstring(b, SysStringLen(b))) : std::string();
    SysFreeString(b);
    return r;
}

struct Bstr {
    BSTR b;
    explicit Bstr(const std::wstring& v) : b(SysAllocStringLen(v.data(), static_cast<UINT>(v.size()))) {}
    ~Bstr() { SysFreeString(b); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
};

std::string date_of(SYSTEMTIME t) { return std::format("{:04}-{:02}-{:02}", t.wYear, t.wMonth, t.wDay); }

// ---------------------------------------------------------------- devices
std::vector<BYTE> prop(HDEVINFO set, SP_DEVINFO_DATA& d, const DEVPROPKEY& key, DEVPROPTYPE& type) {
    DWORD size = 0;
    type = 0;
    SetupDiGetDevicePropertyW(set, &d, &key, &type, nullptr, 0, &size, 0);
    std::vector<BYTE> buf(size);
    if (!size || !SetupDiGetDevicePropertyW(set, &d, &key, &type, buf.data(), size, &size, 0)) buf.clear();
    return buf;
}

std::string prop_text(HDEVINFO set, SP_DEVINFO_DATA& d, const DEVPROPKEY& key) {
    DEVPROPTYPE type;
    auto buf = prop(set, d, key, type);
    if (buf.size() < sizeof(wchar_t) || type != DEVPROP_TYPE_STRING) return {};
    return fs::utf8(std::wstring(reinterpret_cast<const wchar_t*>(buf.data())));
}

Json prop_list(HDEVINFO set, SP_DEVINFO_DATA& d, const DEVPROPKEY& key) {
    DEVPROPTYPE type;
    auto buf = prop(set, d, key, type);
    Json out = Json::array();
    if (type != DEVPROP_TYPE_STRING_LIST) return out;
    const wchar_t* p = reinterpret_cast<const wchar_t*>(buf.data());
    const wchar_t* end = p + buf.size() / sizeof(wchar_t);
    while (p < end && *p) {
        std::wstring one(p);
        out.push_back(fs::utf8(one));
        p += one.size() + 1;
    }
    return out;
}

std::string prop_date(HDEVINFO set, SP_DEVINFO_DATA& d, const DEVPROPKEY& key) {
    DEVPROPTYPE type;
    auto buf = prop(set, d, key, type);
    if (type != DEVPROP_TYPE_FILETIME || buf.size() < sizeof(FILETIME)) return {};
    SYSTEMTIME t;   // the date the INF names (stored as UTC midnight): no time-zone shift
    if (!FileTimeToSystemTime(reinterpret_cast<const FILETIME*>(buf.data()), &t)) return {};
    return date_of(t);
}

std::string upper_invariant(const std::string& v) {
    std::wstring w = fs::wide(v);
    if (w.empty()) return {};
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr, 0);
    return fs::utf8(out);
}

bool id_in(const Json& list, const std::string& id_lower) {
    for (auto& h : list)
        if (h.is_string() && lower(h.get<std::string>()) == id_lower) return true;
    return false;
}

// ---------------------------------------------------------------- Windows Update
template <class I>
struct Callback : I {
    LONG refs = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == __uuidof(I)) {
            *out = static_cast<I*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&refs);
        if (!r) delete this;
        return static_cast<ULONG>(r);
    }
    virtual ~Callback() = default;
};
// The jobs are watched by polling (progress and Stop); these only have to exist.
struct SearchDone : Callback<ISearchCompletedCallback> {
    HRESULT STDMETHODCALLTYPE Invoke(ISearchJob*, ISearchCompletedCallbackArgs*) override { return S_OK; }
};
struct DownloadStep : Callback<IDownloadProgressChangedCallback> {
    HRESULT STDMETHODCALLTYPE Invoke(IDownloadJob*, IDownloadProgressChangedCallbackArgs*) override { return S_OK; }
};
struct DownloadDone : Callback<IDownloadCompletedCallback> {
    HRESULT STDMETHODCALLTYPE Invoke(IDownloadJob*, IDownloadCompletedCallbackArgs*) override { return S_OK; }
};
struct InstallStep : Callback<IInstallationProgressChangedCallback> {
    HRESULT STDMETHODCALLTYPE Invoke(IInstallationJob*, IInstallationProgressChangedCallbackArgs*) override { return S_OK; }
};
struct InstallDone : Callback<IInstallationCompletedCallback> {
    HRESULT STDMETHODCALLTYPE Invoke(IInstallationJob*, IInstallationCompletedCallbackArgs*) override { return S_OK; }
};

template <class T>
com_ptr<T> owned(T* raw) {   // a callback made with new (refcount 1) handed to a com_ptr
    com_ptr<T> p;
    p.attach(raw);
    return p;
}

void check(HRESULT hr, const std::string& what) {
    if (FAILED(hr)) throw std::runtime_error(what + ": " + wu_error_text(hr));
}

class RealWu final : public WuBackend {
public:
    Json search(const std::atomic<bool>* cancel) override {
        auto ses = session();
        com_ptr<IUpdateSearcher> searcher;
        check(ses->CreateUpdateSearcher(searcher.put()), "Windows Update");
        Bstr criteria(L"IsInstalled=0 and Type='Driver'");
        VARIANT state;
        VariantInit(&state);
        auto done = owned(new SearchDone);
        com_ptr<ISearchJob> job;
        check(searcher->BeginSearch(criteria.b, done.get(), state, job.put()), "Windows Update");
        bool aborted = false, timed_out = false;
        auto start = std::chrono::steady_clock::now();
        for (;;) {
            VARIANT_BOOL complete = VARIANT_FALSE;
            job->get_IsCompleted(&complete);
            if (complete) break;
            if (!aborted && cancel && cancel->load()) {
                job->RequestAbort();
                aborted = true;
            }
            if (!aborted && std::chrono::steady_clock::now() - start > std::chrono::minutes(5)) {
                job->RequestAbort();
                aborted = timed_out = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        com_ptr<ISearchResult> result;
        HRESULT hr = searcher->EndSearch(job.get(), result.put());
        job->CleanUp();
        if (timed_out)
            throw std::runtime_error(
                "Windows Update did not answer within 5 minutes. It is often busy with its own download or install; wait "
                "until it finishes (Settings > Windows Update) and scan again");
        if (aborted) throw Stopped();
        check(hr, "Windows Update");
        OperationResultCode rc = orcNotStarted;
        result->get_ResultCode(&rc);
        if (rc != orcSucceeded && rc != orcSucceededWithErrors) throw std::runtime_error("the search " + lower(wu_result_text(rc)));
        com_ptr<IUpdateCollection> updates;
        check(result->get_Updates(updates.put()), "Windows Update");
        LONG n = 0;
        updates->get_Count(&n);
        Json out = Json::array();
        std::lock_guard lock(mu_);
        for (LONG i = 0; i < n; ++i) {
            com_ptr<IUpdate> u;
            if (FAILED(updates->get_Item(i, u.put())) || !u) continue;
            com_ptr<IUpdateIdentity> ident;
            u->get_Identity(ident.put());
            BSTR b = nullptr;
            if (ident) ident->get_UpdateID(&b);
            std::string id = bstr(b);
            b = nullptr;
            u->get_Title(&b);
            std::string title = bstr(b);
            std::string size;
            DECIMAL dec{};
            double bytes = 0;
            if (SUCCEEDED(u->get_MaxDownloadSize(&dec)) && SUCCEEDED(VarR8FromDec(&dec, &bytes)))
                size = std::format("{:.1f} MB", bytes / 1048576);
            VARIANT_BOOL hidden = VARIANT_FALSE;
            u->get_IsHidden(&hidden);
            Json e = {{"id", id}, {"title", title}, {"manufacturer", ""}, {"model", ""}, {"klass", ""}, {"date", ""},
                      {"size", size}, {"hwid", ""}, {"provider", ""}, {"hidden", hidden != VARIANT_FALSE}, {"source", "wu"}};
            if (auto drv = u.try_as<IWindowsDriverUpdate>()) {
                auto text = [&](HRESULT (STDMETHODCALLTYPE IWindowsDriverUpdate::*get)(BSTR*)) {
                    BSTR v = nullptr;
                    return SUCCEEDED((drv.get()->*get)(&v)) ? bstr(v) : std::string();
                };
                e["manufacturer"] = text(&IWindowsDriverUpdate::get_DriverManufacturer);
                e["model"] = text(&IWindowsDriverUpdate::get_DriverModel);
                e["klass"] = text(&IWindowsDriverUpdate::get_DriverClass);
                e["hwid"] = text(&IWindowsDriverUpdate::get_DriverHardwareID);
                e["provider"] = text(&IWindowsDriverUpdate::get_DriverProvider);
                DATE dt = 0;
                SYSTEMTIME st;
                if (SUCCEEDED(drv->get_DriverVerDate(&dt)) && dt && VariantTimeToSystemTime(dt, &st)) e["date"] = date_of(st);
            }
            cache_[id] = u;
            out.push_back(std::move(e));
        }
        return out;
    }

    InstallOutcome install(const std::vector<std::string>& ids, const std::function<void(const InstallProgress&)>& progress,
                           const std::atomic<bool>* cancel, const Log& log) override {
        InstallOutcome outcome;
        bool missing = false;
        {
            std::lock_guard lock(mu_);
            for (auto& id : ids) missing = missing || !cache_.count(id);
        }
        if (missing) search(cancel);   // the page's scan was in another session of the app, or long ago
        auto ses = session();
        auto coll = winrt::create_instance<IUpdateCollection>(__uuidof(UpdateCollection));
        std::vector<std::string> titles, found;
        {
            std::lock_guard lock(mu_);
            for (auto& id : ids) {
                auto it = cache_.find(id);
                if (it == cache_.end()) continue;
                VARIANT_BOOL eula = VARIANT_FALSE;
                it->second->get_EulaAccepted(&eula);
                if (!eula) it->second->AcceptEula();
                LONG at = 0;
                if (FAILED(coll->Add(it->second.get(), &at))) continue;
                BSTR b = nullptr;
                it->second->get_Title(&b);
                titles.push_back(bstr(b));
                found.push_back(id);
            }
        }
        if (found.empty()) {
            log("None of the selected updates are available any more (already installed or withdrawn). Rescan and try again.");
            return outcome;
        }
        if (found.size() != ids.size())
            log("Note: only " + std::to_string(found.size()) + " of " + std::to_string(ids.size()) + " selected updates are still available.");

        auto index_of = [&](LONG i) { return static_cast<size_t>(std::clamp<LONG>(i, 0, static_cast<LONG>(found.size()) - 1)); };
        auto map_index = [&](size_t i) {   // position in `found` -> position in `ids`
            return static_cast<size_t>(std::find(ids.begin(), ids.end(), found[i]) - ids.begin());
        };

        log("Downloading " + std::to_string(found.size()) + " driver(s)...");
        com_ptr<IUpdateDownloader> downloader;
        check(ses->CreateUpdateDownloader(downloader.put()), "Download failed");
        check(downloader->put_Updates(coll.get()), "Download failed");
        VARIANT state;
        VariantInit(&state);
        auto dstep = owned(new DownloadStep);
        auto ddone = owned(new DownloadDone);
        com_ptr<IDownloadJob> djob;
        check(downloader->BeginDownload(dstep.get(), ddone.get(), state, djob.put()), "Download failed");
        bool aborted = false;
        for (;;) {
            VARIANT_BOOL complete = VARIANT_FALSE;
            djob->get_IsCompleted(&complete);
            com_ptr<IDownloadProgress> p;
            if (SUCCEEDED(djob->GetProgress(p.put())) && p && progress) {
                LONG i = 0, cur = 0, all = 0;
                p->get_CurrentUpdateIndex(&i);
                p->get_CurrentUpdatePercentComplete(&cur);
                p->get_PercentComplete(&all);
                progress({map_index(index_of(i)), "download", static_cast<int>(cur), static_cast<int>(all)});
            }
            if (complete) break;
            if (!aborted && cancel && cancel->load()) {
                djob->RequestAbort();
                aborted = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        com_ptr<IDownloadResult> dres;
        HRESULT hr = downloader->EndDownload(djob.get(), dres.put());
        djob->CleanUp();
        if (aborted) throw Stopped();
        check(hr, "Download failed");
        OperationResultCode rc = orcNotStarted;
        dres->get_ResultCode(&rc);
        if (rc != orcSucceeded && rc != orcSucceededWithErrors) {
            LONG h = 0;
            dres->get_HResult(&h);
            throw std::runtime_error("Download failed: " + wu_result_text(rc) + " (HRESULT " + hex32(h) + ")" +
                                     (h ? " - " + wu_error_text(h) : ""));
        }

        log("Installing...");
        com_ptr<IUpdateInstaller> installer;
        check(ses->CreateUpdateInstaller(installer.put()), "Install failed");
        check(installer->put_Updates(coll.get()), "Install failed");
        auto istep = owned(new InstallStep);
        auto idone = owned(new InstallDone);
        com_ptr<IInstallationJob> ijob;
        check(installer->BeginInstall(istep.get(), idone.get(), state, ijob.put()), "Install failed");
        bool stopping = false;
        for (;;) {
            VARIANT_BOOL complete = VARIANT_FALSE;
            ijob->get_IsCompleted(&complete);
            com_ptr<IInstallationProgress> p;
            if (SUCCEEDED(ijob->GetProgress(p.put())) && p && progress) {
                LONG i = 0, cur = 0, all = 0;
                p->get_CurrentUpdateIndex(&i);
                p->get_CurrentUpdatePercentComplete(&cur);
                p->get_PercentComplete(&all);
                progress({map_index(index_of(i)), "install", static_cast<int>(cur), static_cast<int>(all)});
            }
            if (complete) break;
            if (!stopping && cancel && cancel->load()) {   // Windows stops at a safe point, after the driver being installed
                log("Stopping after the driver being installed...");
                ijob->RequestAbort();
                stopping = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        com_ptr<IInstallationResult> ires;
        hr = installer->EndInstall(ijob.get(), ires.put());
        ijob->CleanUp();
        check(hr, "Install failed");
        VARIANT_BOOL reboot = VARIANT_FALSE;
        ires->get_RebootRequired(&reboot);
        outcome.reboot = reboot != VARIANT_FALSE;
        for (size_t i = 0; i < found.size(); ++i) {
            com_ptr<IUpdateInstallationResult> r;
            OperationResultCode code = orcNotStarted;
            LONG h = 0;
            if (SUCCEEDED(ires->GetUpdateResult(static_cast<LONG>(i), r.put())) && r) {
                r->get_ResultCode(&code);
                r->get_HResult(&h);
            }
            const std::string text = wu_result_text(code);
            const bool ok = code == orcSucceeded || code == orcSucceededWithErrors;
            outcome.results[found[i]] = Json::array({ok, text});
            if (ok) {
                ++outcome.ok;
                log("  [OK]     " + titles[i] + "  (" + text + ")");
            } else {
                ++outcome.failed;
                log("  [FAILED] " + titles[i] + "  (" + text + ", HRESULT " + hex32(h) + ")");
            }
        }
        return outcome;
    }

    void set_hidden(const std::string& id, bool hidden) override {
        bool known;
        {
            std::lock_guard lock(mu_);
            known = cache_.count(id) != 0;
        }
        if (!known) search(nullptr);
        std::lock_guard lock(mu_);
        auto it = cache_.find(id);
        if (it == cache_.end()) throw std::runtime_error("Windows Update doesn't offer that update any more.");
        HRESULT hr = it->second->put_IsHidden(hidden ? VARIANT_TRUE : VARIANT_FALSE);
        if (hr == E_ACCESSDENIED || hr == static_cast<HRESULT>(0x80240044)) throw std::runtime_error("admin");
        check(hr, "Windows Update");
    }

private:
    std::mutex mu_;
    std::map<std::string, com_ptr<IUpdate>> cache_;   // the last search's updates, by id

    static com_ptr<IUpdateSession> session() {
        win::com_thread();
        auto ses = winrt::create_instance<IUpdateSession>(__uuidof(UpdateSession));
        Bstr app(L"Orbit");
        ses->put_ClientApplicationID(app.b);
        return ses;
    }
};

std::mutex g_mu;
std::shared_ptr<WuBackend> g_wu;
std::shared_ptr<System> g_sys;

// ---------------------------------------------------------------- WMI (restore points)
com_ptr<IWbemServices> wmi_default() {
    win::com_thread();
    auto loc = winrt::create_instance<IWbemLocator>(CLSID_WbemLocator);
    com_ptr<IWbemServices> svc;
    Bstr ns(L"ROOT\\DEFAULT");
    HRESULT hr = loc->ConnectServer(ns.b, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.put());
    if (FAILED(hr)) throw std::runtime_error("couldn't reach System Restore (" + hex32(hr) + ")");
    CoSetProxyBlanket(svc.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                      RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    return svc;
}

long long latest_restore_point(IWbemServices* svc) {
    Bstr wql(L"WQL"), q(L"SELECT SequenceNumber FROM SystemRestore");
    com_ptr<IEnumWbemClassObject> en;
    if (FAILED(svc->ExecQuery(wql.b, q.b, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, en.put())) || !en)
        return -1;
    CoSetProxyBlanket(en.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                      RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    long long best = -1;
    for (;;) {
        com_ptr<IWbemClassObject> obj;
        ULONG got = 0;
        if (en->Next(WBEM_INFINITE, 1, obj.put(), &got) != WBEM_S_NO_ERROR || !got) break;
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(obj->Get(L"SequenceNumber", 0, &v, nullptr, nullptr))) {
            VARIANT n;
            VariantInit(&n);
            if (SUCCEEDED(VariantChangeType(&n, &v, 0, VT_I8))) best = std::max<long long>(best, n.llVal);
        }
        VariantClear(&v);
    }
    return best;
}

// SystemRestore.<method>(args): its ReturnValue, or the call's own error.
long restore_method(IWbemServices* svc, const wchar_t* method, const std::vector<std::pair<const wchar_t*, VARIANT>>& args) {
    Bstr cls_name(L"SystemRestore");
    com_ptr<IWbemClassObject> cls, in_def, in, out;
    HRESULT hr = svc->GetObject(cls_name.b, 0, nullptr, cls.put(), nullptr);
    if (SUCCEEDED(hr)) hr = cls->GetMethod(method, 0, in_def.put(), nullptr);
    if (SUCCEEDED(hr)) hr = in_def->SpawnInstance(0, in.put());
    for (auto& [name, value] : args)
        if (SUCCEEDED(hr)) hr = in->Put(name, 0, const_cast<VARIANT*>(&value), 0);
    Bstr m(method);
    if (SUCCEEDED(hr)) hr = svc->ExecMethod(cls_name.b, m.b, 0, nullptr, in.get(), out.put(), nullptr);
    if (FAILED(hr)) return hr;
    VARIANT rv;
    VariantInit(&rv);
    long code = 0;
    if (out && SUCCEEDED(out->Get(L"ReturnValue", 0, &rv, nullptr, nullptr))) {
        VARIANT n;
        VariantInit(&n);
        if (SUCCEEDED(VariantChangeType(&n, &rv, 0, VT_I4))) code = n.lVal;
    }
    VariantClear(&rv);
    return code;
}

constexpr wchar_t kSrKey[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\SystemRestore";
constexpr wchar_t kFreq[] = L"SystemRestorePointCreationFrequency";

std::wstring system_drive() {
    std::wstring d = fs::env_or(L"SystemDrive", L"C:");
    if (d.empty() || d.back() != L'\\') d += L'\\';
    return d;
}

}  // namespace

// ---------------------------------------------------------------- devices
std::string problem_text(unsigned code) {
    static const std::map<unsigned, const char*> words = {
        {1, "Not set up correctly"},
        {3, "Its driver may be damaged, or memory is low"},
        {10, "Can't start"},
        {12, "Not enough free resources for it"},
        {14, "Needs a restart to work"},
        {18, "Its driver needs reinstalling"},
        {19, "Its settings in the registry are damaged"},
        {21, "Windows is removing it"},
        {22, "Turned off in Device Manager"},
        {24, "Not present, not working, or not fully installed"},
        {28, "No driver installed"},
        {29, "Turned off by the PC's firmware"},
        {31, "Windows can't load its drivers"},
        {32, "Its driver service is turned off"},
        {37, "Its driver can't start up"},
        {38, "An earlier copy of its driver is still loaded"},
        {39, "Its driver is damaged or missing"},
        {40, "Its driver's registry entry is missing or wrong"},
        {41, "Its driver loaded but the device wasn't found"},
        {43, "Stopped by Windows after it reported a problem"},
        {45, "Not connected"},
        {47, "Prepared for safe removal"},
        {48, "Its driver is blocked for known problems"},
        {52, "Its driver's signature can't be checked"},
        {54, "Failed, and is being reset"},
    };
    auto it = words.find(code);
    return std::string(it == words.end() ? "A problem" : it->second) + " (code " + std::to_string(code) + ")";
}

std::string driver_kind(const std::string& klass) {
    static const std::map<std::string, const char*> names = {
        {"net", "Network"}, {"display", "Display"}, {"media", "Audio"}, {"audioendpoint", "Audio"}, {"hidclass", "Input"},
        {"keyboard", "Input"}, {"mouse", "Input"}, {"system", "System"}, {"usb", "USB"}, {"bluetooth", "Bluetooth"},
        {"scsiadapter", "Storage"}, {"hdc", "Storage"}, {"diskdrive", "Storage"}, {"monitor", "Monitor"},
        {"camera", "Camera"}, {"image", "Camera"}, {"printer", "Printer"}, {"firmware", "Firmware"},
        {"softwarecomponent", "Software component"}, {"extension", "Extension"}, {"biometric", "Biometric"},
        {"sensor", "Sensor"}, {"otherhardware", "Other hardware"}, {"smartcardreader", "Card reader"},
        {"volume", "Storage"}, {"volumesnapshot", "Storage"}, {"cdrom", "Storage"}, {"processor", "Processor"},
        {"softwaredevice", "Software device"}, {"printqueue", "Printer"}, {"computer", "System"},
        {"securitydevices", "Security"}, {"ports", "Ports"}, {"battery", "Battery"}, {"wpd", "Portable device"},
        {"usbdevice", "USB"}, {"audioprocessingobject", "Audio"}};
    std::string raw = klass;
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back()))) raw.pop_back();
    raw.erase(0, std::min(raw.size(), raw.find_first_not_of(" \t\r\n")));
    std::string key;
    for (char c : lower(raw))
        if (c >= 'a' && c <= 'z') key += c;
    if (auto it = names.find(key); it != names.end()) return it->second;
    if (raw.empty()) return "Driver";
    bool has_upper = false, has_lower = false;
    for (char c : raw) {
        has_upper = has_upper || std::isupper(static_cast<unsigned char>(c));
        has_lower = has_lower || std::islower(static_cast<unsigned char>(c));
    }
    if (has_upper && !has_lower) {   // 'RAZER DEVICE' -> 'Razer device' (str.capitalize)
        std::string out = lower(raw);
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
        return out;
    }
    return raw;
}

std::vector<long long> full_version(const std::string& v) {
    std::vector<long long> out;
    for (size_t i = 0; i < v.size() && out.size() < 4;) {
        if (!std::isdigit(static_cast<unsigned char>(v[i]))) {
            ++i;
            continue;
        }
        long long n = 0;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
            n = std::min<long long>(n * 10 + (v[i] - '0'), 1'000'000'000'000LL);
            ++i;
        }
        out.push_back(n);
    }
    return out;
}

std::vector<long long> version3(const std::string& v) {
    auto out = full_version(v);
    if (out.size() > 3) out.resize(3);
    return out;
}

Json installed() {
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) throw std::runtime_error("Windows didn't list the devices (error " + std::to_string(GetLastError()) + ")");
    Json out = Json::array();
    SP_DEVINFO_DATA d{sizeof d};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
        std::string name = prop_text(set, d, DEVPKEY_Device_DeviceDesc);
        if (name.empty()) continue;
        Json hw = prop_list(set, d, DEVPKEY_Device_HardwareIds);
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, d.DevInst, 0) != CR_SUCCESS || !(status & DN_HAS_PROBLEM)) problem = 0;
        Json e = {{"DeviceName", name},
                  {"DeviceClass", upper_invariant(prop_text(set, d, DEVPKEY_Device_Class))},
                  {"Manufacturer", prop_text(set, d, DEVPKEY_Device_Manufacturer)},
                  {"DriverProviderName", prop_text(set, d, DEVPKEY_Device_DriverProvider)},
                  {"DriverVersion", prop_text(set, d, DEVPKEY_Device_DriverVersion)},
                  {"DeviceID", prop_text(set, d, DEVPKEY_Device_InstanceId)},
                  {"HardWareID", hw.empty() ? "" : hw[0].get<std::string>()},
                  {"InfName", prop_text(set, d, DEVPKEY_Device_DriverInfPath)},
                  {"DriverDate", prop_date(set, d, DEVPKEY_Device_DriverDate)},
                  {"FriendlyName", prop_text(set, d, DEVPKEY_Device_FriendlyName)},
                  {"HardwareIds", hw},
                  {"CompatibleIds", prop_list(set, d, DEVPKEY_Device_CompatibleIds)},
                  {"Problem", problem},
                  {"ProblemText", problem ? problem_text(problem) : ""}};
        out.push_back(std::move(e));
    }
    SetupDiDestroyDeviceInfoList(set);
    std::vector<Json> v(out.begin(), out.end());
    std::stable_sort(v.begin(), v.end(), [](const Json& a, const Json& b) {
        std::wstring x = fs::wide(a["DeviceName"].get<std::string>()), y = fs::wide(b["DeviceName"].get<std::string>());
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, x.c_str(), static_cast<int>(x.size()), y.c_str(),
                               static_cast<int>(y.size()), nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });
    return Json(v);
}

// ---------------------------------------------------------------- Windows Update
WuBackend& wu() {
    std::lock_guard lock(g_mu);
    if (!g_wu) g_wu = std::make_shared<RealWu>();
    return *g_wu;
}

void set_wu(std::shared_ptr<WuBackend> b) {
    std::lock_guard lock(g_mu);
    g_wu = std::move(b);
}

std::string wu_result_text(int code) {
    switch (code) {
        case 0: return "Not started";
        case 1: return "In progress";
        case 2: return "Succeeded";
        case 3: return "Succeeded with errors";
        case 4: return "Failed";
        case 5: return "Aborted";
        default: return std::to_string(code);
    }
}

std::string wu_error_text(long hr) {
    switch (static_cast<unsigned long>(hr)) {
        case 0x80240044: return "installing drivers needs administrator rights";
        case 0x80070005: return "access denied (administrator rights needed)";
        case 0x8024402C: case 0x80072EE7: case 0x80072EFD: case 0x80072EFE: case 0x80072F8F:
            return "no connection to Windows Update (check the internet connection)";
        case 0x8024401C: case 0x80244022: case 0x80072EE2: return "Windows Update's server didn't answer in time";
        case 0x80240022: return "every driver failed to install";
        case 0x8024001E: return "Windows Update is shutting down";
        case 0x80240016: return "Windows Update is busy with another install; try again when it's finished";
        case 0x80240017: return "that driver doesn't apply to this PC any more";
        case 0x8024000B: return "stopped";
        case 0x80070422: return "the Windows Update service is turned off";
        case 0x80240020: return "Windows Update needs someone signed in";
        case 0x80246007: return "the driver hasn't downloaded";
        case 0x80240032: return "Windows Update didn't understand the search";
        case 0x8024500C: case 0x8024002E: return "Windows Update is blocked by a policy on this PC";
        default: return "error " + hex32(hr);
    }
}

// ---------------------------------------------------------------- the PC
System& sys() {
    std::lock_guard lock(g_mu);
    if (!g_sys) g_sys = std::make_shared<System>();
    return *g_sys;
}

void set_sys(std::shared_ptr<System> s) {
    std::lock_guard lock(g_mu);
    g_sys = std::move(s);
}

bool System::protection_on() {
    const std::wstring spp = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\SPP\\Clients";
    if (win::reg_key_exists(L"HKLM", spp, L"")) {   // readable as administrator: the protected volumes
        auto v = win::reg_get(L"HKLM", spp, L"{09F7EDC5-294E-4180-AF6A-FB0E6A0E9513}", L"");
        if (!v || v->type != REG_MULTI_SZ) return false;
        wchar_t vol[MAX_PATH]{};
        if (!GetVolumeNameForVolumeMountPointW(system_drive().c_str(), vol, MAX_PATH)) return true;
        std::wstring want = fs::py_lower(std::wstring(vol).substr(4, 44));   // "Volume{guid}"
        std::wstring all(reinterpret_cast<const wchar_t*>(v->data.data()), v->data.size() / sizeof(wchar_t));
        return fs::py_lower(all).find(want) != std::wstring::npos;
    }
    auto policy = win::reg_get(L"HKLM", L"SOFTWARE\\Policies\\Microsoft\\Windows NT\\SystemRestore", L"DisableSR", L"");
    if (policy && policy->type == REG_DWORD && policy->data.size() >= 4 && policy->data[0]) return false;
    auto interval = win::reg_get(L"HKLM", kSrKey, L"RPSessionInterval", L"");
    return !(interval && interval->type == REG_DWORD && interval->data.size() >= 4 && !interval->data[0] && !interval->data[1] &&
             !interval->data[2] && !interval->data[3]);
}

RestoreResult System::create_restore_point(const std::string& name) {
    try {
        auto svc = wmi_default();
        long long before = latest_restore_point(svc.get());
        // Windows skips a new restore point when one was made in the last 24 hours; that limit is lifted
        // for this one call and the old value put back.
        auto old = win::reg_get(L"HKLM", kSrKey, kFreq, L"");
        std::vector<std::uint8_t> zero(4, 0);
        win::reg_set(L"HKLM", kSrKey, kFreq, REG_DWORD, zero, L"");
        VARIANT desc, type, event;
        VariantInit(&desc);
        desc.vt = VT_BSTR;
        desc.bstrVal = SysAllocString(fs::wide(name).c_str());
        VariantInit(&type);
        type.vt = VT_I4;
        type.lVal = 12;   // MODIFY_SETTINGS
        VariantInit(&event);
        event.vt = VT_I4;
        event.lVal = 100;   // BEGIN_SYSTEM_CHANGE
        long rc = restore_method(svc.get(), L"CreateRestorePoint", {{L"Description", desc}, {L"RestorePointType", type}, {L"EventType", event}});
        VariantClear(&desc);
        if (old)
            win::reg_set(L"HKLM", kSrKey, kFreq, old->type, old->data, L"");
        else
            win::reg_delete_value(L"HKLM", kSrKey, kFreq, L"");
        if (rc == ERROR_SERVICE_DISABLED || rc == static_cast<long>(0x80070422) || rc == static_cast<long>(0x80042306))
            return {"off", "System Protection is turned off for the system drive."};
        if (rc == static_cast<long>(WBEM_E_ACCESS_DENIED) || rc == E_ACCESSDENIED || rc == ERROR_ACCESS_DENIED)
            return {"error", "Making a restore point needs administrator rights."};
        if (rc != 0) return {"error", "System Restore answered with error " + hex32(rc) + "."};
        if (latest_restore_point(svc.get()) == before) return {"skipped", "Windows didn't create one (System Protection may be off)."};
        SYSTEMTIME t;
        GetLocalTime(&t);
        return {"created", std::format("{:02}:{:02}", t.wHour, t.wMinute)};
    } catch (const winrt::hresult_error& e) {
        return {"error", "couldn't reach System Restore (" + hex32(e.code()) + ")"};
    } catch (const std::exception& e) {
        return {"error", e.what()};
    }
}

std::pair<bool, std::string> System::enable_protection() {
    try {
        auto svc = wmi_default();
        VARIANT drive;
        VariantInit(&drive);
        drive.vt = VT_BSTR;
        drive.bstrVal = SysAllocString(system_drive().c_str());
        long rc = restore_method(svc.get(), L"Enable", {{L"Drive", drive}});
        VariantClear(&drive);
        if (rc == 0) return {true, ""};
        if (rc == static_cast<long>(WBEM_E_ACCESS_DENIED) || rc == E_ACCESSDENIED || rc == ERROR_ACCESS_DENIED)
            return {false, "that needs administrator rights"};
        return {false, "error " + hex32(rc)};
    } catch (const winrt::hresult_error& e) {
        return {false, "error " + hex32(e.code())};
    } catch (const std::exception& e) {
        return {false, e.what()};
    }
}

std::pair<bool, std::string> System::export_driver(const std::string& inf, const std::wstring& folder) {
    try {
        auto r = run_cmd({"pnputil", "/export-driver", inf, fs::utf8(folder)}, std::chrono::minutes(10));
        bool any = !fs::glob_names(folder, L"*.inf").empty();
        std::string why = r.err.empty() ? r.out : r.err;
        while (!why.empty() && std::isspace(static_cast<unsigned char>(why.back()))) why.pop_back();
        return {r.exit_code == 0 && any, cut(why, 200)};
    } catch (const std::exception& e) {
        return {false, e.what()};
    }
}

std::tuple<bool, bool, std::string> System::force_driver(const std::string& hwid, const std::wstring& inf) {
    BOOL reboot = FALSE;
    if (UpdateDriverForPlugAndPlayDevicesW(nullptr, fs::wide(hwid).c_str(), inf.c_str(), INSTALLFLAG_FORCE, &reboot))
        return {true, reboot != FALSE, ""};
    DWORD err = GetLastError();
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0,
                   reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring text = msg ? msg : L"error " + std::to_wstring(err);
    LocalFree(msg);
    while (!text.empty() && std::iswspace(text.back())) text.pop_back();
    return {false, false, (err == ERROR_NO_SUCH_DEVINST ? "nodevice:" : "") + fs::utf8(text)};
}

void System::open(const std::wstring& file) {
    auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (r <= 32) throw std::runtime_error("Windows couldn't open " + fs::utf8(fs::basename(file)) + " (error " + std::to_string(r) + ")");
}

std::wstring System::amd_installed_version() {
    const std::wstring cls = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    std::wstring best;
    int seen = 0;
    for (auto& sub : win::reg_subkeys(L"HKLM", cls, L"")) {
        if (++seen > 64) break;
        auto v = win::reg_get(L"HKLM", cls + L"\\" + sub, L"RadeonSoftwareVersion", L"");
        if (!v) continue;
        std::wstring text = win::reg_string(*v);
        if (full_version(fs::utf8(text)) > full_version(fs::utf8(best))) best = text;
    }
    return best;
}

// ---------------------------------------------------------------- matching
Json devices_for_updates(const Json& installed, const Json& updates) {
    Json out = Json::array();
    auto add = [&](const Json& d) {
        for (auto& x : out)
            if (x["DeviceID"] == d["DeviceID"]) return;
        out.push_back(d);
    };
    for (auto& u : updates) {
        const std::string dev = s(u, "device"), hwid = lower(s(u, "hwid")), model = lower(s(u, "model"));
        const Json* hit = nullptr;
        for (auto& d : installed)
            if (!dev.empty() && s(d, "DeviceID") == dev) hit = &d;
        if (!hit && !hwid.empty()) {   // Windows installs it on every device with that ID
            for (auto& d : installed)
                if (id_in(d.value("HardwareIds", Json::array()), hwid) || id_in(d.value("CompatibleIds", Json::array()), hwid)) {
                    if (!hit) hit = &d;
                    add(d);
                }
        }
        if (!hit && !model.empty())
            for (auto& d : installed) {
                std::string n = lower(s(d, "DeviceName"));
                while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
                if (n == model) {
                    hit = &d;
                    break;
                }
            }
        if (hit) add(*hit);
    }
    return out;
}

void attach_devices(Json& updates, const Json& installed) {
    for (auto& u : updates) {
        Json one = Json::array({u});
        Json found = devices_for_updates(installed, one);
        if (found.empty()) continue;
        u["device"] = found[0]["DeviceID"];
        if (s(u, "installed").empty()) u["installed"] = found[0]["DriverVersion"];
    }
}

// ---------------------------------------------------------------- backups and roll back
std::wstring driver_backups_dir() {
    const auto base = settings_path();
    std::filesystem::path dir = (base ? base->parent_path() : std::filesystem::temp_directory_path()) / L"Backups" / L"Drivers";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

Json backup_drivers(const Json& devices, const Log& log, int keep_days) {
    namespace stdfs = std::filesystem;
    const std::wstring root = driver_backups_dir();
    const auto cutoff = std::chrono::file_clock::now() - std::chrono::hours(24) * keep_days;
    std::error_code ec;
    for (auto& entry : stdfs::directory_iterator(root, ec)) {
        std::error_code e2;
        if (entry.is_directory(e2) && entry.last_write_time(e2) < cutoff && !e2) stdfs::remove_all(entry.path(), e2);
    }
    static const std::regex oem(R"(oem\d+\.inf)", std::regex::icase);
    static const std::regex unsafe(R"([^A-Za-z0-9._-]+)");
    Json saved = Json::array();
    std::map<std::string, std::string> done;   // inf (lower) -> folder: one export per driver package
    for (auto& d : devices) {
        std::string inf = s(d, "InfName"), hwid = s(d, "HardWareID");
        while (!inf.empty() && std::isspace(static_cast<unsigned char>(inf.back()))) inf.pop_back();
        if (!std::regex_match(inf, oem) || hwid.empty()) continue;
        const std::string name = s(d, "DeviceName"), version = s(d, "DriverVersion");
        auto record = [&](const std::string& folder) {
            saved.push_back({{"device", name}, {"device_id", s(d, "DeviceID")}, {"hwid", hwid},
                             {"hwids", d.value("HardwareIds", Json::array())}, {"version", version}, {"folder", folder}});
            log("Backed up the current driver of " + name + " (" + version + ").");
        };
        if (auto it = done.find(lower(inf)); it != done.end()) {
            record(it->second);
            continue;
        }
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::string safe = std::regex_replace(name.empty() ? "device" : name, unsafe, "_").substr(0, 60);
        std::wstring folder = fs::join(root, fs::wide(std::format("{:04}{:02}{:02}-{:02}{:02}{:02}_", t.wYear, t.wMonth, t.wDay,
                                                                  t.wHour, t.wMinute, t.wSecond) + safe));
        stdfs::create_directories(folder, ec);   // pnputil needs the folder to exist
        auto [ok, why] = sys().export_driver(inf, folder);
        if (ok) {
            done[lower(inf)] = fs::utf8(folder);
            record(fs::utf8(folder));
        } else {
            stdfs::remove_all(folder, ec);
            log("Couldn't back up the driver of " + name + ": " + why);
        }
    }
    return saved;
}

std::pair<bool, std::string> rollback_drivers(const Json& backups) {
    std::vector<std::string> done, errors;
    bool reboot_any = false;
    std::set<std::pair<std::string, std::string>> seen;   // one package forced once per ID: it reaches every such device
    for (auto& b : backups.is_array() ? backups : Json::array()) {
        const std::string device = s(b, "device");
        if (!seen.insert({lower(s(b, "folder")), lower(s(b, "hwid"))}).second) continue;
        auto infs = fs::glob_names(fs::wide(s(b, "folder")), L"*.inf");
        std::sort(infs.begin(), infs.end());
        if (s(b, "folder").empty() || infs.empty()) {
            errors.push_back(device + ": the backup is gone");
            continue;
        }
        const std::wstring inf = fs::join(fs::wide(s(b, "folder")), infs[0]);
        std::vector<std::string> ids = {s(b, "hwid")};
        for (auto& h : b.value("hwids", Json::array()))
            if (h.is_string() && h.get<std::string>() != ids[0]) ids.push_back(h.get<std::string>());
        bool ok = false, reboot = false;
        std::string err;
        for (auto& id : ids) {   // the first ID the device still answers to
            std::tie(ok, reboot, err) = sys().force_driver(id, inf);
            if (ok || err.rfind("nodevice:", 0) != 0) break;
        }
        if (err.rfind("nodevice:", 0) == 0) err.erase(0, 9);
        if (ok) {
            done.push_back(device + " is back on " + s(b, "version"));
            reboot_any = reboot_any || reboot;
        } else {
            errors.push_back(device + ": Windows refused (" + err + ")");
        }
    }
    std::string msg;
    for (auto& part : done) msg += (msg.empty() ? "" : "; ") + part;
    for (auto& part : errors) msg += (msg.empty() ? "" : "; ") + part;
    if (reboot_any) msg += ". Restart the PC to finish.";
    return {errors.empty() && !done.empty(), msg.empty() ? "Nothing to roll back." : msg};
}

// ---------------------------------------------------------------- the scan
Json scan(const Step& step, const std::atomic<bool>* cancel, const Log& log) {
    Json result = {{"installed", Json::array()}, {"updates", Json::array()}, {"hidden", Json::array()}, {"problems", Json::array()},
                   {"errors", Json::array()}, {"steps", Json::object()}, {"aborted", false}};
    auto mark = [&](const std::string& key, const std::string& text, const std::string& kind) {
        result["steps"][key] = Json::array({text, kind});
        if (step) step(key, text, kind);
    };
    auto stopped = [&] { return cancel && cancel->load(); };
    Json installed_list = Json::array();
    log("Reading installed drivers...");
    try {
        installed_list = sys().devices();
        log("Found " + std::to_string(installed_list.size()) + " installed drivers.");
        mark("installed", grouped(installed_list.size()) + " found", "");
    } catch (const std::exception& e) {
        result["errors"].push_back(std::string("Could not read installed drivers: ") + e.what());
        mark("installed", "error", "bad");
    }
    result["installed"] = installed_list;
    if (stopped()) {
        result["aborted"] = true;
        return result;
    }

    // The makers are asked while Windows Update searches (Python: one after another, after it).
    const bool win11 = windows11();
    auto run = [](auto fn) {
        std::packaged_task<Json()> task(std::move(fn));
        auto fut = task.get_future();
        std::thread(std::move(task)).detach();   // Stop doesn't wait for a slow web site
        return fut;
    };
    std::string ids_text;
    for (auto& d : installed_list) {
        ids_text += upper(s(d, "HardWareID")) + " " + upper(s(d, "DeviceID")) + " ";
        for (auto& h : d.value("HardwareIds", Json::array()))
            if (h.is_string()) ids_text += upper(h.get<std::string>()) + " ";
    }
    const bool has_intel = ids_text.find("VEN_8086") != std::string::npos || ids_text.find("VID_8087") != std::string::npos;
    const Json wifi_adapters = find_intel_wifi(installed_list), nv_gpus = find_nvidia_gpus(installed_list),
               amd_gpus = find_amd_gpus(installed_list);
    auto intel_f = run([has_intel, wifi = wifi_adapters] {
        Json r = {{"catalog", nullptr}, {"error", ""}, {"wifi", nullptr}, {"wifi_error", ""}, {"blocked", false}};
        if (has_intel) {
            try {
                r["catalog"] = fetch_intel_catalog();
            } catch (const std::exception& e) {
                r["error"] = e.what();
            }
        }
        if (!wifi.empty()) {
            try {
                r["wifi"] = intel_latest_wifi(r["catalog"].is_array() ? r["catalog"] : Json::array());
            } catch (const IntelBlocked& e) {
                r["wifi_error"] = e.what();
                r["blocked"] = true;
            } catch (const std::exception& e) {
                r["wifi_error"] = e.what();
            }
        }
        return r;
    });
    auto nv_f = run([name = nv_gpus.empty() ? std::string() : s(nv_gpus[0], "DeviceName"), win11] {
        if (name.empty()) return Json();
        try {
            return Json{{"info", fetch_nvidia_latest(name, win11)}};
        } catch (const std::exception& e) {
            return Json{{"error", e.what()}};
        }
    });
    auto amd_f = run([any = !amd_gpus.empty()] {
        if (!any) return Json();
        Json r = {{"have", fs::utf8(sys().amd_installed_version())}};
        try {
            r["info"] = fetch_amd_latest();
        } catch (const std::exception& e) {
            r["error"] = e.what();
        }
        return r;
    });

    log("Checking Windows Update for driver updates...");
    Json updates = Json::array();
    try {
        Json all = wu().search(cancel);
        for (auto& u : all) (u.value("hidden", false) ? result["hidden"] : updates).push_back(u);
        size_t k = updates.size();
        mark("wu", k ? plural(k, "update") : "none needed", k ? "warn" : "good");
    } catch (const Stopped&) {
        result["aborted"] = true;
        return result;
    } catch (const std::exception& e) {
        std::string msg = std::string("Windows Update search failed: ") + e.what() +
                          "\nCheck your internet connection and that the 'Windows Update' service is running and not blocked by a policy.";
        result["errors"].push_back(msg);
        log("ERROR: " + msg);
        mark("wu", "error", "bad");
    }
    auto wait = [&](std::future<Json>& f) -> std::optional<Json> {
        while (f.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready)
            if (stopped()) return std::nullopt;
        return f.get();
    };
    auto models = [&] {
        std::vector<std::string> m;
        for (auto& u : updates) m.push_back(lower(s(u, "model")));
        return m;
    };
    auto has = [](const std::vector<std::string>& list, const std::string& v) { return std::find(list.begin(), list.end(), v) != list.end(); };
    const std::string dot = " \xC2\xB7 ";

    // Intel: every Intel device against Intel's catalog, then the Wi-Fi package.
    auto intel = wait(intel_f);
    if (!intel) {
        result["aborted"] = true;
        return result;
    }
    if (!has_intel) {
        mark("intel", "no Intel devices", "");
    } else {
        log("Checking Intel's driver catalog...");
        std::string err = s(*intel, "error");
        Json found;
        if (err.empty()) {
            try {
                found = intel_catalog_updates(installed_list, (*intel)["catalog"], win11);
            } catch (const std::exception& e) {
                err = e.what();
            }
        }
        if (!err.empty()) {
            log("Intel check failed: " + err);
            mark("intel", "couldn't check", "bad");
        } else {
            auto wu_models = models();
            size_t added = 0;
            for (auto& f : found) {
                log("Intel: " + s(f, "device") + " has " + s(f, "have") + ", Intel offers " + s(f, "version") + " (" + s(f, "name") + " " +
                    s(f, "package") + ")");
                if (has(wu_models, lower(s(f, "device")))) continue;
                updates.push_back({{"id", "intel:" + s(f, "device") + ":" + s(f, "version")}, {"source", "intel"}, {"vendor", f},
                                   {"installed", s(f, "have")},
                                   {"title", "Intel - " + (s(f, "klass").empty() ? std::string("Driver") : driver_kind(s(f, "klass"))) + " - " + s(f, "version")},
                                   {"manufacturer", "Intel"}, {"model", s(f, "device")}, {"klass", s(f, "klass")}, {"date", s(f, "date")},
                                   {"size", s(f, "size")}, {"note", "installed " + s(f, "have") + dot + "from Intel"},
                                   {"device", s(f, "device_id")}});
                ++added;
            }
            mark("intel", added ? plural(added, "update") : "up to date", added ? "warn" : "good");
        }
        if (!wifi_adapters.empty()) {
            const Json& latest = (*intel)["wifi"];
            if (latest.is_object()) {
                log("Intel's latest Wi-Fi package: " + s(latest, "version"));
                auto offered = models();
                for (auto& a : wifi_adapters) {
                    std::string name = s(a, "DeviceName");
                    if (name.empty()) name = "Intel Wi-Fi adapter";
                    const std::string have = s(a, "DriverVersion");
                    if (have.empty() || version3(have) >= version3(s(latest, "version")) || has(offered, lower(name))) continue;
                    log("Intel Wi-Fi: " + name + " has " + have + ", Intel's package is " + s(latest, "version"));
                    updates.push_back({{"id", "intelwifi:" + name + ":" + s(latest, "version")}, {"source", "intelwifi"}, {"vendor", latest},
                                       {"installed", have}, {"title", "Intel - Net - " + s(latest, "version")}, {"manufacturer", "Intel"},
                                       {"model", name}, {"klass", "Net"}, {"date", s(a, "DriverDate")}, {"size", s(latest, "size")},
                                       {"note", "installed " + have + dot + "Intel's Wi-Fi package"}, {"device", s(a, "DeviceID")}});
                    offered.push_back(lower(name));
                }
            } else if ((*intel)["blocked"].get<bool>()) {
                log(s(*intel, "wifi_error") + " - the Wi-Fi driver couldn't be compared this time.");
            } else {
                log("Intel Wi-Fi check failed: " + s(*intel, "wifi_error"));
            }
        }
    }

    // NVIDIA
    auto nv = wait(nv_f);
    if (!nv) {
        result["aborted"] = true;
        return result;
    }
    if (nv_gpus.empty()) {
        mark("nvidia", "no NVIDIA card", "");
    } else {
        const Json& gpu = nv_gpus[0];
        std::string name = s(gpu, "DeviceName");
        if (name.empty()) name = "NVIDIA graphics";
        const std::string have = nvidia_version(s(gpu, "DriverVersion"));
        log("Checking NVIDIA for the latest " + name + " driver (installed: " + (have.empty() ? "unknown" : have) + ")...");
        if (nv->contains("error")) {
            log("NVIDIA check failed: " + s(*nv, "error"));
            mark("nvidia", "couldn't check", "bad");
        } else {
            const Json& info = (*nv)["info"];
            log("NVIDIA's latest driver for " + name + ": " + s(info, "version") + " (" + (s(info, "date").empty() ? "no date" : s(info, "date")) + ")");
            bool on_wu = false;
            for (auto& u : updates)
                on_wu = on_wu || (lower(s(u, "manufacturer")).find("nvidia") != std::string::npos && driver_kind(s(u, "klass")) == "Display");
            if (!have.empty() && version3(s(info, "version")) <= version3(have)) {
                mark("nvidia", "up to date", "good");
            } else if (on_wu) {
                mark("nvidia", "on Windows Update", "warn");
            } else {
                updates.push_back({{"id", "nvidia:" + s(info, "version")}, {"source", "nvidia"}, {"vendor", info}, {"installed", have},
                                   {"title", "NVIDIA - Display - " + s(info, "version")}, {"manufacturer", "NVIDIA"}, {"model", name},
                                   {"klass", "Display"}, {"date", s(info, "date")}, {"size", s(info, "size")},
                                   {"note", have.empty() ? std::string("from NVIDIA") : "installed " + have + dot + "from NVIDIA"},
                                   {"device", s(gpu, "DeviceID")}});
                mark("nvidia", s(info, "version") + " available", "warn");
            }
        }
    }

    // AMD
    auto amd = wait(amd_f);
    if (!amd) {
        result["aborted"] = true;
        return result;
    }
    if (amd_gpus.empty()) {
        mark("amd", "no AMD card", "");
    } else {
        std::string name = s(amd_gpus[0], "DeviceName");
        if (name.empty()) name = "AMD Radeon graphics";
        const std::string have = s(*amd, "have");
        log("Checking AMD for the latest Adrenalin driver (installed: " + (have.empty() ? "unknown" : have) + ")...");
        if (amd->contains("error")) {
            log("AMD check failed: " + s(*amd, "error"));
            mark("amd", "couldn't check", "bad");
        } else {
            const Json& info = (*amd)["info"];
            log("AMD's latest Adrenalin driver: " + s(info, "version") + " (" + s(info, "date") + ")");
            static const std::regex amd_re(R"(\bamd\b|advanced micro|\bati\b)", std::regex::icase);
            bool on_wu = false;
            for (auto& u : updates)
                on_wu = on_wu || (std::regex_search(s(u, "manufacturer"), amd_re) && driver_kind(s(u, "klass")) == "Display");
            if (!have.empty() && full_version(s(info, "version")) <= full_version(have)) {
                mark("amd", "up to date", "good");
            } else if (on_wu) {
                mark("amd", "on Windows Update", "warn");
            } else {
                updates.push_back({{"id", "amd:" + s(info, "version")}, {"source", "amd"}, {"vendor", info}, {"installed", have},
                                   {"title", "AMD - Display - Adrenalin " + s(info, "version")}, {"manufacturer", "AMD"}, {"model", name},
                                   {"klass", "Display"}, {"date", s(info, "date")}, {"size", "about 50 MB (setup)"},
                                   {"note", have.empty() ? std::string("from AMD") : "installed " + have + dot + "from AMD"},
                                   {"device", s(amd_gpus[0], "DeviceID")}});
                mark("amd", s(info, "version") + " available", "warn");
            }
        }
    }

    attach_devices(updates, installed_list);
    attach_devices(result["hidden"], installed_list);
    for (auto& d : installed_list) {
        if (!d.value("Problem", 0)) continue;
        Json p = d;
        p["fix"] = "";
        for (auto& u : updates)
            if (s(u, "device") == s(d, "DeviceID")) {
                p["fix"] = u["id"];
                break;
            }
        result["problems"].push_back(p);
    }
    result["updates"] = updates;
    return result;
}

// ---------------------------------------------------------------- installing
InstallReport install(const Json& updates, const Json& installed_list, const InstallOptions& opt,
                      const std::function<void(const std::string& id, const std::string& text, double frac)>& progress,
                      const std::atomic<bool>* cancel, const Log& log) {
    InstallReport rep;
    auto say = [&](const std::string& id, const std::string& text, double frac) {
        if (progress) progress(id, text, frac);
    };
    std::vector<std::string> wu_ids;
    Json vendors = Json::array();
    for (auto& u : updates) {
        if (s(u, "source").empty() || s(u, "source") == "wu")
            wu_ids.push_back(s(u, "id"));
        else
            vendors.push_back(u);
    }
    std::string restore_status;
    if (opt.restore_point) {
        log("Creating restore point...");
        say("", "Creating a restore point...", 0.02);
        RestoreResult r = sys().create_restore_point(kRestorePointName);
        if (r.status == "off" && opt.enable_protection) {
            auto [ok, why] = sys().enable_protection();
            log(ok ? "System Protection turned on." : "Couldn't turn on System Protection: " + why);
            if (ok) r = sys().create_restore_point(kRestorePointName);
        }
        restore_status = r.status;
        if (r.status == "created") {
            rep.restore = "Restore point created at " + r.message + ": \"" + kRestorePointName + "\".";
            log(rep.restore + " If a driver causes trouble, System Restore can take the PC back to it.");
        } else {
            rep.restore = "No restore point: " + r.message;
            log(rep.restore);
            rep.stopped_before = true;   // Python asked; here nothing is installed without one when one was asked for
            return rep;
        }
    }
    if (cancel && cancel->load()) {
        rep.stopped_before = true;
        return rep;
    }

    Json backups = Json::array();
    if (opt.backup) {
        log("Backing up the drivers being replaced...");
        say("", "Backing up the drivers being replaced...", 0.06);
        backups = backup_drivers(devices_for_updates(installed_list, updates), log);
    }
    auto devices_of = [&](const Json& u) {
        Json one = Json::array({u});
        std::set<std::string> ids;
        for (auto& d : devices_for_updates(installed_list, one)) ids.insert(s(d, "DeviceID"));
        return ids;
    };
    auto kept_for = [&](const std::set<std::string>& device_ids) {
        Json kept = Json::array();
        for (auto& b : backups)
            if (device_ids.count(s(b, "device_id"))) kept.push_back(b);
        return kept;
    };

    const double wu_share = wu_ids.empty() ? 0.0 : vendors.empty() ? 0.9 : 0.6;
    if (!wu_ids.empty()) {
        for (auto& id : wu_ids) say(id, "Waiting\xE2\x80\xA6", 0.1);
        try {
            rep.wu = wu().install(
                wu_ids,
                [&](const InstallProgress& p) {
                    const bool dl = p.stage == "download";
                    double frac = 0.1 + wu_share * (dl ? 0.4 * p.overall / 100.0 : 0.4 + 0.6 * p.overall / 100.0);
                    if (p.index < wu_ids.size())
                        say(wu_ids[p.index], (dl ? "Downloading " : "Installing ") + std::to_string(p.percent) + "%", frac);
                },
                cancel, log);
        } catch (const Stopped&) {
            log("Stopped before anything was installed.");
            for (auto& id : wu_ids) rep.row_status[id] = Json::array({"failed", "Stopped"});
            rep.stopped_before = vendors.empty();
            return rep;
        } catch (const std::exception& e) {
            log(std::string("ERROR: ") + e.what());
            rep.errors.push_back(std::string("Windows Update: ") + e.what());
            for (auto& id : wu_ids) rep.row_status[id] = Json::array({"failed", "Failed"});
        }
        log("Done: " + std::to_string(rep.wu.ok) + " succeeded, " + std::to_string(rep.wu.failed) + " failed.");
        std::vector<std::string> names;
        std::set<std::string> devices_ok;
        for (auto& u : updates) {
            const std::string id = s(u, "id");
            if (std::find(wu_ids.begin(), wu_ids.end(), id) == wu_ids.end()) continue;
            if (rep.row_status.contains(id)) continue;
            const Json r = rep.wu.results.contains(id) ? rep.wu.results[id] : Json::array({false, "No longer offered"});
            if (r[0].get<bool>()) {
                rep.row_status[id] = Json::array({"ok", "Installed"});
                names.push_back(s(u, "title"));
                for (auto& d : devices_of(u)) devices_ok.insert(d);
            } else {
                std::string text = r[1].get<std::string>();
                rep.row_status[id] = Json::array({"failed", lower(text).rfind("fail", 0) == 0 ? text : "Failed \xC2\xB7 " + text});
            }
        }
        if (!names.empty()) {
            std::string detail;
            for (auto& n : names) detail += (detail.empty() ? "" : "; ") + n;
            Json kept = kept_for(devices_ok);
            Json undo = !kept.empty() ? Json{{"type", "driver"}, {"backups", kept}}
                        : restore_status == "created" ? Json{{"type", "restore"}}
                                                      : Json();
            add_history("Installed " + plural(names.size(), "driver update"), cut(detail, 500), "driver", undo);
        }
    }

    for (size_t n = 0; n < vendors.size(); ++n) {
        const Json& u = vendors[n];
        const std::string id = s(u, "id"), src = s(u, "source");
        const std::string maker = src == "nvidia" ? "NVIDIA" : src == "amd" ? "AMD" : src.rfind("intel", 0) == 0 ? "Intel" : "the maker";
        const Json info = u.value("vendor", Json::object());
        if (cancel && cancel->load()) {
            rep.row_status[id] = Json::array({"failed", "Stopped"});
            continue;
        }
        const double base = 0.1 + wu_share, share = (0.98 - base) / static_cast<double>(vendors.size());
        say(id, "Downloading\xE2\x80\xA6", base + share * static_cast<double>(n));
        int last = -1;
        try {
            log("Downloading " + maker + " " + s(u, "model") + " " + s(info, "version") + " from " + s(info, "url"));
            std::wstring path = download_vendor(
                u,
                [&](std::uint64_t done, std::uint64_t total) {
                    int pct = total ? static_cast<int>(done * 100 / total) : 0;
                    if (pct == last) return;
                    last = pct;
                    say(id, "Downloading " + std::to_string(pct) + "%", base + share * (static_cast<double>(n) + pct / 100.0));
                },
                cancel);
            log("Downloaded and checked " + fs::utf8(path) + ". Starting " + maker + "'s installer...");
            sys().open(path);
            Json kept = kept_for(devices_of(u));
            add_history("Started the " + maker + " driver " + s(info, "version") + " install", s(u, "model"), "driver",
                        kept.empty() ? Json() : Json{{"type", "driver"}, {"backups", kept}});
            ++rep.opened;
            rep.row_status[id] = Json::array({"ok", "Installer opened"});
        } catch (const std::exception& e) {
            log("ERROR: " + maker + " driver download failed: " + e.what());
            rep.errors.push_back(maker + ": " + e.what());
            rep.row_status[id] = Json::array({"failed", std::string(e.what()) == "Stopped" ? "Stopped" : "Download failed"});
        }
    }
    say("", "Done", 1.0);
    return rep;
}

Json hide_updates(const Json& updates, bool hidden) {
    std::vector<std::string> ids, titles;
    std::string first_error;
    for (auto& u : updates) {
        if (!s(u, "source").empty() && s(u, "source") != "wu") continue;
        try {
            wu().set_hidden(s(u, "id"), hidden);
            ids.push_back(s(u, "id"));
            titles.push_back(s(u, "title"));
        } catch (const std::exception& e) {
            if (first_error.empty()) first_error = e.what();
        }
    }
    if (ids.empty() && !first_error.empty()) throw std::runtime_error(first_error);
    std::string detail;
    for (auto& t : titles) detail += (detail.empty() ? "" : "; ") + t;
    Json undo = Json();
    if (hidden && !ids.empty()) {
        undo = {{"type", "wu_hide"}, {"ids", ids}};
        add_history("Hid " + plural(ids.size(), "driver update"), cut(detail, 500), "driver", undo);
    } else if (!ids.empty()) {
        add_history("Offered " + plural(ids.size(), "driver update") + " again", cut(detail, 500), "driver");
    }
    return Json{{"done", ids.size()}, {"error", first_error}, {"undo", undo}};
}

}  // namespace orbit::drivers
