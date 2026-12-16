#pragma once
// Maintenance (pdu_core.MAINTENANCE and maint_*, native/OPTIMIZE_ENGINE_PLAN.md §3): Windows' own
// refresh jobs, without PowerShell. Same keys, titles and result lines as the Python app, plus the three
// chosen extras (component store clean-up, network reset, standby memory).
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace orbit::maint {

struct Job {
    std::string key, title, what;
    bool admin = false;      // needs administrator rights
    bool restart = false;    // a restart finishes it
};
const std::vector<Job>& jobs();

// progress(fraction 0..1, or < 0 when unknown; what it's doing)
using Progress = std::function<void(double, const std::string&)>;

// Runs one job. Returns its result line ("DNS cache cleared"). Throws std::runtime_error.
std::string run(const std::string& key, const Progress& progress, const std::atomic<bool>* cancel);

// ---- pieces, for tests ----
std::string clear_thumbnails(const std::wstring& folder);     // thumbcache_*.db and iconcache_*.db
std::string sfc_verdict(const std::string& output);           // throws when it can't tell
std::optional<double> percent_in(const std::string& line);    // "Verification 23% complete." -> 0.23
std::vector<std::wstring> ssd_letters();                       // fixed drives with no seek penalty ("C")
std::string plural_s(long long n, const std::string& word);   // "1 drive", "2 drives"

}  // namespace orbit::maint
