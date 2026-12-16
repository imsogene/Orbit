#pragma once
// Move to a new PC (pdu_move): your apps and Orbit's settings in one .orbit file, and back on the new
// PC. Same file format as the Python app ("orbit-move", version 1), so a file made by either opens in
// the other. The file holds program names, versions, publishers and winget ids, and Orbit's settings:
// no passwords, no personal files. It is only written where you choose to save it.
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

#include "orbit/json.h"

namespace orbit::move {

// Writes the .orbit file; returns the bundle. Throws std::runtime_error.
Json export_bundle(const std::filesystem::path& path, const std::function<void(const std::string&)>& note = nullptr);
// Reads one back. Throws std::runtime_error ("That isn't an Orbit move file.").
Json read_bundle(const std::filesystem::path& path);
// The bundle's apps, each with "state": "here" (already installed), "install" (winget can install it)
// or "manual" (download it yourself).
Json plan(const Json& bundle, const std::function<void(const std::string&)>& note = nullptr);
// Install one app with winget, quietly. Returns {"ok", "message"}.
Json install(const std::string& id, const std::string& source,
             const std::function<void(const std::string&, double)>& progress = nullptr,
             const std::atomic<bool>* cancel = nullptr);
// The bundle's Orbit settings laid over the current ones (this PC's own settings kept).
Json apply_settings(const Json& bundle, const Json& current);

// pdu_move._norm
std::string norm(const std::string& name);

}  // namespace orbit::move
