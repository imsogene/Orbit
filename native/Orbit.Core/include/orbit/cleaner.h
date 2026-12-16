#pragma once
#include <functional>
// The Cleanup page's quick categories (pdu_core's System / browser cleaner): what each covers, a
// read-only per-item breakdown, and cleaning one item. Line-by-line ports, with the same safety
// rules: links and junctions are never followed, nothing outside an item's own folder is touched,
// temp files changed in the last 24 hours are kept, locked files are skipped (counted, never fatal).
// Items and stats are JSON objects with the Python app's keys, types and order.
#include <atomic>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::cleaner {

inline constexpr double kTempMinAge = 24 * 3600;   // temp files touched in the last 24 h are left alone

struct Target {
    const char* id;
    const char* label;
    bool on_by_default;
    bool cookies;
    const char* desc;
};
// CLEAN_TARGETS, then the deeper look's four (the Python app adds them for its Cleanup page).
const std::vector<Target>& targets();
const char* about(const std::string& id);   // CLEAN_ABOUT (nullptr if none)

// {"bytes", "files", "skipped", "recent", "errors"}
Json empty_stats();
// Measure (remove = false) or delete everything under root. Never removes root itself, never
// follows links, never throws: locked or denied files are counted in "skipped".
// skip: paths never touched, counted in "excluded" (the Exclude list); empty: none (as Python).
using SkipFn = std::function<bool(const std::wstring&)>;
void walk_clean(const std::wstring& root, bool remove, double min_age, Json& stats,
                const SkipFn& skip = {});   // min_age 0: none

std::vector<std::wstring> temp_roots();
std::vector<std::wstring> chromium_profiles(const std::wstring& user_data);
std::wstring browser_user_data(const std::string& browser);   // "chrome" or "edge"
std::vector<std::pair<std::string, std::wstring>> dev_cache_dirs();
std::vector<std::wstring> target_paths(const std::string& id);
Json analyze_target(const std::string& id);   // throws on a Recycle Bin error, as Python
Json clean_target(const std::string& id);

// Everything a category would clean, biggest first. Deletes nothing.
Json clean_items(const std::string& id, const std::atomic<bool>* cancel = nullptr);
// Delete one listed item (throws std::runtime_error when emptying a Recycle Bin fails).
Json clean_item(const std::string& id, const Json& item);

// The Recycle Bin: all drives, or one ("C:\").
std::pair<std::int64_t, std::int64_t> recycle_info(const std::wstring& root = L"");   // (bytes, items); throws
void recycle_empty(const std::wstring& root = L"");                                    // throws

// Fixed (and plugged-in removable) drives: [{letter, label, fs, total, free, used, pct, removable}]
Json list_drives();
// Lower-case names of running programs.
std::vector<std::string> running_processes();

// Move a file or folder to the Recycle Bin (it can be restored from there). Throws
// std::runtime_error, as Python raises OSError.
void recycle(const std::wstring& path);
// Put a file or folder sent to the Recycle Bin back where it was (the newest copy deleted from that
// place). Returns (ok, message).
std::pair<bool, std::string> restore_from_recycle(const std::wstring& path);

// Read-only, for checks: the Recycle Bin's entries whose original folder or name contains `contains`:
// [[deleted from, name, path in the bin, HRESULT of reading "deleted from"]].
Json recycle_bin_entries(const std::wstring& contains);

// fmt_mb: "1,234.57 MB"
std::string fmt_mb(double bytes);

}  // namespace orbit::cleaner
