#pragma once
// winget for the Apps tools (native/APPS_ENGINE_PLAN.md): winget.exe and its text tables, as the
// Python app does (pdu_core.check_programs_full, _winget_by_name, winget_latest_version,
// run_winget_upgrade). winget's COM API was tried first and refuses callers without package identity
// (0x80073D54), which an unpackaged exe doesn't have. Tests install a fake with set_backend().
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace orbit::wg {

struct Pkg {
    std::string id, name, installed, available, source;   // source: "winget", "msstore" or ""
    bool explicit_ = false;     // cli: winget's second table (pinned / needs explicit targeting)
    bool truncated = false;     // cli: winget cut the name or id short, so it can't be targeted
    bool unknown_version = false;   // the installed version can't be read (winget skips these by default)
};

struct ListResult {
    std::vector<Pkg> upgrades;    // installed, a newer version in a catalog
    std::vector<Pkg> current;     // installed, tracked by winget or the Store, nothing newer
    std::vector<Pkg> untracked;   // installed by their own setup: winget can't compare them
    std::string note;             // what to say about the list ("" = nothing special)
};

struct Found {
    std::string id, version, name;
};

// phase: "download" or "install" ("" = the phase it was in); fraction 0..1, or < 0 when unknown.
using Progress = std::function<void(const std::string& phase, double fraction)>;

struct Outcome {
    bool ok = false;
    bool restart = false;              // installed; a restart finishes it
    bool already = false;              // nothing to do: it was already there
    std::uint32_t code = 0;            // winget's result code (0x8A15....), or the installer's own
    std::string reason;                // why it failed, in plain words
    std::vector<std::string> lines;    // cli: the last lines winget printed
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual std::string kind() const = 0;   // "cli" or "fake"
    // Throws std::runtime_error when winget can't be used at all.
    virtual ListResult list(const std::atomic<bool>* cancel) = 0;
    // A winget-catalog package whose name is exactly this one (letters and digits compared).
    virtual std::optional<Found> find_by_name(const std::string& name) = 0;
    // The newest version of one package id in the winget catalog.
    virtual std::optional<std::string> latest_version(const std::string& id) = 0;
    // upgrade: update what's installed; else install (version "" = newest; source "" = winget).
    virtual Outcome install(const std::string& id, const std::string& version, const std::string& source, bool upgrade,
                            const Progress& progress, const std::atomic<bool>* cancel) = 0;
};

// The backend to use (the command line unless a test set another).
std::shared_ptr<Backend> backend();
std::shared_ptr<Backend> make_cli_backend();
void set_backend(std::shared_ptr<Backend> b);  // tests; nullptr: choose again

bool winget_available();                       // the command line answers `winget --version`

// The plain-words reason for a winget or installer result (pdu_core.WINGET_REASONS / MSI_REASONS /
// update_failure_reason). lines: what the command printed (cli), if anything.
std::string failure_reason(std::uint32_t code, std::uint32_t installer_code, const std::vector<std::string>& lines);

// pdu_core._norm_app: lower case, runs of anything but a-z0-9 as one space, trimmed.
std::string norm_app(const std::string& name);

}  // namespace orbit::wg
