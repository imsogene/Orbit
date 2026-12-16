#pragma once
// Uninstaller (native/APPS_ENGINE_PLAN.md §1), better than the Python app's:
//   - registry programs (programs::read_installed_programs, parity-tested) plus Microsoft Store /
//     MSIX apps you can remove (kind "store");
//   - sizes measured from the install folder, not only the program's own guess;
//   - an uninstaller runs inside a Job object, so the wait covers every helper it starts;
//   - leftovers: pdu_core.find_leftovers' rules ported, plus services and scheduled tasks whose
//     program was inside the removed program's folder (offered unticked, backed up first).
#include <atomic>
#include <functional>
#include <string>

#include "orbit/json.h"

namespace orbit::uninstall {

struct Options {
    std::wstring reg_prefix;     // tests: registry under HKCU\<prefix> (see win::reg_path)
    bool store = true;           // list Store apps
    bool services_tasks = true;  // look for leftover services and scheduled tasks
    std::wstring app_dir;        // this app's own folder (never offered); "" = the exe's folder
};
const Options& options();
void set_options(const Options& o);   // tests
void reset_options();

// Every program you can uninstall, sorted by name: the registry's (kind "win32") and Store apps
// (kind "store": package, family, logo).
Json read_programs();
// Install-folder sizes into size_kb (where the folder can be read); progress(done, total).
void measure_sizes(Json& programs, const std::atomic<bool>* cancel,
                   const std::function<void(size_t, size_t)>& progress = nullptr);

// Where the program's icon is: {"path", "index", "kind": "own"|"uninst"|"logo"} or null
// (pdu_core.find_program_icon's search order).
Json icon_source(const Json& program);

// Run one program's uninstaller (or remove a Store app). Returns {"status": "removed"|"cancelled"|
// "failed", "detail"}. Success means its registry entry (or package) is gone.
Json run_uninstall(const Json& program);
std::wstring uninstall_command(const Json& program);   // what run_uninstall runs (win32)

// What the removed programs left behind: [{kind: folder|file|registry|service|task, path, why,
// size, tick}]. installed: what's still installed (read after the uninstall).
Json find_leftovers(const Json& removed, const Json& installed);
// Remove one leftover (Recycle Bin, or backed up first). Returns the history undo object.
// Throws std::runtime_error ("admin" when it needs administrator rights).
Json remove_leftover(const Json& item);

// pdu_core helpers, exposed for tests.
std::string norm_name(const std::wstring& s);
bool never_offered(const std::wstring& name);

}  // namespace orbit::uninstall
