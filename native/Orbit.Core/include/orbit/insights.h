#pragma once
// Insights (pdu_insights.py, native/INSIGHTS_ENGINE_PLAN.md): what Windows already records about the PC,
// read and explained. The same rules as the Python app, without PowerShell: event logs through EvtQuery,
// drives through WMI, the battery through its driver, privacy from the registry.
//
// Times are unix seconds (UTC); a finding's "when" is that too (null when unknown). Findings and rows
// are JSON objects with the Python app's keys.
#include <atomic>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::insights {

using Log = std::function<void(const std::string&)>;

struct NeedsAdmin : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---- event logs ----
// read_events: {id, p (provider), t (UTC, ISO), when (unix seconds or null), d {named data}, v [all data],
// m (message, only when with_message, at most 600 characters)}, newest first. Throws NeedsAdmin.
Json read_events(const std::string& log, int days, const std::vector<int>& ids = {}, const std::string& provider = "",
                 int max_events = 400, bool with_message = false);
// One event's XML (as EvtRender gives it) in that shape (no "when", "m"). For tests.
Json parse_event_xml(const std::wstring& xml);

// Where events come from: the real logs, or (tests) a function.
using EventSource = std::function<Json(const std::string& log, int days, const std::vector<int>& ids, const std::string& provider,
                                       int max_events, bool with_message)>;
void set_event_source(EventSource f);   // nullptr: the real logs

// ---- Crash Detective ----
std::pair<std::string, std::string> bugcheck_text(long long code);
// {"found": [finding], "summary": {...}, "daily": {"YYYY-MM-DD": {bsod, restart, whea, app, hang}}};
// finding: {kind, severity, title, why, advice, when, count, key, ...}
Json scan_crashes(int days = 90, const Log& log = nullptr, double now = 0);
Json instability(const Json& found, int days = 30, double now = 0);   // a finding or null
Json crash_summary(const Json& found, int days = 90, double now = 0);

// ---- Stability timeline (extra) ----
// Windows' own stability index (Reliability Monitor, 1-10) for each day it has, the latest of the day:
// {"YYYY-MM-DD": index}. Empty when Windows keeps none.
Json stability_index();
// The last `days` days, oldest first: [{date, index (or null), bsod, restart, whea, app, hang}], the counts
// from scan_crashes' "daily".
Json timeline(const Json& daily, const Json& index, int days = 90, double now = 0);

// ---- Boot Story ----
// {"boots": [{when, total_s, main_s, post_s, degraded}], "slow": [{name, kind, boots, avg_s, max_s, file, last}]}.
// Throws NeedsAdmin.
Json scan_boot(int boots = 12, const Log& log = nullptr);
Json boot_summary(const Json& boots);   // {last, avg, best, trend} (nulls when no boots)

// ---- Privacy Radar ----
// [use]: {cap, cap_label, app, path, packaged, start, stop, live, allowed, machine, times, package}
// newest first, one per app and device. reg_prefix: tests read HKCU\<prefix>\... instead.
Json scan_privacy(const Log& log = nullptr, const std::wstring& reg_prefix = L"");
std::string privacy_settings_uri(const std::string& cap);
std::string file_description(const std::wstring& path);
std::string exe_pretty(const std::wstring& name, const std::wstring& path = L"");
std::string packaged_label(const std::string& key);

// Live privacy alert (extra): while it runs, on_start(use) is called (on its own thread) each time an app
// starts using the camera or microphone. It waits on Windows' registry change notice, so it costs nothing
// while nothing happens. Stops when destroyed.
class PrivacyWatch {
public:
    PrivacyWatch(std::function<void(const Json& use)> on_start, const std::wstring& reg_prefix = L"");
    ~PrivacyWatch();
    PrivacyWatch(const PrivacyWatch&) = delete;
    PrivacyWatch& operator=(const PrivacyWatch&) = delete;

private:
    struct Impl;
    Impl* impl_;
};

// ---- Hardware Health ----
// {"disks": [...], "battery": {...} or null, "admin_needed": bool}
Json scan_health(const Log& log = nullptr);
Json scan_battery();   // {name, design, full, cycles, wear_pct} or null

// ---- words ----
std::string ago(double t, double now = 0);                     // "2 hours ago", "yesterday"
std::string duration_text(double start, double stop, double now = 0);   // stop <= 0: still going
long long parse_int(const std::string& s, long long fallback);   // pdu_insights._int

}  // namespace orbit::insights
