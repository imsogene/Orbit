#pragma once
// Drivers (native/DRIVERS_ENGINE_PLAN.md), better than pdu_core's driver code:
//   installed()      every present device and its driver, through SetupAPI (Python: PowerShell CIM),
//                    with Device Manager's problem code
//   Windows Update   driver updates through the Windows Update Agent's COM interfaces: a search Stop
//                    really stops, per-driver progress, matched to devices by hardware ID
//   the makers       Intel's catalog (and its Wi-Fi page), NVIDIA's and AMD's lookups, checked at the
//                    same time; downloads checked by hash and by signature before their installer opens
//   safety           a restore point (WMI SystemRestore, no PowerShell), the drivers being replaced
//                    exported to Backups\Drivers (pnputil), and rolled back from History's Undo
//
// Devices and updates are JSON objects with the Python app's keys, so its history entries match:
//   device: DeviceName, DeviceClass, Manufacturer, DriverProviderName, DriverVersion, DeviceID,
//           HardWareID (the first one), InfName, DriverDate ("yyyy-mm-dd"), plus HardwareIds,
//           CompatibleIds (lists), Problem (code, 0 = none), ProblemText
//   update: id, title, manufacturer, model, klass, date, size, plus hwid, hidden (Windows Update);
//           source ("wu" | "intel" | "intelwifi" | "nvidia" | "amd"), installed, note, vendor (the
//           maker's download: version, url, sha1 / sha512, ...), device (the DeviceID it's for)
//
// Windows Update and the system calls that change the PC sit behind interfaces, so tests run on fakes
// and never search, install, export, roll back or make a restore point for real.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::drivers {

using Log = std::function<void(const std::string&)>;

// ---- devices ----
Json installed();                                   // sorted by name, like PowerShell's Sort-Object
std::string problem_text(unsigned code);            // Device Manager's words for a CM_PROB_* code
std::string driver_kind(const std::string& klass);  // 'Net' -> 'Network' (the page's groups)
std::vector<long long> full_version(const std::string& v);   // every number, at most 4 ('32.0.101.7092')
std::vector<long long> version3(const std::string& v);     // the first 3 (Intel's package numbers)

// ---- Windows Update ----
struct InstallProgress {
    size_t index = 0;            // which of the ids
    std::string stage;           // "download" | "install"
    int percent = 0;             // of that driver
    int overall = 0;             // of the whole stage
};
struct InstallOutcome {
    int ok = 0, failed = 0;
    bool reboot = false;
    Json results = Json::object();   // update id -> [installed?, result text]
};

class WuBackend {
public:
    virtual ~WuBackend() = default;
    // Every driver update not installed (hidden ones too, flagged "hidden"). Throws std::runtime_error.
    virtual Json search(const std::atomic<bool>* cancel) = 0;
    // Download and install these (ids from search). Throws std::runtime_error (download failed, ...).
    virtual InstallOutcome install(const std::vector<std::string>& ids,
                                   const std::function<void(const InstallProgress&)>& progress,
                                   const std::atomic<bool>* cancel, const Log& log) = 0;
    // Windows Update's own "hide this update". Throws std::runtime_error ("admin" when it needs rights).
    virtual void set_hidden(const std::string& id, bool hidden) = 0;
};
WuBackend& wu();
void set_wu(std::shared_ptr<WuBackend> b);   // tests; nullptr: the real Windows Update

std::string wu_result_text(int code);        // RESULT_TEXT: 2 -> "Succeeded"
std::string wu_error_text(long hr);          // Windows Update's error codes in words

// ---- the PC: restore points, exports, roll back, opening installers ----
struct RestoreResult {
    std::string status;   // created | skipped | off | error
    std::string message;  // created: its time ("14:05")
};
class System {
public:
    virtual ~System() = default;
    virtual Json devices() { return installed(); }          // the scan's device list
    virtual RestoreResult create_restore_point(const std::string& name);
    virtual bool protection_on();                           // System Protection on for the system drive
    virtual std::pair<bool, std::string> enable_protection();
    virtual std::pair<bool, std::string> export_driver(const std::string& inf, const std::wstring& folder);
    // UpdateDriverForPlugAndPlayDevices with INSTALLFLAG_FORCE. Returns (ok, reboot needed, error text).
    virtual std::tuple<bool, bool, std::string> force_driver(const std::string& hwid, const std::wstring& inf);
    virtual void open(const std::wstring& file);            // the maker's installer (it asks its own questions)
    virtual std::wstring amd_installed_version();           // RadeonSoftwareVersion, newest
};
System& sys();
void set_sys(std::shared_ptr<System> s);   // tests; nullptr: the real one

