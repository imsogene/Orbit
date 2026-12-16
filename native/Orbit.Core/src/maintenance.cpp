#include "orbit/maintenance.h"

#include <windows.h>
#include <restartmanager.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <winioctl.h>

#include <chrono>
#include <cwctype>
#include <filesystem>
#include <format>
#include <regex>
#include <thread>

#include "orbit/fs.h"
#include "orbit/process.h"
#include "orbit/winutil.h"

#pragma comment(lib, "rstrtmgr.lib")

namespace orbit::maint {
namespace {

using fs::utf8;
using fs::wide;

std::wstring sys32(const wchar_t* exe) {
    wchar_t dir[MAX_PATH]{};
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\" + exe;
}

std::string last_line(const std::string& text) {
    std::string t = text;
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
    auto at = t.find_last_of('\n');
    std::string l = at == std::string::npos ? t : t.substr(at + 1);
    while (!l.empty() && std::isspace(static_cast<unsigned char>(l.front()))) l.erase(0, 1);
    return l;
}

[[noreturn]] void fail(const std::string& what) { throw std::runtime_error(what); }

std::string win_error(DWORD rc) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, rc, 0,
                   reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring t = msg ? msg : L"error " + std::to_wstring(rc);
    LocalFree(msg);
    while (!t.empty() && std::iswspace(t.back())) t.pop_back();
    return utf8(t);
}

// A command whose lines may carry a percentage (sfc, dism, defrag), with Stop.
std::pair<std::uint32_t, std::string> stream(const std::vector<std::string>& args, const Progress& progress, const std::string& doing,
                                            const std::atomic<bool>* cancel, std::chrono::minutes limit = std::chrono::minutes(60)) {
    std::string all;
    auto rc = run_streaming(args, [&](const std::string& raw) {
        std::string line;
        for (char c : raw)
            if (c) line += c;   // (sfc writes UTF-16: its NULs go)
        all += line + "\n";
        if (auto p = percent_in(line); p && progress) progress(*p, doing);
    }, cancel, limit);
    if (cancel && cancel->load()) fail("Stopped");
    return {rc, all};
}

bool enable_privilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) && AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

std::uint64_t free_bytes(const std::wstring& root) {
    ULARGE_INTEGER avail{}, total{}, fr{};
    GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &fr);
    return fr.QuadPart;
}

std::string mb(std::uint64_t bytes) {
    if (bytes >= (1ull << 30)) return std::format("{:.1f} GB", static_cast<double>(bytes) / (1ull << 30));
    return std::to_string(bytes >> 20) + " MB";
}

// ---- the jobs ----
std::string flush_dns() {
    using Fn = BOOL(WINAPI*)();
    HMODULE dll = LoadLibraryW(L"dnsapi.dll");
    auto fn = dll ? reinterpret_cast<Fn>(GetProcAddress(dll, "DnsFlushResolverCache")) : nullptr;
    const bool ok = fn && fn();
    if (dll) FreeLibrary(dll);
    if (!ok) {   // (the same as ipconfig /flushdns)
        auto r = run_cmd({"ipconfig", "/flushdns"});
        if (r.exit_code) fail(last_line(r.out + r.err).empty() ? "ipconfig failed (" + std::to_string(r.exit_code) + ")" : last_line(r.out + r.err));
    }
    return "DNS cache cleared";
}

std::string icon_cache() {
    auto r = run_cmd({utf8(sys32(L"ie4uinit.exe")), "-show"});
    if (r.exit_code != 0 && r.exit_code != 1) fail(last_line(r.out + r.err).empty() ? "ie4uinit failed (" + std::to_string(r.exit_code) + ")" : last_line(r.out + r.err));
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return "Icon cache refreshed";
}

std::vector<RM_UNIQUE_PROCESS> explorers() {
    std::vector<RM_UNIQUE_PROCESS> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{sizeof pe};
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"explorer.exe") != 0) continue;
        DWORD s = 0;
        if (!ProcessIdToSessionId(pe.th32ProcessID, &s) || s != session) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetProcessTimes(h, &c, &e, &k, &u)) out.push_back({pe.th32ProcessID, c});
        CloseHandle(h);
    }
    CloseHandle(snap);
    return out;
}

