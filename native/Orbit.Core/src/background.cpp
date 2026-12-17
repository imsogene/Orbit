// The automatic check's and Autopilot's tasks, and Autopilot itself: see orbit/background.h. Ports of
// pdu_core's CHECK_PLANS / set_check_schedule / check_schedule and pdu_autopilot.py, with Task
// Scheduler's COM interface (orbit::tasks) in place of PowerShell.
#include "orbit/background.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <regex>

#include "orbit/app_info.h"
#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/insights.h"
#include "orbit/tasks.h"
#include "orbit/updates.h"

namespace orbit::background {
namespace {

std::wstring xml_escape(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        switch (c) {
            case L'&': o += L"&amp;"; break;
            case L'<': o += L"&lt;"; break;
            case L'>': o += L"&gt;"; break;
            case L'"': o += L"&quot;"; break;
            case L'\'': o += L"&apos;"; break;
            default: o += c;
        }
    }
    return o;
}

std::wstring xml_unescape(std::wstring s) {
    for (auto [a, b] : {std::pair{L"&lt;", L"<"}, {L"&gt;", L">"}, {L"&quot;", L"\""}, {L"&apos;", L"'"}, {L"&amp;", L"&"}}) {
        for (size_t at = 0; (at = s.find(a, at)) != std::wstring::npos; at += std::wcslen(b)) s.replace(at, std::wcslen(a), b);
    }
    return s;
}

std::wstring path_of(Job job) { return std::wstring(kFolder) + (job == Job::Check ? kCheckTask : kAutopilotTask); }

const Plan* find(Job job, const std::string& key) {
    for (const Plan& p : plans(job))
        if (p.key == key) return &p;
    return nullptr;
}

std::shared_ptr<Scheduler> g_sched;
std::mutex g_mu;

double now_s() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// pdu_autopilot.fmt_disk (its own: one decimal under 100)
std::string ap_disk(double n) {
    for (auto [unit, div] : {std::pair{"TB", 1099511627776.0}, {"GB", 1073741824.0}, {"MB", 1048576.0}, {"KB", 1024.0}}) {
        if (n >= div) {
            const double v = n / div;
            if (v < 100) return std::format("{:.1f} {}", v, unit);
            std::string digits = std::format("{:.0f}", v), out;
            for (size_t i = 0; i < digits.size(); ++i) {
                if (i && (digits.size() - i) % 3 == 0) out += ',';
                out += digits[i];
            }
            return out + " " + unit;
        }
    }
    return std::format("{} B", static_cast<long long>(n));
}

std::string str(const Json& j, const char* k) {
    if (!j.is_object()) return {};
    auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

}  // namespace

const std::vector<Plan>& plans(Job job) {
    static const std::vector<Plan> check = {{"daily9", L"Every day at 9:00", L"daily 9:00"},
                                            {"daily13", L"Every day at 13:00", L"daily 13:00"},
                                            {"daily19", L"Every day at 19:00", L"daily 19:00"},
                                            {"weekly", L"Every Monday at 9:00", L"Mondays 9:00"}};
    static const std::vector<Plan> autopilot = {{"sun", L"Every Sunday, when the PC is idle", L"Sundays"},
                                                {"wed", L"Every Wednesday, when the PC is idle", L"Wednesdays"},
                                                {"daily", L"Every day, when the PC is idle", L"Daily"}};
    return job == Job::Check ? check : autopilot;
}

std::wstring task_xml(Job job, const std::string& plan, const std::wstring& exe, const std::wstring& today) {
    // the trigger: New-ScheduledTaskTrigger's -Daily / -Weekly at the plan's hour
    std::wstring at = L"09:00:00", every = L"<ScheduleByDay><DaysInterval>1</DaysInterval></ScheduleByDay>";
    if (job == Job::Check) {
        if (plan == "daily13") at = L"13:00:00";
        if (plan == "daily19") at = L"19:00:00";
        if (plan == "weekly") every = L"<ScheduleByWeek><WeeksInterval>1</WeeksInterval><DaysOfWeek><Monday /></DaysOfWeek></ScheduleByWeek>";
    } else {
        at = L"11:00:00";
        if (plan == "sun") every = L"<ScheduleByWeek><WeeksInterval>1</WeeksInterval><DaysOfWeek><Sunday /></DaysOfWeek></ScheduleByWeek>";
        if (plan == "wed") every = L"<ScheduleByWeek><WeeksInterval>1</WeeksInterval><DaysOfWeek><Wednesday /></DaysOfWeek></ScheduleByWeek>";
    }
    const std::wstring user = fs::env_or(L"USERDOMAIN", L"") + L"\\" + fs::env_or(L"USERNAME", L"");
    const std::wstring what = job == Job::Check ? L"Check everything" : L"Autopilot";
    const std::wstring settings =
        job == Job::Check
            ? L"<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
              L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><StartWhenAvailable>true</StartWhenAvailable><Enabled>true</Enabled>"
              L"<ExecutionTimeLimit>PT2H</ExecutionTimeLimit>"
            : L"<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
              L"<StopIfGoingOnBatteries>true</StopIfGoingOnBatteries><StartWhenAvailable>true</StartWhenAvailable><Enabled>true</Enabled>"
              L"<IdleSettings><Duration>PT10M</Duration><WaitTimeout>PT8H</WaitTimeout><StopOnIdleEnd>false</StopOnIdleEnd><RestartOnIdle>false</RestartOnIdle></IdleSettings>"
              L"<RunOnlyIfIdle>true</RunOnlyIfIdle><ExecutionTimeLimit>PT1H</ExecutionTimeLimit>";
    return LR"(<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo><Description>)" +
           what + L", set in " + std::wstring(kAppName) + L". plan:" + fs::wide(plan) + LR"(</Description></RegistrationInfo>
  <Triggers><CalendarTrigger><StartBoundary>)" +
           today + L"T" + at + L"</StartBoundary><Enabled>true</Enabled>" + every + LR"(</CalendarTrigger></Triggers>
  <Principals><Principal id="Author"><UserId>)" +
           xml_escape(user) + LR"(</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>
  <Settings>)" + settings +
           LR"(</Settings>
  <Actions Context="Author"><Exec><Command>)" +
           xml_escape(exe) + L"</Command><Arguments>" + (job == Job::Check ? kCheckArg : kAutopilotArg) + LR"(</Arguments></Exec></Actions>
