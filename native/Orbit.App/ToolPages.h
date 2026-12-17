#pragma once
// The tool pages (Clean: Cleanup, Purge, Installers; Apps: Uninstaller, Updates, Startup, Move; Drivers; Optimize: Analyze, Registry, Maintenance, Shutdown) as
// plain models, apart from the XAML: what a scan finds, which rows the results list shows, what is
// ticked, and the actions. Scans and actions
// run on a worker thread through the functions scanner() and job() hand out; those work on copies
// and never touch the model, which lives on the UI thread.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "orbit/json.h"

namespace orbit::app {

struct ToolRow {
    std::int64_t key = 0;          // stable across refreshes (the list keeps its place)
    bool group = false;            // a category or project heading
    bool heading = false;          // a section title above categories (no box, not clickable)
    int tick = -1;                 // -1 no box, 0 off, 1 on, 2 some
    bool chevron = false, open = false;
    bool shield = false, shielded = false;
    int indent = 0;
    std::wstring title, sub, right;
    std::wstring path;             // what "Open location" shows; an http(s) address opens in the browser
    std::int64_t icon = 0;         // a picture from the model's icons (0: none)
};

// Program icons a scan found, keyed by the number rows carry: 32-bit BGRA, premultiplied, square.
struct Icons {
    std::mutex lock;
    std::map<std::int64_t, std::pair<int, std::vector<std::uint8_t>>> pixels;   // key -> (size, BGRA)
};

// A second action beside the main one ("Search deeper", "Delay…").
struct Extra {
    std::string key;
    std::wstring label, tip;
    bool enabled = true;
};

// A file to choose before the action runs.
struct Pick {
    bool save = false;
    std::wstring title, type_name, pattern, file_name;   // pattern "*.orbit"
};

// One of a few options to choose before the action runs.
struct Choice {
    std::wstring title, body, primary;
    std::vector<std::wstring> options;
    int preselected = 0;
};

// A number shown in a tile above the results ("0 updates", "2 need a look").
struct Tile {
    std::wstring value, label, tip;
    int tone = 0;   // 0 plain, 1 all good (green), 2 needs a look (amber), 3 something to do (accent)
};

struct Confirm {
    std::wstring title, body, primary;
};

// A scan's progress: what it's doing, and how far (0..1, or < 0 when unknown).
using Progress = std::function<void(const std::wstring& line, double frac)>;
using Scanner = std::function<Json(const std::atomic<bool>& cancel, const Progress& progress)>;
using Job = std::function<Json(const Progress& progress)>;

struct ActResult {
    std::wstring status;               // the status line
    std::optional<Confirm> warning;    // shown when something couldn't be done
    bool back_to_planet = false;       // the results are done with (Cleanup after cleaning)
    std::wstring note;                 // shown on the planet screen afterwards ("Freed 2.8 GB")
};

class ToolModel {
public:
    virtual ~ToolModel() = default;

    virtual Scanner scanner() const = 0;
    virtual void set_result(Json result) = 0;   // on the UI thread, from the scanner's return
    virtual void clear() = 0;
    virtual std::wstring scan_status() const = 0;

    virtual std::vector<ToolRow> rows() const = 0;
    virtual std::pair<std::wstring, std::wstring> header() const = 0;
    virtual std::pair<std::wstring, bool> action() const = 0;     // label, enabled
    virtual std::pair<std::wstring, std::wstring> empty() const = 0;
    virtual std::wstring footer() const = 0;                       // "3 of 12 ticked · 1.2 GB"

    virtual void toggle(std::int64_t key) = 0;                     // its tick box
    virtual void click(std::int64_t key) { toggle(key); }          // the row itself
    virtual std::wstring shield(std::int64_t) { return {}; }      // returns a status line
    virtual void set_filter(const std::wstring& text) { filter_ = text; }

    // Quick choices beside the count: [(label, key)] and which one the ticks match now.
    virtual std::vector<std::pair<std::wstring, std::string>> presets() const { return {}; }
    virtual void preset(const std::string&) {}
    virtual std::string preset_now() const { return {}; }

    virtual std::optional<Confirm> confirm() const = 0;
    virtual Job job() const = 0;
    virtual ActResult finish(const Json& out) = 0;

    // More than one action: the extra buttons, and which action the next pick/choice/confirm/job is
    // for ("" = the main one).
    virtual std::vector<Extra> extras() const { return {}; }
    virtual void choose(const std::string& key) { action_ = key; }
    virtual std::optional<Pick> pick() const { return std::nullopt; }
    virtual void picked(const std::wstring&) {}
    virtual std::optional<Choice> choice() const { return std::nullopt; }
    virtual void chose(int) {}

    virtual std::wstring preset_tip(const std::string& key) const;
    // Start runs the job straight from the planet page, without a scan or a list (Optimize's safe
    // jobs): choose("quick") then job(); finish() takes it back to the planet with a note.
    virtual bool one_click() const { return false; }
    virtual std::wstring start_tip() const {
        return L"Look for what can go. Scanning only reads; nothing changes until you choose";
    }
    virtual std::shared_ptr<Icons> icons() const { return nullptr; }
    // A summary above the results (none: no tiles), and tabs that show different parts of them.
    virtual std::vector<Tile> tiles() const { return {}; }
    virtual std::vector<std::pair<std::wstring, std::string>> views() const { return {}; }   // (label, key)
    virtual std::string view() const { return {}; }
    virtual void set_view(const std::string&) {}
    // What a finished scan leaves for the health score and the Orbit view (the Python app's
    // dash_record): [(key, {updates, items, err, ...})]; failed: the scan itself failed.
    virtual std::vector<std::pair<std::string, Json>> dash(bool /*failed*/) const { return {}; }

protected:
    std::wstring filter_;   // lower-case words typed in the results' search box
    std::string action_;    // the action chosen (see choose)
    bool matches(const std::wstring& text) const;
};

std::unique_ptr<ToolModel> make_cleanup(Json& settings, std::function<void()> save_settings);
std::unique_ptr<ToolModel> make_purge();
std::unique_ptr<ToolModel> make_installers();
std::unique_ptr<ToolModel> make_uninstaller();
std::unique_ptr<ToolModel> make_updates();
std::unique_ptr<ToolModel> make_startup();
std::unique_ptr<ToolModel> make_move(Json& settings, std::function<void()> save_settings);
std::unique_ptr<ToolModel> make_drivers(Json& settings);
std::unique_ptr<ToolModel> make_analyze();
std::unique_ptr<ToolModel> make_registry(Json& settings, std::function<void()> save_settings);
std::unique_ptr<ToolModel> make_maintenance();
std::unique_ptr<ToolModel> make_shutdown(Json& settings, std::function<void()> save_settings);
std::unique_ptr<ToolModel> make_crashes();
std::unique_ptr<ToolModel> make_boot();
std::unique_ptr<ToolModel> make_privacy(Json& settings, std::function<void()> save_settings, std::function<void(bool)> set_alert);
std::unique_ptr<ToolModel> make_health();

}  // namespace orbit::app
