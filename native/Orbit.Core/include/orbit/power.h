#pragma once
// The Shutdown Scheduler's engine (driver_updater.py schedule_power &c, native/OPTIMIZE_ENGINE_PLAN.md §4):
// shut down / restart through Windows' own timer (InitiateShutdownW, as shutdown.exe /t does), sleep /
// hibernate through a one-off Task Scheduler task in \PRO Driver Updater\ named "Scheduled power action"
// (kept from the Python app). Both happen even when Orbit is closed. No PowerShell.
#include <memory>
#include <string>
#include <utility>

namespace orbit::power {

inline constexpr long long kMaxSeconds = 315360000;   // Windows' limit (10 years)
inline constexpr const wchar_t* kTaskPath = L"\\PRO Driver Updater\\Scheduled power action";

bool valid_action(const std::string& a);              // shutdown | restart | sleep | hibernate
std::string noun(const std::string& action);          // "Shutdown", "Restart", "Sleep", "Hibernate"

// What touches Windows, swappable for tests.
class System {
public:
    virtual ~System() = default;
    virtual std::pair<bool, std::string> start_timer(bool restart, long long seconds, const std::wstring& message);
    virtual std::pair<bool, std::string> abort_timer();   // ok when nothing was pending too ("no shutdown was pending")
    virtual std::pair<bool, std::string> add_task(const std::wstring& xml);
    virtual void remove_task();
    virtual bool can_hibernate();                         // GetPwrCapabilities (any language)
    virtual std::wstring self_exe();
};
System& sys();
void set_sys(std::shared_ptr<System> s);                   // tests; nullptr: the real one

// Replaces anything scheduled before. Returns (ok, why not).
std::pair<bool, std::string> schedule(const std::string& action, long long seconds);
// Cancels Windows' timer and the sleep/hibernate task. Returns (ok, note).
std::pair<bool, std::string> cancel();

// The task's XML (for tests): runs `exe args` once at local time `at` (unix seconds).
std::wstring task_xml(const std::wstring& exe, const std::wstring& args, double at);

// Orbit.exe --power sleep|hibernate (what the task runs). Returns the process exit code.
int run_power_command(const std::wstring& action);

}  // namespace orbit::power
