#pragma once
// Activity history (%APPDATA%\ProDriverUpdater\history.json), as the Python app keeps it
// (pdu_core.load_history / _save_history / add_history / mark_history_undone): newest last, at most
// 300 entries, each {t, title, detail, kind, undo (object or null), undone}.
#include <filesystem>
#include <optional>
#include <string>

#include "orbit/json.h"

namespace orbit {

inline constexpr size_t kHistoryMax = 300;

std::filesystem::path history_path();   // empty when there's no settings folder

// The entries that pass the Python app's checks (never throws; a damaged file gives []).
Json load_history();
Json load_history_from(const std::filesystem::path& file);
Json sanitize_history(std::string_view file_bytes);

bool save_history_to(const std::filesystem::path& file, const Json& items);   // keeps the last 300

// Record one change (safe from any thread). undo: how to reverse it, or null.
void add_history(const std::string& title, const std::string& detail = "", const std::string& kind = "other",
                 const Json& undo = Json());
// Mark the entry recorded at time t as undone.
void mark_history_undone(double t);

}  // namespace orbit
