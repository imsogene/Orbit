#pragma once
// The Clean section's tools (Cleanup, Purge, Installers) as plain models, apart from the XAML: what a
// scan finds, which rows the results list shows, what is ticked, and the action. Scans and actions
// run on a worker thread through the functions scanner() and job() hand out; those work on copies
// and never touch the model, which lives on the UI thread.
#include <atomic>
#include <cstdint>
#include <functional>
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
    std::wstring path;             // what "Open location" shows (empty: no button)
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

protected:
    std::wstring filter_;   // lower-case words typed in the results' search box
    bool matches(const std::wstring& text) const;
};

std::unique_ptr<ToolModel> make_cleanup(Json& settings, std::function<void()> save_settings);
std::unique_ptr<ToolModel> make_purge();
std::unique_ptr<ToolModel> make_installers();

}  // namespace orbit::app
