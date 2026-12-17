#pragma once
// Orbit's background jobs (native/RELEASE_PLAN.md §1): the automatic check and Autopilot, two Task
// Scheduler tasks in the Python app's folder and names (so the tasks it made are found and kept),
// made through Task Scheduler's COM interface instead of PowerShell; and Autopilot's run and report
// (pdu_autopilot.py).
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::background {

inline constexpr const wchar_t* kFolder = L"\\PRO Driver Updater\\";   // (kept from the Python app)
inline constexpr const wchar_t* kCheckTask = L"Scheduled check";
inline constexpr const wchar_t* kAutopilotTask = L"Autopilot";
inline constexpr const wchar_t* kCheckArg = L"--scheduled-check";
inline constexpr const wchar_t* kAutopilotArg = L"--autopilot";

enum class Job { Check, Autopilot };

struct Plan {
    std::string key;            // "daily9"
    std::wstring label;         // "Every day at 9:00"
    std::wstring short_label;   // "daily 9:00"
};
const std::vector<Plan>& plans(Job job);   // CHECK_PLANS / pdu_autopilot.PLANS, in their order

// The task as the Python app's PowerShell made it, run with the user's highest rights (Orbit.exe
// asks for administrator, which a "limited" task couldn't start). `today` (YYYY-MM-DD) is when the
// trigger starts.
std::wstring task_xml(Job job, const std::string& plan, const std::wstring& exe, const std::wstring& today);
std::string plan_in(const std::wstring& xml);        // the "plan:<key>" in its description, or ""
std::wstring command_in(const std::wstring& xml);    // its program

// Task Scheduler, behind a seam (tests use a fake that keeps tasks in memory).
class Scheduler {
public:
    virtual ~Scheduler() = default;
    virtual std::wstring read(const std::wstring& path);                          // "" when there's none
    virtual void write(const std::wstring& path, const std::wstring& xml);        // throws std::runtime_error
    virtual void remove(const std::wstring& path);                                // (fine when there's none)
    virtual std::wstring self_exe();
};
Scheduler& scheduler();
void set_scheduler(std::shared_ptr<Scheduler> s);   // tests (nullptr: the real one)

std::string schedule(Job job);                                     // the plan set now, or ""
std::pair<bool, std::string> set_schedule(Job job, const std::string& plan);   // "" removes; (ok, why not)
// Tasks that start another program (the Python app, or Orbit from another folder) are pointed at
// this Orbit.exe, keeping their plans. Returns how many were changed.
int adopt_tasks();

// ---- Autopilot (pdu_autopilot.run) ----
inline constexpr const char* kAutopilotClean[] = {"temp", "wer", "chrome_cache", "edge_cache"};   // never the Recycle Bin, cookies or crash dumps
using Log = std::function<void(const std::string&)>;
// One run: cleans the safe junk, checks (and, with install_updates, installs) app updates, reads the
// crash records and the drives' health, saves the report and adds a history entry. dry_run: only
// says what it would do (changes nothing, saves nothing).
Json run_autopilot(bool install_updates, bool dry_run, const Log& log = nullptr);
std::wstring report_path();            // autopilot.json beside the settings ("" when there's no place)
Json load_report();                    // null when there's none
void mark_seen();
std::vector<std::pair<std::string, std::string>> summary_lines(const Json& report);   // [(label, text)]

}  // namespace orbit::background
