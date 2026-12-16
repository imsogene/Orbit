#pragma once
// Updates (native/APPS_ENGINE_PLAN.md §2): programs through winget (winget_backend), the deeper
// search for programs winget can't compare, and Python, Node.js, .NET and Visual C++ found on disk
// and in the registry (nothing is launched to read a version, unlike pdu_core's check_python &c).
// Rows are pdu_core.make_row objects: name, id, installed, latest, status (update | ok | eol | info |
// unknown | manual | untracked), note, url, selectable, cmd.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::updates {

// pdu_core.check_programs_full: {"outdated": [rows], "current": [rows], "untracked": [winget items],
// "note"}. Throws std::runtime_error when winget can't be used.
Json check_programs(const std::atomic<bool>* cancel = nullptr);
// pdu_core.deep_search_programs: {"outdated": [rows], "unchecked": [rows]}. progs: the Uninstaller's
// program list (publishers). Cached for 20 hours in deep-search.json beside the settings.
Json deep_search(const Json& untracked, const Json& progs, const std::atomic<bool>* cancel = nullptr,
                 const std::function<void(size_t, size_t)>& progress = nullptr);
// pdu_core.match_installed: publisher, icon, date, size and site from the matching program.
void match_installed(Json& rows, const Json& progs);

// {"rows": [...], "note": "..."} each.
Json check_python();
Json check_node();
Json check_dotnet();
Json check_vcredist();

// Found on disk (exposed for tests): [{"version", "path"}].
Json installed_pythons();
Json installed_nodes();

// Update one row (winget upgrade, winget install for a row with a winget cmd, or the row's own cmd for
// pip / npm). progress(phase, fraction<0 unknown). Returns {"ok", "restart", "reason"}.
Json run_update(const Json& row, const std::function<void(const std::string&, double)>& progress,
                const std::atomic<bool>* cancel);

// pdu_core helpers (tests).
std::string clean_app_name(const std::string& name);
bool same_maker(const std::string& publisher, const std::string& other);
bool node_range_ok(const std::string& spec, const std::string& version);
std::string python_version_from_file(const std::vector<unsigned>& file_version);   // "3.12.4", "3.13.0-candidate"

}  // namespace orbit::updates
