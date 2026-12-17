#pragma once
// Orbit updating itself from its GitHub releases (native/RELEASE_PLAN.md §2), as the Python app's
// fetch_latest_release / download_update / unpack_update / install_update did, natively: WinHTTP, a
// SHA-256 check against the .sha256 published beside the download, Orbit's own zip reader, and a
// small OrbitUpdate.exe that swaps the files in once Orbit has closed.
#include <atomic>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::update {

inline constexpr const char* kRepo = "imsogene/ProDriverUpdater";   // (kept: copies only trust this one)
inline constexpr const char* kAsset = "Orbit-win-x64.zip";           // the C++ app's folder, zipped
inline constexpr const char* kApi = "https://api.github.com/repos/imsogene/ProDriverUpdater/releases/latest";
inline constexpr const char* kPage = "https://github.com/imsogene/ProDriverUpdater/releases";

struct Error : std::runtime_error {
    std::string kind;   // none (nothing published), offline, busy (rate limit), bad (a wrong file), fail, cancel
    Error(std::string k, const std::string& what) : std::runtime_error(what), kind(std::move(k)) {}
};

struct Release {
    std::string version, tag, name, page, url, sha_url, published;   // published: "2026-12-16T10:00:00Z"
    std::vector<std::string> notes;   // the first few lines of its notes, as plain text
    std::uint64_t size = 0;
};

std::vector<int> vkey(const std::string& v);   // '8.0.11-rc.1' -> {8, 0, 11, 0}
bool is_newer(const std::string& version, const std::string& than);
std::vector<std::string> notes_lines(const std::string& body, size_t limit = 4);   // release_notes_lines
Release parse_release(const Json& j);                                              // throws Error
bool trusted_url(const std::string& url);   // a download from this repository (under either of its names)

Release latest();   // asks GitHub; throws Error
Release for_version(const std::string& version);   // the release tagged v<version> (its notes); throws Error
// Downloads the release's zip to %TEMP%\ProDriverUpdater-update and checks it: a zip, the size
// GitHub gave, and the SHA-256 published with it. Returns its path. Throws Error.
std::wstring download(const Release& r, const std::function<void(std::uint64_t, std::uint64_t)>& progress, const std::atomic<bool>* cancel);
// Unpacks it beside itself and returns the folder holding Orbit.exe (checked: there, and nothing
// outside the folder). Throws Error.
std::wstring unpack(const std::wstring& zip);
// Starts OrbitUpdate.exe (copied out of Orbit's folder first) to wait for this process to end, swap
// the new files in (the old ones back if anything fails) and start Orbit. The caller then closes.
// Throws Error.
void install(const std::wstring& new_folder);

}  // namespace orbit::update
