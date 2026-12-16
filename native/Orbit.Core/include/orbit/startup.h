#pragma once
// Startup apps (native/APPS_ENGINE_PLAN.md §3), better than pdu_core's read_startup_entries &c:
//   kind "run"    the Run keys (you, all users, 32-bit)            switch, delay, remove
//   kind "folder" the Startup folders (you, all users)             switch, delay, remove
//   kind "store"  Store apps' startup tasks (what Task Manager shows) switch
//   kind "task"   scheduled tasks that start at sign-in (not Microsoft's, not this app's own delays):
//                 listed read-only, so you can see them
// Each entry is a JSON object with the Python app's keys (name, command, target, source, sub, key,
// file, enabled, id, publisher, verified, verify_kind, delay) plus kind, hive ("HKCU"/"HKLM"),
// impact, cpu, disk, missing, readonly, group. ids are the Python app's (sha1 of "source|key"), so
// its history entries and delayed-start tasks still match.
//
// Everything is found through Places, which tests point at a test registry key, temp folders and a
// test Task Scheduler folder.
#include <atomic>
#include <map>
#include <string>
#include <utility>

#include "orbit/json.h"

namespace orbit::startup {

struct Places {
    std::wstring reg_prefix;          // "" = the real registry; else HKCU\<prefix>\... (HKLM under <prefix>\HKLM)
    std::wstring user_folder, common_folder;   // the two Startup folders
    std::wstring task_folder = L"\\PRO Driver Updater\\";   // delayed starts (kept from the old name)
    std::wstring startup_info;        // Task Manager's StartupInfo folder
    bool store = true;                // read Store apps' startup tasks
    bool tasks = true;                // read scheduled sign-in tasks
    static Places from_system();
};
const Places& places();
void set_places(const Places& p);   // tests
void reset_places();

// Every entry, sorted by name. Fast: no signatures (verify() fills those in).
Json read_entries();
// Signatures and publishers (WinVerifyTrust, including catalog-signed Windows files), in place.
void verify(Json& entries, const std::atomic<bool>* cancel = nullptr);
// One file: {"status": "Signed"|"Not signed"|"File missing"|"Bad signature"|"Untrusted signer"|
// "Can't verify", "kind": good|warn|bad, "signer", "company"}.
Json verify_file(const std::wstring& path);

// Task Manager's startup impact, measured at the last sign-in.
struct Usage {
    double cpu = 0, disk = 0;   // seconds, bytes
};
// pdu_core.parse_startup_info: one StartupInfo XML -> {program path (lower case): usage}.
std::map<std::string, Usage> parse_startup_info(const std::string& xml);
// pdu_core.boot_impact: (measurements, "") or ({}, "admin" | "missing").
std::pair<std::map<std::string, Usage>, std::string> boot_impact();
std::string impact_level(const Usage* u);   // High | Medium | Low | ""
const Usage* match_impact(const Json& entry, const std::map<std::string, Usage>& impact, Usage& sum);
void add_impact(Json& entries);             // fills impact / cpu / disk (needs admin to read the folder)

// pdu_core.startup_target: the program file a startup command runs.
std::wstring startup_target(const std::wstring& command);

// Delayed starts this app set up: {entry id: seconds}.
std::map<std::string, int> delays();
void add_delays(Json& entries);
// Start the entry `seconds` after sign-in (0: straight away again). Throws std::runtime_error.
void set_delay(Json& entry, int seconds);
// On or off, exactly as Task Manager does it. Throws std::runtime_error (an access problem says "admin").
void set_enabled(Json& entry, bool enabled);
// Remove the entry for good: a Run value is saved to a .reg file first, a shortcut goes to the Recycle
// Bin. Returns the history undo object ({"type": "reg", "file"} / {"type": "recycle", "path"}).
Json remove(const Json& entry);

// The entry with this id, read fresh (null when gone): for undo.
Json find(const std::string& id);

}  // namespace orbit::startup