</Task>
)";
}

std::string plan_in(const std::wstring& xml) {
    static const std::wregex re(LR"(<Description>[^<]*\bplan:(\w+))");
    std::wsmatch m;
    return std::regex_search(xml, m, re) ? fs::utf8(m[1].str()) : std::string();
}

std::wstring command_in(const std::wstring& xml) {
    static const std::wregex re(LR"(<Command>([^<]*)</Command>)");
    std::wsmatch m;
    if (!std::regex_search(xml, m, re)) return L"";
    std::wstring c = xml_unescape(m[1].str());
    if (c.size() >= 2 && c.front() == L'"' && c.back() == L'"') c = c.substr(1, c.size() - 2);
    return c;
}

// ---------------------------------------------------------------- the real Task Scheduler
std::wstring Scheduler::read(const std::wstring& path) { return tasks::task_xml(path); }
void Scheduler::write(const std::wstring& path, const std::wstring& xml) { tasks::register_task(path, xml); }
void Scheduler::remove(const std::wstring& path) {
    try {
        tasks::delete_task(path);
    } catch (...) {
    }
}
std::wstring Scheduler::self_exe() {
    wchar_t p[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, p, static_cast<DWORD>(std::size(p)));
    return p;
}

Scheduler& scheduler() {
    std::lock_guard g(g_mu);
    if (!g_sched) g_sched = std::make_shared<Scheduler>();
    return *g_sched;
}
void set_scheduler(std::shared_ptr<Scheduler> s) {
    std::lock_guard g(g_mu);
    g_sched = std::move(s);
}

std::string schedule(Job job) {
    const std::string p = plan_in(scheduler().read(path_of(job)));
    return find(job, p) ? p : std::string();
}

