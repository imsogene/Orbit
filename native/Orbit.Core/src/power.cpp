#include "orbit/power.h"

#include <windows.h>
#include <powrprof.h>

#include <algorithm>
#include <ctime>
#include <cwctype>
#include <format>
#include <mutex>

#include "orbit/fs.h"
#include "orbit/tasks.h"

#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "advapi32.lib")

namespace orbit::power {
namespace {

std::mutex g_mu;
std::shared_ptr<System> g_sys;

std::string win_error(DWORD rc) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, rc, 0,
                   reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring t = msg ? msg : L"error " + std::to_wstring(rc);
    LocalFree(msg);
    while (!t.empty() && std::iswspace(t.back())) t.pop_back();
    return fs::utf8(t);
}

bool shutdown_privilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}

std::wstring xml_escape(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        switch (c) {
            case L'&': o += L"&amp;"; break;
            case L'<': o += L"&lt;"; break;
            case L'>': o += L"&gt;"; break;
            case L'"': o += L"&quot;"; break;
            default: o += c;
        }
    }
    return o;
}

}  // namespace

bool valid_action(const std::string& a) { return a == "shutdown" || a == "restart" || a == "sleep" || a == "hibernate"; }

std::string noun(const std::string& a) {
    return a == "restart" ? "Restart" : a == "sleep" ? "Sleep" : a == "hibernate" ? "Hibernate" : "Shutdown";
}

std::pair<bool, std::string> System::start_timer(bool restart, long long seconds, const std::wstring& message) {
    shutdown_privilege();
    // shutdown.exe /s /t N: with a timer, open programs are closed (/f is implied)
    DWORD flags = (restart ? SHUTDOWN_RESTART : SHUTDOWN_POWEROFF) | SHUTDOWN_FORCE_OTHERS | SHUTDOWN_FORCE_SELF;
    DWORD rc = InitiateShutdownW(nullptr, const_cast<LPWSTR>(message.c_str()), static_cast<DWORD>(seconds), flags,
                                 SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
    if (rc == ERROR_SUCCESS) return {true, ""};
    return {false, win_error(rc)};
}

std::pair<bool, std::string> System::abort_timer() {
    shutdown_privilege();
    if (AbortSystemShutdownW(nullptr)) return {true, ""};
    const DWORD err = GetLastError();
    if (err == ERROR_NO_SHUTDOWN_IN_PROGRESS) return {true, "no shutdown was pending"};
    return {false, win_error(err)};
}

std::pair<bool, std::string> System::add_task(const std::wstring& xml) {
    try {
        tasks::register_task(kTaskPath, xml);
        return {true, ""};
    } catch (const std::exception& e) {
        return {false, std::string(e.what()) == "admin" ? "Task Scheduler refused (administrator rights needed)" : e.what()};
    }
}

void System::remove_task() {
    try {
        tasks::delete_task(kTaskPath);
    } catch (...) {
        // (nothing scheduled)
    }
}

bool System::can_hibernate() {
    SYSTEM_POWER_CAPABILITIES caps{};
    if (!GetPwrCapabilities(&caps)) return true;   // can't tell: let Windows decide
    return caps.SystemS4 && caps.HiberFilePresent;
}

std::wstring System::self_exe() {
    wchar_t p[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, p, static_cast<DWORD>(std::size(p)));
    return p;
}

System& sys() {
    std::lock_guard g(g_mu);
    if (!g_sys) g_sys = std::make_shared<System>();
    return *g_sys;
}

void set_sys(std::shared_ptr<System> s) {
    std::lock_guard g(g_mu);
    g_sys = std::move(s);
}

std::wstring task_xml(const std::wstring& exe, const std::wstring& args, double at) {
    const std::time_t t = static_cast<std::time_t>(at);
    std::tm lt{};
    localtime_s(&lt, &t);
    const std::wstring when = std::format(L"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour,
                                          lt.tm_min, lt.tm_sec);
    const std::wstring user = fs::env_or(L"USERDOMAIN", L"") + L"\\" + fs::env_or(L"USERNAME", L"");
    return LR"(<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo><Description>Set in Orbit (Shutdown Scheduler).</Description></RegistrationInfo>
  <Triggers><TimeTrigger><StartBoundary>)" + when + LR"(</StartBoundary><Enabled>true</Enabled></TimeTrigger></Triggers>
  <Principals><Principal id="Author"><UserId>)" + xml_escape(user) + LR"(</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>
  <Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><StartWhenAvailable>false</StartWhenAvailable><ExecutionTimeLimit>PT10M</ExecutionTimeLimit><Enabled>true</Enabled></Settings>
  <Actions Context="Author"><Exec><Command>)" + xml_escape(exe) + LR"(</Command><Arguments>)" + xml_escape(args) + LR"(</Arguments></Exec></Actions>
</Task>
)";
}

std::pair<bool, std::string> schedule(const std::string& action, long long seconds) {
    if (!valid_action(action)) return {false, "unknown action"};
    seconds = std::max(1LL, std::min(kMaxSeconds, seconds));
    System& s = sys();
    s.abort_timer();   // clear an old one (fine when there's none)
    s.remove_task();
    if (action == "shutdown" || action == "restart")
        return s.start_timer(action == "restart", seconds, L"Scheduled " + fs::wide(action) + L" set in Orbit.");
    if (action == "hibernate" && !s.can_hibernate())
        return {false, "Hibernation is turned off on this PC. Turn it on with 'powercfg /hibernate on' (as administrator), or choose Sleep instead."};
    const double at = static_cast<double>(std::time(nullptr) + seconds);
    if (action == "hibernate") {
        wchar_t dir[MAX_PATH]{};
        GetSystemDirectoryW(dir, MAX_PATH);
        return s.add_task(task_xml(std::wstring(dir) + L"\\shutdown.exe", L"/h", at));
    }
    return s.add_task(task_xml(s.self_exe(), L"--power sleep", at));
}

std::pair<bool, std::string> cancel() {
    System& s = sys();
    s.remove_task();
    return s.abort_timer();
}

int run_power_command(const std::wstring& action) {
    if (action == L"sleep") return SetSuspendState(FALSE, FALSE, FALSE) ? 0 : 1;
    if (action == L"hibernate") return SetSuspendState(TRUE, FALSE, FALSE) ? 0 : 1;
    return 2;
}

}  // namespace orbit::power
