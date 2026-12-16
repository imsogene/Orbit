#pragma once
// The deeper look (pdu_core's junk finder): old installers, leftover folders of removed programs,
// large files unused for months, duplicates, plus known cache / temp places and the Recycle Bins.
// STRICTLY READ-ONLY: it lists folders, reads sizes, dates and the registry, and reads files only to
// compare possible duplicates. Items are JSON objects with the Python app's keys and order.
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::junk {

// Where things are (junk_context): drive, user, drives, windir, local, roaming, programdata, pf.
struct Context {
    std::wstring drive, user, windir, local, roaming, programdata;
    std::vector<std::wstring> drives, pf;
};
Context context(const std::vector<std::wstring>& drives = {});   // default: Windows' own drive

using Progress = std::function<void(const std::string& text, std::optional<double> fraction)>;

struct Result {
    Json items = Json::array();
    std::int64_t files = 0;
    bool cancelled = false;
};

// scan_junk. programs: read_installed_programs()'s list. now: the time to judge ages by (default:
// the clock). partial: called with the items so far after each part.
Result scan(const Context& ctx, const Json& programs, const std::atomic<bool>& cancel, const Progress& progress,
            std::optional<double> now = std::nullopt, const std::function<void(const Json&)>& partial = nullptr);

std::string verdict_text(const std::string& v);   // "Safe to remove" / "Unsure to delete"

}  // namespace orbit::junk