std::string restart_explorer() {
    // The Restart Manager asks Explorer to close and starts it again; Explorer saves and reopens its
    // folder windows (Python: taskkill /f, which closed them all).
    auto procs = explorers();
    DWORD session = 0;
    WCHAR key[CCH_RM_SESSION_KEY + 1]{};
    bool done = false;
    if (!procs.empty() && RmStartSession(&session, 0, key) == ERROR_SUCCESS) {
        if (RmRegisterResources(session, 0, nullptr, static_cast<UINT>(procs.size()), procs.data(), 0, nullptr) == ERROR_SUCCESS &&
            (RmShutdown(session, 0, nullptr) == ERROR_SUCCESS || RmShutdown(session, RmForceShutdown, nullptr) == ERROR_SUCCESS)) {
            done = RmRestart(session, 0, nullptr) == ERROR_SUCCESS;
        }
        RmEndSession(session);
    }
    if (!done) {
        run_cmd({"taskkill", "/f", "/im", "explorer.exe"}, std::chrono::seconds(30));
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    if (explorers().empty()) {   // (whatever happened, the taskbar comes back)
        wchar_t win[MAX_PATH]{};
        GetWindowsDirectoryW(win, MAX_PATH);
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        std::wstring cmd = std::wstring(win) + L"\\explorer.exe";
        if (CreateProcessW(cmd.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return "Explorer restarted";
}

std::string rebuild_search() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) fail(win_error(GetLastError()));
    SC_HANDLE svc = OpenServiceW(scm, L"WSearch", SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_STOP | SERVICE_START);
    if (!svc) {
        DWORD err = GetLastError();
        CloseServiceHandle(scm);
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) return "Windows Search isn't installed: nothing to rebuild";
        fail(err == ERROR_ACCESS_DENIED ? "That needs administrator rights." : win_error(err));
    }
    auto close = [&] {
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
    };
    DWORD need = 0;
    QueryServiceConfigW(svc, nullptr, 0, &need);
    std::vector<BYTE> cfg(need ? need : sizeof(QUERY_SERVICE_CONFIGW));
    if (QueryServiceConfigW(svc, reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cfg.data()), static_cast<DWORD>(cfg.size()), &need) &&
        reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cfg.data())->dwStartType == SERVICE_DISABLED) {
        close();
        return "Windows Search is turned off: nothing to rebuild";
    }
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 120; ++i) {   // up to a minute
        if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_STOPPED) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (st.dwCurrentState != SERVICE_STOPPED) {
        close();
        fail("Windows Search didn't stop");
    }
    std::vector<std::uint8_t> zero(4, 0);
    long rc = win::reg_set(L"HKLM", L"SOFTWARE\\Microsoft\\Windows Search", L"SetupCompletedSuccessfully", REG_DWORD, zero, L"");
    const bool started = StartServiceW(svc, 0, nullptr) != 0 || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    const DWORD err = GetLastError();
    close();
    if (rc) fail(win_error(static_cast<DWORD>(rc)));
    if (!started) fail(win_error(err));
    return "Search index is being rebuilt in the background (searches are slower until it's done)";
}

std::string trim_drives(const Progress& progress, const std::atomic<bool>* cancel) {
    auto ssds = ssd_letters();
    std::vector<std::wstring> done;
    for (size_t i = 0; i < ssds.size(); ++i) {
        if (progress) progress(static_cast<double>(i) / static_cast<double>(ssds.size()), "Optimizing " + utf8(ssds[i]) + ":");
        auto [rc, out] = stream({utf8(sys32(L"defrag.exe")), utf8(ssds[i]) + ":", "/L"}, nullptr, "", cancel, std::chrono::minutes(15));
        if (rc == 0) done.push_back(ssds[i]);
    }
    if (done.empty()) return "No SSDs to optimize";
    std::string list;
    for (auto& d : done) list += (list.empty() ? "" : ", ") + utf8(d) + ":";
    return "Optimized " + plural_s(static_cast<long long>(done.size()), "drive") + " (" + list + ")";
}

