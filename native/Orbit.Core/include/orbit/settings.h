#pragma once
// Orbit's settings file (%APPDATA%\ProDriverUpdater\settings.json), read and written exactly like the
// Python app's pdu_core.load_settings / save_settings: the same keys, the same checks on each value,
// the same defaults, and the same JSON text, so both apps can share one file.
#include <filesystem>
#include <optional>

#include "orbit/json.h"

namespace orbit {

// Check plans, shutdown actions and themes the settings may name (as the Python app's tables).
inline constexpr const char* kCheckPlans[] = {"daily9", "daily13", "daily19", "weekly"};
inline constexpr double kShutdownMaxSeconds = 315360000;   // Windows' limit for shutdown /t (10 years)

// The settings as the Python app loads them: the defaults {"theme": "dark", "blur": 45,
// "sidebar_compact": false}, plus every saved value that passes its check, in the same order.
// Never throws: a missing, damaged or hand-edited file gives the defaults (or what's usable in it).
// now: the current time (seconds since 1970) for the date checks; defaults to the clock.
Json load_settings(std::optional<double> now = std::nullopt);
Json load_settings_from(const std::filesystem::path& file, std::optional<double> now = std::nullopt);
// The same checks on already-parsed JSON text (for tests).
Json sanitize_settings(std::string_view file_bytes, double now);

// Written to settings.json.tmp, flushed to disk, then swapped in, so a crash or power cut can't
// leave a half-written file. Returns false if it couldn't be saved (the Python app ignores that too).
bool save_settings(const Json& data);
bool save_settings_to(const std::filesystem::path& file, const Json& data);

// Seconds since 1970 (Python's time.time()).
double unix_now();

}  // namespace orbit