inline const char* kRestorePointName = "Before driver update (Orbit)";

// ---- the makers ----
Json find_intel_wifi(const Json& installed);
Json find_nvidia_gpus(const Json& installed);
Json find_amd_gpus(const Json& installed);
std::string nvidia_version(const std::string& windows_version);   // '32.0.16.2140' -> '621.40'
bool windows11();

struct IntelBlocked : std::runtime_error {
    using std::runtime_error::runtime_error;
};
Json fetch_intel_catalog();                                        // throws std::runtime_error
Json intel_latest_wifi(const Json& catalog);                       // {version, url, sha1|sha512}; throws (IntelBlocked)
Json intel_catalog_updates(const Json& installed, const Json& catalog, bool win11);
Json fetch_nvidia_latest(const std::string& gpu_name, bool win11); // throws
Json fetch_amd_latest();                                           // throws

// Download a maker's update, check it (Intel: SHA-1 / SHA-512; all: the maker's signature) and return
// the installer to open. A zip is unpacked and its setup picked. Throws std::runtime_error (the file is
// deleted when a check fails).
std::wstring download_vendor(const Json& update, const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                             const std::atomic<bool>* cancel);

// ---- the scan ----
// step(key, text, kind): a scan step finished (installed | wu | intel | nvidia | amd; kind good|warn|bad|"").
using Step = std::function<void(const std::string& key, const std::string& text, const std::string& kind)>;
// {"installed": [...], "updates": [...not hidden...], "hidden": [...], "problems": [devices with a problem,
//  each with "fix": the update id that fixes it, or ""], "errors": [...], "steps": {key: [text, kind]}}
Json scan(const Step& step, const std::atomic<bool>* cancel, const Log& log);

// Updates matched to the devices they replace a driver of: by hardware ID, then by name.
Json devices_for_updates(const Json& installed, const Json& updates);
// Each update gets "device" (DeviceID) and "installed" (version) when a device matches.
void attach_devices(Json& updates, const Json& installed);

// ---- before and after installing ----
std::wstring driver_backups_dir();                 // Backups\Drivers beside the settings
// pnputil /export-driver each device's maker driver (oemNN.inf; one export per package). Copies older
// than keep_days go. Returns [{device, hwid, hwids, version, folder}].
Json backup_drivers(const Json& devices, const Log& log, int keep_days = 120);
// Put backed-up drivers back (Device Manager's Roll Back). Returns (ok, message).
std::pair<bool, std::string> rollback_drivers(const Json& backups);

// The whole install: a restore point (when asked; "off" turns System Protection on first when
// enable_protection), backups (when asked), Windows Update's drivers, then each maker's download and
// installer. History entries as the Python app writes them. A failed restore point stops it before
// anything is installed.
struct InstallOptions {
    bool restore_point = true;
    bool enable_protection = false;
    bool backup = true;
};
struct InstallReport {
    bool stopped_before = false;     // nothing was installed (restore point failed, Stop)
    std::string restore;             // what happened to the restore point (a line for the log)
    InstallOutcome wu;
    int opened = 0;                  // makers' installers opened
    std::vector<std::string> errors; // maker downloads that failed: "NVIDIA: ..."
    Json row_status = Json::object();   // update id -> [kind ok|failed, text]
};
InstallReport install(const Json& updates, const Json& installed, const InstallOptions& opt,
                      const std::function<void(const std::string& id, const std::string& text, double frac)>& progress,
                      const std::atomic<bool>* cancel, const Log& log);

// Hide Windows Update updates (Windows Update's own flag), or offer them again, with a history entry
// (hiding: undo {"type": "wu_hide", "ids"}). Makers' updates are skipped. Returns {done, error, undo};
// throws std::runtime_error ("admin" when it needs rights) when none could be changed.
Json hide_updates(const Json& updates, bool hidden);

}  // namespace orbit::drivers