std::string check_system(const Progress& progress, const std::atomic<bool>* cancel) {
    auto [rc, out] = stream({utf8(sys32(L"sfc.exe")), "/verifyonly"}, progress, "Checking system files", cancel);
    try {
        return sfc_verdict(out);
    } catch (const std::exception&) {
        if (out.find_first_not_of(" \r\n\t") == std::string::npos) fail("sfc failed (" + std::to_string(rc) + ")");
        throw;
    }
}

std::string component_cleanup(const Progress& progress, const std::atomic<bool>* cancel) {
    const std::wstring root = fs::env_or(L"SystemDrive", L"C:") + L"\\";
    const std::uint64_t before = free_bytes(root);
    auto [rc, out] = stream({utf8(sys32(L"dism.exe")), "/Online", "/Cleanup-Image", "/StartComponentCleanup"}, progress,
                            "Cleaning up Windows' component store", cancel, std::chrono::minutes(90));
    if (rc == 740 || out.find("Elevated permissions") != std::string::npos) fail("That needs administrator rights.");
    if (rc != 0) fail(last_line(out).empty() ? "DISM failed (" + std::to_string(rc) + ")" : last_line(out));
    const std::uint64_t after = free_bytes(root);
    return after > before ? "Component store cleaned up (freed " + mb(after - before) + ")" : "Component store cleaned up (nothing to free)";
}

std::string reset_network() {
    if (!win::is_admin()) fail("That needs administrator rights.");
    auto a = run_cmd({"netsh", "winsock", "reset"}, std::chrono::minutes(2));
    if (a.exit_code) fail(last_line(a.out + a.err).empty() ? "netsh failed (" + std::to_string(a.exit_code) + ")" : last_line(a.out + a.err));
    auto b = run_cmd({"netsh", "int", "ip", "reset"}, std::chrono::minutes(2));
    if (b.exit_code && b.exit_code != 1) fail(last_line(b.out + b.err));
    return "Network stack reset: restart the PC to finish";
}

struct MemoryLists {   // SYSTEM_MEMORY_LIST_INFORMATION
    ULONG_PTR zero, free, modified, modified_no_write, bad;
    ULONG_PTR by_priority[8];
    ULONG_PTR repurposed[8];
    ULONG_PTR modified_pagefile;
};

std::string clear_standby() {
    using Query = LONG(WINAPI*)(int, void*, ULONG, ULONG*);
    using Set = LONG(WINAPI*)(int, void*, ULONG);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto query = reinterpret_cast<Query>(GetProcAddress(nt, "NtQuerySystemInformation"));
    auto set = reinterpret_cast<Set>(GetProcAddress(nt, "NtSetSystemInformation"));
    if (!query || !set) fail("This version of Windows can't do that");
    if (!enable_privilege(L"SeProfileSingleProcessPrivilege")) fail("That needs administrator rights.");
    constexpr int kMemoryListInfo = 80;
    auto standby = [&]() -> std::uint64_t {
        MemoryLists m{};
        if (query(kMemoryListInfo, &m, sizeof m, nullptr) < 0) return 0;
        std::uint64_t pages = 0;
        for (auto p : m.by_priority) pages += p;
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return pages * si.dwPageSize;
    };
    const std::uint64_t before = standby();
    int command = 4;   // MemoryPurgeStandbyList
    LONG st = set(kMemoryListInfo, &command, sizeof command);
    if (st < 0) fail(st == static_cast<LONG>(0xC0000061) || st == static_cast<LONG>(0xC0000022) ? "That needs administrator rights."
                                                                                                : std::format("Windows refused (status {:#010x})", static_cast<unsigned long>(st)));
    const std::uint64_t after = standby();
    return "Standby memory cleared (" + mb(before > after ? before - after : 0) + ")";
}

}  // namespace

std::string plural_s(long long n, const std::string& word) { return std::to_string(n) + " " + word + (n == 1 ? "" : "s"); }

