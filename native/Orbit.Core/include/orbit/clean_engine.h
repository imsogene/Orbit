#pragma once
// Cleanup engine 2 (native/CLEAN_ENGINE_PLAN.md): about 60 categories in five groups (Browsers,
// Windows, System, Apps, Advanced), each a read-only scan that lists items, and a clean that removes
// one listed item. An item says exactly what it removes, so the clean only does what the scan showed:
//
//   "files"  paths (files or folders) under "root", optionally only files older than "min_age"
//            seconds; folders it empties are removed when "rmdir". Links are never followed.
//   "sql"    statements run on an app's SQLite database ("db") in one transaction (Windows' own
//            winsqlite3); "rows" is how many rows they remove.
//   "json"   keys removed from a JSON settings file ("file", "keys": [["a", "b"], ...]).
//   "lines"  lines starting with one of "prefixes" removed from a text file ("file").
//   "ini"    keys removed from a section of an INI file ("file", "section", "keys").
//   "reg"    a registry key ("key", e.g. "HKCU\\Software\\..."): its values ("values": names, or
//            "*" for all), or everything in it ("tree": true), backed up to a .reg file first.
//   "path"   entries removed from a PATH registry value ("key", "value", "remove"), backed up first.
//   "api"    a Windows call ("api": "clipboard", "dns", "fontcache", "eventlogs").
//   "bin"    a drive's Recycle Bin ("drive").
//
// The Exclude list is checked before anything is touched; Include adds the user's own folders.
// Everything is found through Places, which tests point at a fake user and a test registry key.
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::clean {

// Where things are. from_system() reads them from Windows; tests make their own.
struct Places {
    std::wstring local, roaming, locallow, home, programdata, windir, systemdrive, desktop, public_desktop,
        start_menu, common_start_menu, program_files_x86;
    std::vector<std::wstring> temp_roots;   // (the existing temp rule's folders)
    std::vector<std::wstring> drives;       // fixed drives' roots ("C:\\")
    // Registry: "" for the real registry; tests give a key under HKCU (e.g. L"Software\\OrbitTest"),
    // and every HKCU\X becomes HKCU\<prefix>\X and every HKLM\X becomes HKCU\<prefix>\HKLM\X.
    std::wstring reg_prefix;
    bool fake = false;   // tests: no API calls, no real Recycle Bin, no running-program checks

    static Places from_system();
};
const Places& places();
void set_places(const Places& p);   // tests
void reset_places();

// What the user chose (clean_options.json beside the settings; the Python app would drop unknown
// settings keys, so these live apart).
struct Include {
    std::wstring path;
    std::wstring pattern = L"*";
    bool subfolders = true;
};
struct Options {
    std::vector<std::wstring> exclude;        // folders or files never touched
    std::vector<Include> include;             // the user's own folders to clean
    std::vector<std::string> keep_cookies;    // sites whose cookies survive ("example.com")
};
std::filesystem::path options_path();
Options load_options();
Options options_from_json(const Json& j);
Json options_to_json(const Options& o);
bool save_options(const Options& o);
// Whether a path is on the Exclude list (the path itself or anything under an excluded folder).
bool excluded(const Options& o, const std::wstring& path);
// A cookie host ("", ".x.com", "x.com", "a.x.com") belongs to a kept site.
bool cookie_kept(const Options& o, const std::string& host);

struct Category {
    std::string id;          // "chrome.history"
    std::string group;       // "Browsers", "Windows", "System", "Apps", "Advanced", "Your folders"
    std::string app;         // "Chrome" (the heading it sits under; "" for none)
    std::string label;       // "Internet history"
    std::string desc;        // one line: what it removes
    bool on = false;         // ticked by default
    bool admin = false;      // needs Orbit to run as administrator
    bool forever = true;     // deleted for good (false: Recycle Bin or undoable)
    std::vector<std::string> processes;   // lower-case exe names that must be closed ("chrome.exe")
    std::string warn;        // a caution shown before cleaning ("" none)
};
// Every category (the user's Include folders added at the end). The page shows those whose scan
// finds something.
std::vector<Category> catalogue(const Options& o);
const Category* find_category(const std::vector<Category>& cats, const std::string& id);

// Read-only: the items one category would clean.
Json scan(const std::string& id, const Options& o, const std::atomic<bool>* cancel = nullptr);
// Clean one item a scan listed. Returns {bytes, files, rows, entries, skipped, recent, excluded,
// errors, backup ("" or the .reg file, for Undo)}. Never throws for in-use or denied files.
Json clean(const Json& item, const Options& o);

// The sites in the browsers' cookie databases, with how many cookies each (for Cookies to keep).
// [{site, cookies, browsers: [...]}] sorted by site.
Json cookie_sites();

// Registry helpers, shared with the tests.
std::wstring map_key(const std::wstring& key);   // apply Places::reg_prefix
bool is_admin();

}  // namespace orbit::clean