std::pair<bool, std::string> set_schedule(Job job, const std::string& plan) {
    Scheduler& s = scheduler();
    if (plan.empty()) {
        s.remove(path_of(job));
        return {true, ""};
    }
    if (!find(job, plan)) return {false, "unknown plan"};
    const std::time_t t = std::time(nullptr);
    std::tm lt{};
    localtime_s(&lt, &t);
    const std::wstring today = std::format(L"{:04}-{:02}-{:02}", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    try {
        s.write(path_of(job), task_xml(job, plan, s.self_exe(), today));
        return {true, ""};
    } catch (const std::exception& e) {
        return {false, std::string(e.what()) == "admin" ? "Task Scheduler refused (administrator rights needed)" : e.what()};
    }
}

int adopt_tasks() {
    Scheduler& s = scheduler();
    const std::wstring self = s.self_exe();
    int changed = 0;
    for (Job job : {Job::Check, Job::Autopilot}) {
        const std::wstring xml = s.read(path_of(job));
        const std::string plan = plan_in(xml);
        if (xml.empty() || !find(job, plan)) continue;
        const std::wstring cmd = command_in(xml);
        if (fs::normcase(cmd) == fs::normcase(self)) continue;
        // Only tasks that start the Python app (python / pythonw, or its folder build with
        // _internal), or a program that is gone: never flip a task between two copies of this Orbit.
        const std::wstring name = fs::normcase(fs::basename(cmd));
        const bool python = name.rfind(L"python", 0) == 0;
        const bool python_build = std::filesystem::exists(std::filesystem::path(cmd).parent_path() / L"_internal");
        const bool gone = cmd.empty() || !std::filesystem::exists(cmd);
        if (!(python || python_build || gone)) continue;
        if (set_schedule(job, plan).first) ++changed;
    }
    return changed;
}

// ---------------------------------------------------------------- Autopilot
std::wstring report_path() {
    const auto base = settings_path();
    return base ? (base->parent_path() / L"autopilot.json").wstring() : std::wstring();
}

Json load_report() {
    const std::wstring p = report_path();
    if (p.empty()) return Json();
    std::ifstream f(std::filesystem::path(p), std::ios::binary);
    if (!f) return Json();
    try {
        Json r = Json::parse(std::string(std::istreambuf_iterator<char>(f), {}));
        return r.is_object() ? r : Json();
    } catch (...) {
        return Json();
    }
}

namespace {
void save_report(const Json& r) {
    const std::wstring p = report_path();
    if (p.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
    const std::wstring tmp = p + L".tmp";
    {
        std::ofstream f(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        f << r.dump(1);
    }
    MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
}  // namespace

void mark_seen() {
    Json r = load_report();
    if (r.is_object() && !(r.contains("seen") && r["seen"].is_boolean() && r["seen"].get<bool>())) {
        r["seen"] = true;
        save_report(r);
    }
}

Json run_autopilot(bool install_updates, bool dry_run, const Log& log) {
    auto say = [&](const std::string& s) {
        if (log) log(s);
    };
    const double t0 = now_s();
    Json rep = {{"t", t0},          {"seen", false},          {"cleaned", Json::object()}, {"freed", 0},
                {"updates", Json::array()}, {"installed", Json::array()}, {"failed", Json::array()}, {"crash", nullptr},
                {"disks", Json::array()},   {"errors", Json::array()}};
    // 1. the safe junk
    double freed = 0;
    for (const char* tid : kAutopilotClean) {
        try {
            const Json st = dry_run ? cleaner::analyze_target(tid) : cleaner::clean_target(tid);
            const double b = st.contains("bytes") && st["bytes"].is_number() ? st["bytes"].get<double>() : 0;
            rep["cleaned"][tid] = static_cast<long long>(b);
            freed += b;
            say(std::format("{}: {} bytes{}", tid, static_cast<long long>(b), dry_run ? " (would free)" : ""));
        } catch (const std::exception& e) {
            rep["errors"].push_back(std::string(tid) + ": " + e.what());
        }
    }
    rep["freed"] = static_cast<long long>(freed);
    // 2. app updates
    try {
        const Json r = updates::check_programs();
        const Json rows = r.contains("outdated") && r["outdated"].is_array() ? r["outdated"] : Json::array();
        Json ups = Json::array();
        for (const Json& row : rows)
            if (str(row, "status") == "update") ups.push_back(row);
        for (const Json& u : ups)
            rep["updates"].push_back({{"name", str(u, "name")}, {"from", str(u, "installed")}, {"to", str(u, "latest")}, {"id", str(u, "id")}});
        say(std::format("{} app updates", ups.size()));
        if (install_updates && !dry_run) {
            for (const Json& u : ups) {
                if (str(u, "id").empty()) continue;
                bool ok = false;
                try {
                    const Json o = updates::run_update(u, nullptr, nullptr);
                    ok = o.value("ok", false) || o.value("restart", false);
                } catch (const std::exception& e) {
                    rep["errors"].push_back(str(u, "name") + ": " + e.what());
                }
                rep[ok ? "installed" : "failed"].push_back(str(u, "name"));
            }
        }
    } catch (const std::exception& e) {
        rep["errors"].push_back(std::string("updates: ") + e.what());
    }
    // 3. crashes and drives, for the report
    try {
        const Json c = insights::scan_crashes(30);
        if (c.contains("summary")) rep["crash"] = c["summary"];
    } catch (const std::exception& e) {
        rep["errors"].push_back(std::string("crashes: ") + e.what());
    }
    try {
        const Json h = insights::scan_health();
        if (h.contains("disks") && h["disks"].is_array())
            for (const Json& d : h["disks"])
                rep["disks"].push_back({{"name", d.value("name", Json())}, {"health", d.value("health", Json())}, {"wear", d.value("wear", Json())}});
    } catch (const std::exception& e) {
        rep["errors"].push_back(std::string("drives: ") + e.what());
    }
    rep["took"] = now_s() - t0;
    if (!dry_run) {
        save_report(rep);
        const size_t n = rep["updates"].size();
        add_history(std::format("Autopilot: freed {}, {} app update{} waiting", ap_disk(freed), n, n == 1 ? "" : "s"), "Ran while you were away",
                    "clean");
    }
    return rep;
}

std::vector<std::pair<std::string, std::string>> summary_lines(const Json& rep) {
    std::vector<std::pair<std::string, std::string>> out;
    const double freed = rep.contains("freed") && rep["freed"].is_number() ? rep["freed"].get<double>() : 0;
    out.push_back({"Freed", ap_disk(freed) + " of temp files, error reports and browser caches"});
    const Json ups = rep.contains("updates") && rep["updates"].is_array() ? rep["updates"] : Json::array();
    const Json inst = rep.contains("installed") && rep["installed"].is_array() ? rep["installed"] : Json::array();
    auto join = [](const std::vector<std::string>& v, size_t n) {
        std::string s;
        for (size_t i = 0; i < v.size() && i < n; ++i) s += (i ? ", " : "") + v[i];
        return s;
    };
    std::vector<std::string> installed;
    for (const Json& x : inst)
        if (x.is_string()) installed.push_back(x.get<std::string>());
    if (!installed.empty()) out.push_back({"Updated", join(installed, 6) + (installed.size() > 6 ? " and more" : "")});
    if (!ups.empty() && installed.size() < ups.size()) {
        std::vector<std::string> names;
        for (const Json& u : ups) {
            const std::string n = str(u, "name");
            if (std::find(installed.begin(), installed.end(), n) == installed.end()) names.push_back(n);
        }
        out.push_back({"Updates waiting", std::format("{}: ", names.size()) + join(names, 5) + (names.size() > 5 ? " and more" : "")});
    } else if (ups.empty()) {
        out.push_back({"Updates", "Every app winget knows is up to date"});
    }
    if (rep.contains("crash") && rep["crash"].is_object() && !rep["crash"].empty()) {
        const Json& c = rep["crash"];
        const std::string score = c.contains("score") ? c["score"].dump() : "100";
        out.push_back({"Stability", score + "/100 · " + str(c, "verdict")});
    }
    const Json disks = rep.contains("disks") && rep["disks"].is_array() ? rep["disks"] : Json::array();
    const Json* bad = nullptr;
    for (const Json& d : disks) {
        const std::string h = str(d, "health");
        if (!h.empty() && h != "Healthy") {
            bad = &d;
            break;
        }
    }
    out.push_back({"Drives", bad ? str(*bad, "name") + " reports a problem"
                         : !disks.empty() ? std::format("All {} healthy", disks.size())
                                          : std::string("Not read")});
    const Json failed = rep.contains("failed") && rep["failed"].is_array() ? rep["failed"] : Json::array();
    if (!failed.empty()) {
        std::vector<std::string> f;
        for (const Json& x : failed)
            if (x.is_string()) f.push_back(x.get<std::string>());
        out.push_back({"Couldn't update", join(f, 4)});
    }
    return out;
}

}  // namespace orbit::background