const std::vector<Job>& jobs() {
    static const std::vector<Job> j = {
        {"dns", "Refresh the DNS cache", "Clears remembered web addresses, which fixes sites that won't load after a change.", false},
        {"thumbs", "Refresh thumbnails", "Removes Explorer's picture previews; Windows makes fresh ones as you browse.", false},
        {"icons", "Rebuild the icon cache", "Fixes blank or wrong icons on the desktop and in Explorer.", false},
        {"explorer", "Restart Explorer", "Restarts the taskbar and file windows, which clears most glitches.", false},
        {"search", "Rebuild the search index",
         "Starts Windows Search's index afresh, which fixes searches that miss files. Searching is slower for a while as it rebuilds.", true},
        {"trim", "Optimize drives", "Tells your SSDs which space is free (TRIM), so they stay fast.", true},
        {"sfc", "Check system files", "Has Windows check its own files for damage (read-only, takes a few minutes).", true},
        {"components", "Clean up Windows updates",
         "Removes old copies of Windows components that updates replaced (what Disk Cleanup's Windows Update Cleanup does).", true},
        {"network", "Reset the network stack",
         "Resets Winsock and TCP/IP to Windows' defaults, which fixes many broken connections. Needs a restart; VPN and proxy "
         "settings may need setting up again.",
         true, true},
        {"standby", "Clear standby memory", "Frees memory Windows keeps cached for programs you closed. Windows fills it again as needed.", true},
    };
    return j;
}

std::string run(const std::string& key, const Progress& progress, const std::atomic<bool>* cancel) {
    if (key == "dns") return flush_dns();
    if (key == "thumbs") return clear_thumbnails(fs::join({fs::env_or(L"LOCALAPPDATA", L""), L"Microsoft", L"Windows", L"Explorer"}));
    if (key == "icons") return icon_cache();
    if (key == "explorer") return restart_explorer();
    if (key == "search") return rebuild_search();
    if (key == "trim") return trim_drives(progress, cancel);
    if (key == "sfc") return check_system(progress, cancel);
    if (key == "components") return component_cleanup(progress, cancel);
    if (key == "network") return reset_network();
    if (key == "standby") return clear_standby();
    fail("unknown job " + key);
}

std::string clear_thumbnails(const std::wstring& folder) {
    long long gone = 0, kept = 0;
    std::uint64_t freed = 0;
    for (const wchar_t* pat : {L"thumbcache_*.db", L"iconcache_*.db"}) {
        for (auto& n : fs::glob_names(folder, pat)) {
            const std::wstring p = fs::join(folder, n);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            std::uint64_t size = GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)
                                     ? (static_cast<std::uint64_t>(a.nFileSizeHigh) << 32 | a.nFileSizeLow)
                                     : 0;
            if (DeleteFileW(p.c_str())) {
                ++gone;
                freed += size;
            } else {
                ++kept;   // in use by Explorer: refreshed at the next sign-in
            }
        }
    }
    return std::to_string(gone) + " cache files removed" + (kept ? ", " + std::to_string(kept) + " in use" : "") + " (" +
           std::to_string(freed / (1 << 20)) + " MB)";
}

std::string sfc_verdict(const std::string& output) {
    std::string text;
    for (char c : output)
        if (c) text += c;
    if (text.find("did not find any integrity violations") != std::string::npos) return "No problems found";
    if (text.find("found integrity violations") != std::string::npos) return "Problems found: run 'sfc /scannow' as administrator to repair";
    std::string l = last_line(text);
    throw std::runtime_error(l.empty() ? "sfc gave no answer" : l);
}

std::optional<double> percent_in(const std::string& line) {
    static const std::regex re(R"((\d{1,3}(?:\.\d+)?)\s*%)");
    std::smatch m;
    if (!std::regex_search(line, m, re)) return std::nullopt;
    const double v = std::stod(m[1].str());
    if (v < 0 || v > 100) return std::nullopt;
    return v / 100.0;
}

std::vector<std::wstring> ssd_letters() {
    std::vector<std::wstring> out;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        const std::wstring letter(1, static_cast<wchar_t>(L'A' + i));
        if (GetDriveTypeW((letter + L":\\").c_str()) != DRIVE_FIXED) continue;
        HANDLE h = CreateFileW((L"\\\\.\\" + letter + L":").c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceSeekPenaltyProperty;
        q.QueryType = PropertyStandardQuery;
        DEVICE_SEEK_PENALTY_DESCRIPTOR d{};
        DWORD got = 0;
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &got, nullptr) && got >= sizeof d && !d.IncursSeekPenalty)
            out.push_back(letter);
        CloseHandle(h);
    }
    return out;
}

}  // namespace orbit::maint
