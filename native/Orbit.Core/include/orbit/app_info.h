#pragma once
// The app's name and version, and where it keeps its data (same places as the Python app, so
// settings, history and backups carry over).
#include <filesystem>
#include <optional>
#include <string_view>

namespace orbit {

inline constexpr std::wstring_view kAppName = L"Orbit";
// Bump for every release; the GitHub release tag must match (v2.0.0).
inline constexpr std::wstring_view kAppVersion = L"2.0.0";

// %APPDATA%\ProDriverUpdater\settings.json, or the file named by DRIVER_UPDATER_SETTINGS
// (used by tests). Empty when neither variable is set. Mirrors pdu_core.settings_path().
std::optional<std::filesystem::path> settings_path();

}  // namespace orbit
