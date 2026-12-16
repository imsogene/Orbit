#pragma once
// Sizes, counts and ages as the Python app writes them (driver_updater.py's fmt_disk, fmt_bytes,
// fmt_clean_size, plural, fmt_age), and how a Cleanup item is named and remembered
// (clean_item_where, clean_item_key).
#include <cstdint>
#include <string>

#include "orbit/json.h"

namespace orbit {

std::string commas(std::int64_t n);                   // f"{n:,}"
std::string fmt_disk(std::int64_t n);                 // 940 MB, 1.8 GB, 1,024 KB
std::string fmt_bytes(double n, int digits = 1);      // 117.7 MB, 2 KB
std::string fmt_clean_size(std::int64_t n);           // "Zero KB" for 0, else fmt_bytes
std::string plural(std::int64_t n, const std::string& word);   // "12,345 files"
std::string fmt_age(double days);                     // today, yesterday, 5 days ago, 3 months ago

// The place a Cleanup item lives (its path, the folder its paths share, or the drive's Recycle Bin).
std::wstring clean_item_where(const Json& item);
// What a Cleanup item is remembered by when protected (normcase(normpath(first path)), "bin:c:\",
// or "label:...").
std::string clean_item_key(const Json& item);
// os.path.commonpath (ntpath); throws std::invalid_argument where Python raises ValueError.
std::wstring commonpath(const std::vector<std::wstring>& paths);
// A path with the user's own folder shown as ~ (as fit_path starts).
std::wstring tilde_home(const std::wstring& path);

}  // namespace orbit
