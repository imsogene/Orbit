#pragma once
// How healthy the PC is, and when to warn (native/STATUS_ENGINE_PLAN.md §2): ports of
// driver_updater.py's health_score / health_word (the checks' saved results), the Status page's live
// score (StatusPage._health), the Orbit view's per-section health (App._compute_health), the saved
// results (App.dash_record / _dash_hist_push) and the background alerts (AlertWatcher). All pure:
// the readings come in, so the tests drive them with made-up values.
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::status {

inline constexpr const char* kUpdateKeys[] = {"drivers", "pkg:Programs", "pkg:Python", "pkg:.NET", "pkg:VC++"};
inline constexpr const char* kRuntimeKeys[] = {"pkg:Python", "pkg:.NET", "pkg:VC++"};

// ---- the checks' health (health_score) ----
struct Lost {
    int points;
    std::string why;
    std::string page;   // "drivers", "programs", "runtimes", "dashboard", "startup", "cleaner", "monitor"
};
struct Health {
    std::optional<int> score;   // none: nothing checked yet
    std::vector<Lost> lost;     // most points first
};
Health health_score(const Json& res, const Json& drives, int alerts, double now);
std::string health_word(std::optional<int> score);   // Not checked / Excellent / Good / Fair / Needs care

// ---- the Status page's live score (StatusPage._health) ----
struct LiveReadings {
    double cpu_avg = 0;                     // the last minute's average, %
    std::optional<double> mem_pct;
    std::optional<double> drive_pct;        // the system drive
    std::optional<double> cpu_temp, gpu_temp;
};
std::pair<int, std::string> live_health(const LiveReadings& r);   // (0-100, Excellent / Good / Fair / Poor)

// ---- each section's health for the Orbit view (App._compute_health) ----
// {section: {"h": 0..1, "line": "..."}} for Clean, Apps, Drivers, Optimize, Insights, Status; a
// section is missing where nothing was checked (or no drive could be read). drives: list_drives().
Json section_health(const Json& res, const Json& drives, const std::string& system_letter, double now);

// ---- the saved results (settings["dash"]) ----
// Remembers a check's latest result ({updates, items, err, ...} plus "at") and, for the update
// checks, adds the total to the trend (unless "Check everything" is running: only its final
// total counts). The caller saves the settings.
void dash_record(Json& settings, const std::string& key, Json data, double now, bool push_trend = true);
void dash_hist_push(Json& settings, double now);

// ---- the background alerts (AlertWatcher) ----
Json alert_config(const Json& settings);   // ALERT_DEFAULTS with the saved "alerts" on top

class Alerts {
public:
    static constexpr double kSustain = 300;    // seconds a reading must stay high
    static constexpr double kCooldown = 3600;  // seconds between two popups for one alert
    struct Popup {
        std::string key, title, text;
    };
    // One look (every 5 s). cpu: since the last look (none on the first); drives: list_drives()
    // or null when not read this time; sensors: {cpu_temp, gpus [{name, temp}]}. Returns whether
    // the set of alerts changed; popups to show go to `popups` (when the settings allow them).
    bool check(double now, const Json& cfg, std::optional<double> cpu, std::optional<double> mem, const Json& drives,
               const Json& sensors, std::vector<Popup>& popups);
    // key -> {title, sub, detail, kind, icon, at}, in key order
    const std::map<std::string, Json>& active() const { return active_; }

private:
    void sustained(const std::string& key, std::optional<double> value, double limit, double now, const std::string& title,
                   const std::string& sub, const std::string& detail, bool popup, std::vector<Popup>& out);
    void level(const std::string& key, std::optional<double> value, double limit, double now, const std::string& title,
               const std::string& detail, bool popup, std::vector<Popup>& out);
    void raise(const std::string& key, const std::string& title, const std::string& sub, const std::string& detail, double now,
               const std::string& icon, bool popup, std::vector<Popup>& out);

    std::map<std::string, Json> active_;
    std::map<std::string, double> since_, popped_;
};

// ---- the 24-hour history (C++ only) ----
// The background readings (every 5 s) averaged per minute and kept for a day, so the Status
// charts can show the last hour or day. Saved as status_history.json next to the settings file.
class History {
public:
    static constexpr int kMinutes = 24 * 60;
    static constexpr const char* kFields[] = {"cpu", "mem", "gpu", "cpu_temp", "gpu_temp"};
    static constexpr size_t kN = std::size(kFields);
    struct Point {
        double t = 0;           // the minute's start (unix seconds)
        double v[kN];           // averages; NaN where nothing was read that minute
    };
    // One reading (NaN: not read). Returns true when a minute just closed (time to save).
    bool add(double t, const double (&values)[kN]);
    std::vector<Point> since(double t0) const;   // closed minutes from t0 on, oldest first
    const std::vector<Point>& points() const { return points_; }
    Json to_json() const;                         // {"v": 1, "points": [[t, cpu, mem, ...], ...]} (null for NaN)
    void from_json(const Json& j, double now);    // drops what is over a day old or in the future
    bool load(double now);                        // from the file next to the settings; false if none
    bool save() const;                            // (atomic: a temp file then a rename)

private:
    void prune(double now);
    std::vector<Point> points_;
    double minute_ = -1;          // the open minute
    double sum_[kN]{}, n_[kN]{};
};

}  // namespace orbit::status
