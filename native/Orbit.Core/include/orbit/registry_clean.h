#pragma once
// The registry cleaner (pdu_registry.py, native/OPTIMIZE_ENGINE_PLAN.md §2): the same 15 rules and the
// same "never judged, never offered" safety list, ported and parity-tested on the real registry. Fixing
// does what Python did: recheck, one .reg backup of every key touched (written natively), each change
// verified, a related group's finished changes put back from the backup when one of them fails, and a
// report. (Registry transactions were tried: Windows 11 doesn't run them for the user's hive.)
//
// A finding is a JSON object with the Python app's keys: cat, hive ("HKCU" | "HKLM"), path, value (null:
// the whole key; "" its default value), title, why, target, alt, recheck, kind, group, risk, confidence,
// owner, service, id, machine, tick, locked (only when true), deps, also (more places, fixed together).
#include <atomic>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::regclean {

struct Rule {
    const char* key;
    const char* title;
    const char* risk;
    const char* what;
};
const std::vector<Rule>& rules();

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("Stopped") {}
};

// on_step(rule key, the findings it added). ignore: ids never offered (the registry_ignore setting).
// rule_keys: only these rules (empty: all). Returns {"issues": [...], "report": text, "env": {...}}.
// Throws Cancelled.
Json scan(const std::atomic<bool>* cancel, const std::function<void(const std::string&, const Json&)>& on_step,
          const std::vector<std::string>& ignore = {}, const std::vector<std::string>& rule_keys = {},
          const std::function<void(const std::string&)>& log = nullptr);

// Step 14: the entry still exists and is still broken.
bool still_there(const Json& issue);

// Steps 12-19 for the approved findings. Returns {backup, fixed, skipped, failed: [[issue, why]],
// stopped, rolled_back, unrecovered, report}. Throws std::runtime_error when the backup can't be made
// (then nothing was removed).
Json fix(const Json& issues, const std::wstring& folder, const std::function<void(const std::string&)>& log = nullptr);

std::wstring backups_folder();                       // Backups\Registry beside the settings
std::wstring save_report(const std::string& text, const std::wstring& folder);   // Scan-*.txt, "" when it can't

// The keys as one .reg file (regedit's format, UTF-16), every subkey and value. Throws when a key is missing.
std::string export_key(const std::wstring& hive, const std::wstring& path);    // the key's text, no header
void write_reg(const std::wstring& file, const std::vector<std::string>& chunks);

// Helpers shared with tests
std::string path_state(const std::wstring& raw, bool flavours = true, bool windows_ok = false);   // ok | missing | unknown
std::wstring resolve_path(const std::wstring& raw);
std::optional<std::wstring> command_target(const std::wstring& cmd);
std::optional<std::wstring> norm_guid(const std::wstring& s);
bool windows_type(const std::wstring& progid);

}  // namespace orbit::regclean
