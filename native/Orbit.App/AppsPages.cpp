// The Apps section's tools (Uninstaller, Updates, Startup, Move) as models for the results list.
// The engines are in Orbit.Core (uninstall, updates, startup, move); these decide what the list shows,
// what's ticked and what each button does. Scans and actions run on worker threads over copies.
#include "pch.h"
#include "ToolPages.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <filesystem>
#include <thread>

#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/move.h"
#include "orbit/programs.h"
#include "orbit/settings.h"
#include "orbit/startup.h"
#include "orbit/uninstall.h"
#include "orbit/updates.h"
#include "orbit/winget_backend.h"
#include "orbit/winutil.h"

namespace orbit::app {
namespace {

using ::orbit::fs::utf8;
using ::orbit::fs::wide;

std::wstring W(const std::string& s) { return wide(s); }
std::string S(const Json& v, const char* key) { return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string(); }
std::wstring WS(const Json& v, const char* key) { return W(S(v, key)); }
std::int64_t I(const Json& v, const char* key) {
    if (!v.contains(key)) return 0;
    const Json& x = v[key];
    if (x.is_number_integer()) return x.get<std::int64_t>();
    if (x.is_number_float()) return static_cast<std::int64_t>(x.get<double>());
    return 0;
}
bool B(const Json& v, const char* key) { return v.contains(key) && v[key].is_boolean() && v[key].get<bool>(); }

std::wstring plural_w(std::int64_t n, const std::string& word) { return W(plural(n, word)); }

std::wstring join_lines(const std::vector<std::wstring>& items, size_t most = 12) {
    std::wstring out;
    for (size_t i = 0; i < items.size() && i < most; ++i) out += (i ? L"\n" : L"") + std::wstring(L"• ") + items[i];
    if (items.size() > most) out += L"\n… and " + std::to_wstring(items.size() - most) + L" more";
    return out;
}

std::wstring why_text(const std::string& what) {
    if (what == "admin") return L"needs administrator rights (run Orbit as administrator)";
    return W(what);
}

ToolRow heading(std::int64_t key, const std::wstring& title, const std::wstring& right = L"") {
    ToolRow r;
    r.key = key;
    r.heading = true;
    r.title = title;
    r.right = right;
    return r;
}

// An icon for a row, read on the scan's thread: the program's own picture at 48 px.
void load_icon(Icons& icons, std::int64_t key, const Json& src) {
    if (src.is_null() || !src.is_object()) return;
    auto px = win::icon_bgra(WS(src, "path"), static_cast<int>(I(src, "index")), 48);
    if (px.empty()) return;
    std::lock_guard g(icons.lock);
    icons.pixels[key] = {48, std::move(px)};
}

// Windows' plain program icon, for rows whose program has none of its own (so the list lines up).
constexpr std::int64_t kPlainIcon = (std::numeric_limits<std::int64_t>::max)();
void load_plain_icon(Icons& icons) {
    wchar_t sys[MAX_PATH]{};
    ::GetSystemDirectoryW(sys, MAX_PATH);
    load_icon(icons, kPlainIcon, Json{{"path", utf8(std::wstring(sys) + L"\\shell32.dll")}, {"index", 2}});
}
bool has_icon(const std::shared_ptr<Icons>& icons, std::int64_t key) {
    std::lock_guard g(icons->lock);
    return icons->pixels.count(key) > 0;
}

// An update row's picture, keyed by the program it's for (its name and id), so every list that
// shows that program finds it.
std::int64_t update_icon_key(const Json& r) {
    const auto h = std::hash<std::string>{}(S(r, "name") + "|" + S(r, "id"));
    return static_cast<std::int64_t>(h & 0x3FFFFFFFFFFFFFFFull) | 1;
}
// Where a runtime row says its program is: "Location: C:\...\python.exe. ..." or "Installed at: ...".
std::wstring runtime_exe(const Json& r) {
    std::wstring note = WS(r, "note");
    size_t at = note.find(L"Location: ");
    size_t skip = 10;
    if (at == std::wstring::npos) {
        at = note.find(L"Installed at: ");
        skip = 14;
    }
    if (at == std::wstring::npos) return {};
    std::wstring path = note.substr(at + skip);
    if (size_t end = path.find(L". "); end != std::wstring::npos) path = path.substr(0, end);
    while (!path.empty() && (path.back() == L'.' || path.back() == L' ')) path.pop_back();
    if (fs::isfile(path)) return path;
    if (fs::isdir(path) && fs::isfile(path + L"\\node.exe")) return path + L"\\node.exe";   // (npm: its Node.js)
    const std::wstring low = fs::py_lower(path);
    if (size_t d = low.find(L"\\dotnet\\"); d != std::wstring::npos && fs::isfile(path.substr(0, d) + L"\\dotnet\\dotnet.exe"))
        return path.substr(0, d) + L"\\dotnet\\dotnet.exe";
    return {};
}
void load_update_icons(Icons& icons, Json& results, const std::atomic<bool>& cancel) {
    const Json progs = results.contains("progs") && results["progs"].is_array() ? results["progs"] : Json::array();
    auto one = [&](Json& rows) {
        if (!rows.is_array()) return;
        Json copy = rows;
        updates::match_installed(copy, progs);
        for (auto& r : copy) {
            if (cancel) return;
            const std::int64_t key = update_icon_key(r);
            {
                std::lock_guard g(icons.lock);
                if (icons.pixels.count(key)) continue;
            }
            Json src = S(r, "icon_ref").empty() ? Json() : uninstall::icon_source(Json{{"icon", S(r, "icon_ref")}});
            if (src.is_null()) {
                const std::wstring exe = runtime_exe(r);
                if (!exe.empty()) src = Json{{"path", utf8(exe)}, {"index", 0}};
            }
            load_icon(icons, key, src);
        }
    };
    for (const char* key : {"programs", "python", "node", "dotnet", "vc"}) {
        if (!results.contains(key) || !results[key].is_object()) continue;
        Json& r = results[key];
        for (const char* list : {"outdated", "current", "untracked", "rows"})
            if (r.contains(list)) one(r[list]);
    }
}

// ============================================================================================================
// Uninstaller: your programs (with icons and measured sizes), uninstall the ticked ones one after
// another, then what they left behind.

class Uninstaller final : public ToolModel {
public:
    Scanner scanner() const override {
        auto icons = icons_;
        return [icons](const std::atomic<bool>& cancel, const Progress& progress) {
            progress(L"Reading your programs…", -1);
            Json progs = uninstall::read_programs();
            if (cancel) return Json();
            progress(L"Measuring their folders…", 0);
            uninstall::measure_sizes(progs, &cancel, [&](size_t done, size_t total) {
                progress(L"Measuring their folders…", total ? 0.6 * double(done) / double(total) : 0);
            });
            {
                std::lock_guard g(icons->lock);
                icons->pixels.clear();
            }
            for (size_t i = 0; i < progs.size() && !cancel; ++i) {
                if (i % 16 == 0) progress(L"Finding their icons…", 0.6 + 0.4 * double(i) / double(progs.size()));
                load_icon(*icons, static_cast<std::int64_t>(i) + 1, uninstall::icon_source(progs[i]));
            }
            return Json{{"programs", progs}};
        };
    }

    void set_result(Json result) override {
        programs_ = result.value("programs", Json::array());
        ticked_.clear();
        stage_ = Stage::Programs;
        leftovers_ = Json::array();
    }
    void clear() override {
        programs_ = Json::array();
        leftovers_ = Json::array();
        ticked_.clear();
        lticked_.clear();
        stage_ = Stage::Programs;
    }
    std::wstring scan_status() const override {
        return L"Found " + plural_w(static_cast<std::int64_t>(programs_.size()), "program") + L". Tick the ones to uninstall.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        if (stage_ == Stage::Leftovers) {
            for (size_t i = 0; i < leftovers_.size(); ++i) {
                const Json& it = leftovers_[i];
                const std::string kind = S(it, "kind");
                const std::wstring path = WS(it, "path");
                if (!matches(path + L" " + WS(it, "why"))) continue;
                ToolRow r;
                r.key = static_cast<std::int64_t>(i) + 1;
                r.tick = lticked_.count(i) ? 1 : 0;
                r.title = kind == "service" ? L"Service: " + path : kind == "task" ? L"Scheduled task: " + path : path;
                r.sub = WS(it, "why");
                if (kind == "registry") r.sub += L" · registry, backed up first";
                if (kind == "service" || kind == "task") r.sub += L" · saved first";
                r.right = I(it, "size") > 0 ? W(fmt_disk(I(it, "size"))) : L"";
                if (kind == "folder" || kind == "file") r.path = path;
                out.push_back(std::move(r));
            }
            return out;
        }
        const bool has_store = any_store_present();
        for (int pass = 0; pass < 2; ++pass) {
            bool head = false;
            for (size_t i = 0; i < programs_.size(); ++i) {
                const Json& e = programs_[i];
                const bool store = S(e, "kind") == "store";
                if (store != (pass == 1)) continue;
                const std::wstring name = WS(e, "name"), pub = WS(e, "publisher");
                if (!matches(name + L" " + pub)) continue;
                if (has_store && !head) {
                    out.push_back(heading(-1 - pass, pass ? L"MICROSOFT STORE APPS" : L"PROGRAMS"));
                    head = true;
                }
                ToolRow r;
                r.key = static_cast<std::int64_t>(i) + 1;
                r.icon = r.key;
                r.tick = B(e, "no_remove") ? -1 : ticked_.count(i) ? 1 : 0;
                r.title = name;
                std::vector<std::wstring> bits;
                if (!pub.empty()) bits.push_back(pub);
                if (!S(e, "version").empty()) bits.push_back(WS(e, "version"));
                if (!S(e, "date").empty()) bits.push_back(L"installed " + WS(e, "date"));
                if (B(e, "no_remove")) bits.push_back(L"Windows says it can't be removed");
                else if (B(e, "risky")) bits.push_back(L"careful: part of Windows, a driver or a runtime other programs use");
                for (size_t b = 0; b < bits.size(); ++b) r.sub += (b ? L" · " : L"") + bits[b];
                const std::int64_t kb = I(e, "size_kb");
                r.right = kb > 0 ? W(fmt_disk(kb * 1024)) : L"";
                const std::wstring loc = WS(e, "location");
                if (!loc.empty() && !store && fs::isdir(loc)) r.path = loc;
                out.push_back(std::move(r));
            }
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        if (stage_ == Stage::Leftovers)
            return {L"What they left behind",
                    plural_w(static_cast<std::int64_t>(leftovers_.size()), "leftover") +
                        L" found. Folders and shortcuts go to the Recycle Bin; registry keys, services and tasks are saved first, so all of it can be undone."};
        std::int64_t kb = 0;
        for (auto& e : programs_) kb += I(e, "size_kb");
        return {L"Your programs", plural_w(static_cast<std::int64_t>(programs_.size()), "program") + L" · " + W(fmt_disk(kb * 1024)) +
                                      L" in all. Sizes are measured from each program's folder where Windows lets Orbit read it."};
    }
    std::pair<std::wstring, bool> action() const override {
        if (stage_ == Stage::Leftovers) return {L"Remove leftovers (" + std::to_wstring(lticked_.size()) + L")", !lticked_.empty()};
        return {L"Uninstall (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override {
        if (stage_ == Stage::Leftovers) return {L"Nothing left behind", L"Nothing matches the filter."};
        return {L"No programs", L"Nothing matches the filter."};
    }
    std::wstring footer() const override {
        if (stage_ == Stage::Leftovers) {
            std::int64_t bytes = 0;
            for (auto i : lticked_) bytes += I(leftovers_[i], "size");
            return std::to_wstring(lticked_.size()) + L" of " + std::to_wstring(leftovers_.size()) + L" ticked" +
                   (bytes ? L" · " + W(fmt_disk(bytes)) : L"");
        }
        std::int64_t kb = 0;
        for (auto i : ticked_) kb += I(programs_[i], "size_kb");
        return std::to_wstring(ticked_.size()) + L" of " + std::to_wstring(programs_.size()) + L" ticked" +
               (kb ? L" · " + W(fmt_disk(kb * 1024)) : L"");
    }

    void toggle(std::int64_t key) override {
        if (key <= 0) return;
        const size_t i = static_cast<size_t>(key - 1);
        if (stage_ == Stage::Leftovers) {
            if (i < leftovers_.size() && !lticked_.erase(i)) lticked_.insert(i);
            return;
        }
        if (i >= programs_.size() || B(programs_[i], "no_remove")) return;
        if (!ticked_.erase(i)) ticked_.insert(i);
    }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        if (stage_ == Stage::Leftovers) return {{L"Suggested", "rec"}, {L"All", "all"}, {L"None", "none"}};
        return {{L"None", "none"}};
    }
    void preset(const std::string& key) override {
        if (stage_ == Stage::Leftovers) {
            lticked_.clear();
            for (size_t i = 0; i < leftovers_.size(); ++i)
                if (key == "all" || (key == "rec" && B(leftovers_[i], "tick"))) lticked_.insert(i);
            return;
        }
        ticked_.clear();
    }
    std::string preset_now() const override {
        if (stage_ == Stage::Leftovers) {
            std::set<size_t> rec;
            for (size_t i = 0; i < leftovers_.size(); ++i)
                if (B(leftovers_[i], "tick")) rec.insert(i);
            if (lticked_.empty()) return "none";
            if (lticked_.size() == leftovers_.size()) return "all";
            return lticked_ == rec ? "rec" : "";
        }
        return ticked_.empty() ? "none" : "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "rec") return L"Tick what's clearly the removed programs' own: not your saves or projects, not services or tasks";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"List your programs. Reading only: nothing is uninstalled until you choose";
    }
    std::shared_ptr<Icons> icons() const override { return icons_; }

    std::optional<Confirm> confirm() const override {
        if (stage_ == Stage::Leftovers) {
            std::vector<std::wstring> serious;
            for (auto i : lticked_) {
                const std::string k = S(leftovers_[i], "kind");
                if (k == "service" || k == "task") serious.push_back(WS(leftovers_[i], "why"));
            }
            if (serious.empty()) return std::nullopt;   // (everything else can be undone)
            return Confirm{L"Remove services or scheduled tasks?",
                           L"These ran programs from the removed program's folder:\n\n" + join_lines(serious) +
                               L"\n\nEach is saved first, so Undo can put it back (a service returns after a restart).",
                           L"Remove"};
        }
        std::vector<std::wstring> names, risky;
        for (auto i : ticked_) {
            names.push_back(WS(programs_[i], "name"));
            if (B(programs_[i], "risky")) risky.push_back(WS(programs_[i], "name"));
        }
        std::wstring body = join_lines(names);
        if (!risky.empty())
            body += L"\n\nCareful: " + join_lines(risky, 4) +
                    L"\nlooks like part of Windows, a driver or a runtime other programs need.";
        body += L"\n\nEach program's own uninstaller runs, one after another. Some show their own window and ask you to "
                L"confirm. Afterwards Orbit looks for what they left behind. Uninstalling can't be undone.";
        return Confirm{L"Uninstall " + plural_w(static_cast<std::int64_t>(names.size()), "program") + L"?", body, L"Uninstall"};
    }

    Job job() const override {
        if (stage_ == Stage::Leftovers) {
            Json chosen = Json::array();
            for (auto i : lticked_) chosen.push_back(leftovers_[i]);
            return [chosen](const Progress& progress) {
                Json failed = Json::array();
                int done = 0;
                for (size_t i = 0; i < chosen.size(); ++i) {
                    const Json& it = chosen[i];
                    progress(L"Removing " + WS(it, "path"), double(i) / double(chosen.size()));
                    try {
                        Json undo = uninstall::remove_leftover(it);
                        const std::string k = S(it, "kind");
                        const std::string title = k == "folder"     ? "Removed a leftover folder"
                                                  : k == "file"     ? "Removed a leftover shortcut"
                                                  : k == "registry" ? "Removed a leftover registry key"
                                                  : k == "service"  ? "Removed a leftover service"
                                                                    : "Removed a leftover scheduled task";
                        add_history(title, S(it, "path"), "uninstall", undo);
                        ++done;
                    } catch (const std::exception& e) {
                        failed.push_back({{"path", S(it, "path")}, {"why", e.what()}});
                    }
                }
                return Json{{"stage", "leftovers"}, {"done", done}, {"failed", failed}};
            };
        }
        Json chosen = Json::array();
        for (auto i : ticked_) chosen.push_back(programs_[i]);
        return [chosen](const Progress& progress) {
            Json results = Json::array(), removed = Json::array();
            for (size_t i = 0; i < chosen.size(); ++i) {
                const Json& e = chosen[i];
                progress(L"Uninstalling " + WS(e, "name") + L" (" + std::to_wstring(i + 1) + L" of " + std::to_wstring(chosen.size()) +
                             L"). Follow its own window if one opens.",
                         double(i) / double(chosen.size() + 1));
                Json r;
                try {
                    r = uninstall::run_uninstall(e);
                } catch (const std::exception& ex) {
                    r = {{"status", "failed"}, {"detail", ex.what()}};
                }
                r["name"] = e["name"];
                results.push_back(r);
                if (S(r, "status") == "removed") {
                    removed.push_back(e);
                    std::string detail = S(e, "version");
                    if (!S(e, "publisher").empty()) detail += (detail.empty() ? "" : " ") + S(e, "publisher");
                    add_history("Uninstalled " + S(e, "name"), detail, "uninstall");
                }
            }
            Json left = Json::array();
            if (!removed.empty()) {
                progress(L"Looking for what they left behind…", double(chosen.size()) / double(chosen.size() + 1));
                try {
                    left = uninstall::find_leftovers(removed, uninstall::read_programs());
                } catch (const std::exception&) {
                }
            }
            return Json{{"stage", "uninstall"}, {"results", results}, {"removed", removed}, {"leftovers", left}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        if (S(out, "stage") == "leftovers") {
            const int done = static_cast<int>(I(out, "done"));
            a.status = L"Removed " + plural_w(done, "leftover") + L".";
            a.note = a.status;
            a.back_to_planet = true;
            if (!out["failed"].empty()) {
                std::vector<std::wstring> lines;
                for (auto& f : out["failed"]) lines.push_back(WS(f, "path") + L": " + why_text(S(f, "why")));
                a.warning = Confirm{L"Some leftovers stayed", join_lines(lines), L""};
            }
            clear();
            return a;
        }
        int removed = 0, cancelled = 0, failed = 0;
        bool restart = false;
        std::vector<std::wstring> problems;
        for (auto& r : out["results"]) {
            const std::string st = S(r, "status");
            if (st == "removed") {
                ++removed;
                restart = restart || S(r, "detail") == "restart needed";
            } else if (st == "cancelled") {
                ++cancelled;
            } else {
                ++failed;
                problems.push_back(WS(r, "name") + L": " + WS(r, "detail"));
            }
        }
        std::wstring summary = std::to_wstring(removed) + L" removed, " + std::to_wstring(cancelled) + L" cancelled, " +
                               std::to_wstring(failed) + L" failed.";
        if (restart) summary += L" A restart finishes some of it.";
        if (!problems.empty()) a.warning = Confirm{L"Some programs are still there", join_lines(problems), L""};
        ticked_.clear();
        leftovers_ = out.value("leftovers", Json::array());
        if (!leftovers_.empty()) {
            stage_ = Stage::Leftovers;
            lticked_.clear();
            for (size_t i = 0; i < leftovers_.size(); ++i)
                if (B(leftovers_[i], "tick")) lticked_.insert(i);
            a.status = summary + L" They left " + plural_w(static_cast<std::int64_t>(leftovers_.size()), "thing") + L" behind.";
            return a;
        }
        a.status = summary + (removed ? L" Nothing was left behind." : L"");
        if (removed) {   // the list is out of date now: back to the planet
            a.note = a.status;
            a.back_to_planet = true;
            clear();
        }
        return a;
    }

private:
    enum class Stage { Programs, Leftovers };
    bool any_store_present() const {
        for (auto& e : programs_)
            if (S(e, "kind") == "store") return true;
        return false;
    }
    Json programs_ = Json::array();
    Json leftovers_ = Json::array();
    std::set<size_t> ticked_, lticked_;
    Stage stage_ = Stage::Programs;
    std::shared_ptr<Icons> icons_ = std::make_shared<Icons>();
};

// ============================================================================================================
// Updates: programs (winget), Python, Node.js, .NET and Visual C++, with a deeper search for the
// programs winget can't compare.

class Updates final : public ToolModel {
public:
    Scanner scanner() const override {
        auto icons = icons_;
        return [icons](const std::atomic<bool>& cancel, const Progress& progress) {
            progress(L"Asking winget and the runtimes' release lists…", -1);
            Json out = Json::object();
            std::mutex mu;
            auto run = [&](const char* key, std::function<Json()> fn) {
                Json r;
                try {
                    r = fn();
                } catch (const std::exception& e) {
                    r = {{"error", e.what()}};
                }
                std::lock_guard g(mu);
                out[key] = r;
            };
            std::vector<std::thread> pool;
            pool.emplace_back([&] { run("programs", [] { return updates::check_programs(); }); });
            pool.emplace_back([&] { run("python", [] { return updates::check_python(); }); });
            pool.emplace_back([&] { run("node", [] { return updates::check_node(); }); });
            pool.emplace_back([&] { run("dotnet", [] { return updates::check_dotnet(); }); });
            pool.emplace_back([&] { run("vc", [] { return updates::check_vcredist(); }); });
            pool.emplace_back([&] { run("progs", [] { return programs::read_installed_programs(); }); });
            for (auto& t : pool) t.join();
            if (cancel) return Json();
            progress(L"Finding the programs' icons…", -1);
            load_plain_icon(*icons);
            load_update_icons(*icons, out, cancel);
            if (cancel) return Json();
            return out;
        };
    }
    std::shared_ptr<Icons> icons() const override { return icons_; }

    void set_result(Json result) override {
        groups_.clear();
        ticked_.clear();
        progs_ = result.contains("progs") && result["progs"].is_array() ? result["progs"] : Json::array();
        untracked_ = Json::array();
        deep_done_ = false;
        const std::pair<const char*, const wchar_t*> order[] = {
            {"programs", L"PROGRAMS"}, {"python", L"PYTHON"}, {"node", L"NODE.JS"}, {"dotnet", L".NET"}, {"vc", L"VISUAL C++"}};
        for (auto& [key, title] : order) {
            Group g;
            g.key = key;
            g.title = title;
            const Json& r = result.contains(key) ? result[key] : Json();
            if (r.contains("error")) {
                g.error = WS(r, "error");
            } else if (std::string(key) == "programs") {
                g.rows = r.value("outdated", Json::array());
                current_ = r.value("current", Json::array());
                untracked_ = r.value("untracked", Json::array());
                g.note = WS(r, "note");
                updates::match_installed(g.rows, progs_);
            } else {
                g.rows = r.value("rows", Json::array());
                g.note = WS(r, "note");
            }
            groups_.push_back(std::move(g));
        }
        unchecked_ = Json::array();
        preset("all");
    }
    void clear() override {
        groups_.clear();
        ticked_.clear();
        current_ = untracked_ = unchecked_ = progs_ = Json::array();
    }
    std::vector<std::pair<std::string, Json>> dash(bool failed) const override {
        static const std::map<std::string, std::string> label = {
            {"programs", "pkg:Programs"}, {"python", "pkg:Python"}, {"node", "pkg:Node.js"}, {"dotnet", "pkg:.NET"}, {"vc", "pkg:VC++"}};
        std::vector<std::pair<std::string, Json>> out;
        if (failed) {
            for (const auto& [k, v] : label) out.push_back({v, Json{{"updates", 0}, {"items", 0}, {"err", true}}});
            return out;
        }
        for (const Group& g : groups_) {   // (as the Python pages count: rows marked "update")
            std::int64_t n = 0;
            for (const auto& r : g.rows)
                if (S(r, "status") == "update") ++n;
            const std::int64_t items = static_cast<std::int64_t>(g.rows.size() + (g.key == "programs" ? current_.size() : 0));
            out.push_back({label.at(g.key), Json{{"updates", n}, {"items", items}, {"err", !g.error.empty()}}});
        }
        return out;
    }
    std::wstring scan_status() const override {
        const size_t n = count_updates();
        return n ? L"Found " + plural_w(static_cast<std::int64_t>(n), "update") + L"." : L"Everything Orbit can check is up to date.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        for (size_t g = 0; g < groups_.size(); ++g) {
            const Group& gr = groups_[g];
            std::vector<ToolRow> mine;
            for (size_t i = 0; i < gr.rows.size(); ++i) {
                const Json& r = gr.rows[i];
                const std::string st = S(r, "status");
                if (st == "ok" && gr.key != "programs") continue;   // (shown under Up to date)
                if (!matches(WS(r, "name") + L" " + WS(r, "note") + L" " + WS(r, "id"))) continue;
                mine.push_back(row_for(r, key_of(g, i)));
            }
            if (!gr.error.empty()) {
                ToolRow e;
                e.key = key_of(g, 9999);
                e.title = L"Couldn't check";
                e.sub = gr.error;
                mine.push_back(e);
            }
            if (mine.empty()) continue;
            out.push_back(heading(-static_cast<std::int64_t>(g) - 1, gr.title));
            for (auto& m : mine) out.push_back(std::move(m));
        }
        // what the deeper search found
        {
            std::vector<ToolRow> mine;
            for (size_t i = 0; i < deep_rows_.size(); ++i) {
                const Json& r = deep_rows_[i];
                if (!matches(WS(r, "name") + L" " + WS(r, "note") + L" " + WS(r, "id"))) continue;
                mine.push_back(row_for(r, kDeep + static_cast<std::int64_t>(i)));
            }
            if (!mine.empty()) {
                out.push_back(heading(-50, L"FOUND BY THE DEEPER SEARCH"));
                for (auto& m : mine) out.push_back(std::move(m));
            }
        }
        // up to date and can't compare: folded away until opened
        std::vector<const Json*> ok;
        for (auto& r : current_) ok.push_back(&r);
        for (auto& gr : groups_)
            if (gr.key != "programs")
                for (auto& r : gr.rows)
                    if (S(r, "status") == "ok") ok.push_back(&r);
        add_fold(out, -100, L"Up to date", ok, open_ok_, kOk);
        std::vector<const Json*> cant;
        for (auto& r : unchecked_) cant.push_back(&r);
        if (!deep_done_)
            for (auto& r : untracked_) cant.push_back(&r);
        add_fold(out, -101, deep_done_ ? L"Can't compare" : L"Not checked yet (Search deeper looks these up)", cant, open_cant_, kCant);
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        const size_t n = count_updates();
        std::wstring sub = n ? plural_w(static_cast<std::int64_t>(n), "update") + L" found" : L"No updates found";
        sub += L" · " + plural_w(static_cast<std::int64_t>(current_.size()), "program") + L" up to date";
        if (!groups_.empty() && !groups_[0].note.empty()) sub += L". " + groups_[0].note;
        return {L"Updates", sub};
    }
    std::pair<std::wstring, bool> action() const override {
        return {L"Update (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override {
        return {L"Nothing to show", L"Nothing matches the filter."};
    }
    std::wstring footer() const override { return std::to_wstring(ticked_.size()) + L" ticked"; }

    void toggle(std::int64_t key) override {
        if (key == -100) {
            open_ok_ = !open_ok_;
            return;
        }
        if (key == -101) {
            open_cant_ = !open_cant_;
            return;
        }
        const Json* r = find(key);
        if (!r || !B(*r, "selectable")) return;
        if (!ticked_.erase(key)) ticked_.insert(key);
    }
    void click(std::int64_t key) override { toggle(key); }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"All updates", "all"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        if (key != "all") return;
        for (size_t g = 0; g < groups_.size(); ++g)
            for (size_t i = 0; i < groups_[g].rows.size(); ++i)
                if (B(groups_[g].rows[i], "selectable") && !done_.count(key_of(g, i))) ticked_.insert(key_of(g, i));
        for (size_t i = 0; i < deep_rows_.size(); ++i)
            if (B(deep_rows_[i], "selectable") && !done_.count(kDeep + static_cast<std::int64_t>(i))) ticked_.insert(kDeep + static_cast<std::int64_t>(i));
    }
    std::string preset_now() const override {
        if (ticked_.empty()) return "none";
        size_t all = 0;
        for (size_t g = 0; g < groups_.size(); ++g)
            for (size_t i = 0; i < groups_[g].rows.size(); ++i)
                if (B(groups_[g].rows[i], "selectable") && !done_.count(key_of(g, i))) ++all;
        return ticked_.size() == all ? "all" : "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "all") return L"Tick every update that can be installed from here";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"Look for newer versions. Checking only reads; nothing is installed until you choose";
    }

    std::vector<Extra> extras() const override {
        if (deep_done_ || untracked_.empty()) return {};
        return {{"deep", L"Search deeper",
                 L"Look up the " + std::to_wstring(untracked_.size()) +
                     L" programs winget can't compare, in winget's catalog and on Chocolatey. The first time takes a few minutes; "
                     L"answers are kept for 20 hours.",
                 true}};
    }

    std::optional<Confirm> confirm() const override {
        if (action_ == "deep") return std::nullopt;
        std::vector<std::wstring> names;
        for (auto k : ticked_)
            if (const Json* r = find(k)) names.push_back(WS(*r, "name") + L"  " + WS(*r, "installed") + L" → " + WS(*r, "latest"));
        return Confirm{L"Install " + plural_w(static_cast<std::int64_t>(names.size()), "update") + L"?",
                       join_lines(names) +
                           L"\n\nEach one downloads and installs quietly, one after another. Close those programs first. Updates "
                           L"can't be undone from Orbit.",
                       L"Update"};
    }

    Job job() const override {
        if (action_ == "deep") {
            Json untracked = untracked_, progs = progs_;
            return [untracked, progs](const Progress& progress) {
                progress(L"Looking them up…", 0);
                Json r = updates::deep_search(untracked, progs, nullptr, [&](size_t done, size_t total) {
                    progress(L"Looked up " + std::to_wstring(done) + L" of " + std::to_wstring(total), total ? double(done) / double(total) : 0);
                });
                return Json{{"stage", "deep"}, {"result", r}};
            };
        }
        std::vector<std::pair<std::int64_t, Json>> chosen;
        for (auto k : ticked_)
            if (const Json* r = find(k)) chosen.emplace_back(k, *r);
        return [chosen](const Progress& progress) {
            Json results = Json::array();
            for (size_t i = 0; i < chosen.size(); ++i) {
                const Json& r = chosen[i].second;
                const std::wstring name = WS(r, "name");
                const double base = double(i) / double(chosen.size()), span = 1.0 / double(chosen.size());
                progress(L"Updating " + name + L"…", base);
                Json res = updates::run_update(r, [&](const std::string& phase, double f) {
                    const std::wstring what = phase == "download" ? L"Downloading " : L"Installing ";
                    const double local = phase == "download" ? (f < 0 ? 0.1 : 0.6 * f) : (f < 0 ? 0.7 : 0.6 + 0.4 * f);
                    progress(what + name + (f >= 0 ? L" (" + std::to_wstring(static_cast<int>(f * 100)) + L"%)" : L"…"), base + span * local);
                }, nullptr);
                if (B(res, "ok")) {
                    const std::string latest = S(r, "latest"), installed = S(r, "installed");
                    add_history("Updated " + S(r, "name") + (latest.empty() || latest == "-" ? "" : " to " + latest),
                                installed.empty() || installed == "-" ? "" : "from " + installed, "update");
                }
                res["key"] = chosen[i].first;
                results.push_back(res);
            }
            return Json{{"stage", "update"}, {"results", results}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        if (S(out, "stage") == "deep") {
            const Json& r = out["result"];
            deep_rows_ = r.value("outdated", Json::array());
            updates::match_installed(deep_rows_, progs_);
            unchecked_ = r.value("unchecked", Json::array());
            deep_done_ = true;
            for (size_t i = 0; i < deep_rows_.size(); ++i)
                if (B(deep_rows_[i], "selectable")) ticked_.insert(kDeep + static_cast<std::int64_t>(i));
            a.status = deep_rows_.empty() ? L"The deeper search found nothing newer."
                                          : L"The deeper search found " + plural_w(static_cast<std::int64_t>(deep_rows_.size()), "more update") + L".";
            return a;
        }
        int ok = 0, failed = 0;
        bool restart = false;
        std::vector<std::wstring> problems;
        for (auto& res : out["results"]) {
            const std::int64_t k = I(res, "key");
            ticked_.erase(k);
            done_[k] = B(res, "ok") ? std::wstring(B(res, "restart") ? L"Updated · restart to finish" : L"Updated") : L"Failed: " + WS(res, "reason");
            if (B(res, "ok")) {
                ++ok;
                restart = restart || B(res, "restart");
            } else {
                ++failed;
                if (const Json* r = find(k)) problems.push_back(WS(*r, "name") + L": " + WS(res, "reason"));
            }
        }
        a.status = L"Updated " + std::to_wstring(ok) + L" of " + std::to_wstring(ok + failed) + L"." +
                   (restart ? L" A restart finishes some of them." : L"");
        if (!problems.empty()) a.warning = Confirm{L"Some updates didn't install", join_lines(problems), L""};
        return a;
    }

private:
    struct Group {
        std::string key;
        std::wstring title, note, error;
        Json rows = Json::array();
    };
    static constexpr std::int64_t kDeep = 600000, kOk = 700000, kCant = 800000;
    static std::int64_t key_of(size_t g, size_t i) { return 1 + static_cast<std::int64_t>(g) * 100000 + static_cast<std::int64_t>(i); }
    const Json* find(std::int64_t key) const {
        if (key >= kDeep && key < kOk) {
            const size_t i = static_cast<size_t>(key - kDeep);
            return i < deep_rows_.size() ? &deep_rows_[i] : nullptr;
        }
        if (key <= 0 || key >= kDeep) return nullptr;
        const size_t g = static_cast<size_t>((key - 1) / 100000), i = static_cast<size_t>((key - 1) % 100000);
        return g < groups_.size() && i < groups_[g].rows.size() ? &groups_[g].rows[i] : nullptr;
    }
    size_t count_updates() const {
        size_t n = deep_rows_.size();
        for (auto& g : groups_)
            for (auto& r : g.rows)
                if (S(r, "status") == "update" || S(r, "status") == "manual") ++n;
        return n;
    }
    ToolRow row_for(const Json& r, std::int64_t key) const {
        ToolRow row;
        row.key = key;
        const std::string st = S(r, "status");
        auto d = done_.find(key);
        row.tick = d != done_.end() || !B(r, "selectable") ? -1 : ticked_.count(key) ? 1 : 0;
        row.title = WS(r, "name");
        row.icon = picture_for(r);
        const std::wstring inst = WS(r, "installed"), latest = WS(r, "latest");
        row.right = latest != L"-" && !latest.empty() && latest != inst ? inst + L" → " + latest : inst;
        std::wstring sub = d != done_.end() ? d->second : st == "manual"   ? L"Update by hand. " + WS(r, "note")
                                                         : st == "unknown"  ? L"Couldn't compare. " + WS(r, "note")
                                                                            : WS(r, "note");
        if (!S(r, "publisher").empty() && d == done_.end()) sub = WS(r, "publisher") + L" · " + sub;
        row.sub = sub;
        const std::wstring url = WS(r, "url");
        const std::wstring site = WS(r, "site");
        row.path = !url.empty() ? url : site;
        return row;
    }
    void add_fold(std::vector<ToolRow>& out, std::int64_t key, const std::wstring& title, const std::vector<const Json*>& items,
                  bool open, std::int64_t base) const {
        std::vector<ToolRow> kids;
        for (size_t i = 0; i < items.size(); ++i) {
            const Json& r = *items[i];
            if (!matches(WS(r, "name") + L" " + WS(r, "id"))) continue;
            ToolRow k;
            k.key = base + static_cast<std::int64_t>(i);
            k.indent = 1;
            k.title = WS(r, "name");
            k.icon = picture_for(r);
            k.sub = S(r, "status") == "ok" ? WS(r, "id") : WS(r, "note");
            k.right = WS(r, "installed");
            if (!WS(r, "url").empty()) k.path = WS(r, "url");
            kids.push_back(std::move(k));
        }
        if (kids.empty()) return;
        ToolRow g;
        g.key = key;
        g.group = true;
        g.chevron = true;
        g.open = open || !filter_.empty();
        g.title = title;
        g.right = std::to_wstring(kids.size());
        out.push_back(std::move(g));
        if (open || !filter_.empty())
            for (auto& k : kids) out.push_back(std::move(k));
    }
    std::int64_t picture_for(const Json& r) const {
        const std::int64_t key = update_icon_key(r);
        return has_icon(icons_, key) ? key : kPlainIcon;
    }
    std::shared_ptr<Icons> icons_ = std::make_shared<Icons>();
    std::vector<Group> groups_;
    Json current_ = Json::array(), untracked_ = Json::array(), unchecked_ = Json::array(), progs_ = Json::array();
    Json deep_rows_ = Json::array();
    std::set<std::int64_t> ticked_;
    std::map<std::int64_t, std::wstring> done_;
    bool deep_done_ = false, open_ok_ = false, open_cant_ = false;
};

// ============================================================================================================
// Startup: what starts when you sign in. Tick entries, then turn them off or on, delay them, or
// remove them; scheduled sign-in tasks are shown so you can see them.

std::wstring fmt_delay(int secs) {
    return secs % 60 == 0 ? std::to_wstring(secs / 60) + L" min" : std::to_wstring(secs) + L" s";
}

class Startup final : public ToolModel {
public:
    Scanner scanner() const override {
        auto icons = icons_;
        return [icons](const std::atomic<bool>& cancel, const Progress& progress) {
            progress(L"Reading what starts with Windows…", -1);
            Json e = startup::read_entries();
            if (cancel) return Json();
            progress(L"Checking each program's signature…", -1);
            startup::verify(e, &cancel);
            if (cancel) return Json();
            startup::add_impact(e);
            startup::add_delays(e);
            // each program's own icon, keyed like its row
            {
                std::lock_guard g(icons->lock);
                icons->pixels.clear();
            }
            load_plain_icon(*icons);
            for (size_t i = 0; i < e.size() && !cancel; ++i) {
                const std::wstring target = WS(e[i], "target");
                if (!target.empty() && fs::isfile(target))
                    load_icon(*icons, static_cast<std::int64_t>(i) + 1, Json{{"path", utf8(target)}, {"index", 0}});
            }
            return Json{{"entries", e}};
        };
    }
    std::shared_ptr<Icons> icons() const override { return icons_; }
    void set_result(Json result) override {
        entries_ = result.value("entries", Json::array());
        ticked_.clear();
    }
    void clear() override {
        entries_ = Json::array();
        ticked_.clear();
    }
    std::vector<std::pair<std::string, Json>> dash(bool failed) const override {
        std::int64_t on = 0, bad = 0;
        for (auto& e : entries_) {
            if (B(e, "enabled")) ++on;
            if (S(e, "verify_kind") == "bad") ++bad;
        }
        return {{"startup", Json{{"apps", static_cast<std::int64_t>(entries_.size())}, {"enabled", on}, {"err", failed}, {"unverified", bad}}}};
    }
    std::wstring scan_status() const override {
        int on = 0;
        for (auto& e : entries_)
            if (!B(e, "readonly") && is_on(e)) ++on;
        return plural_w(on, "app") + L" start when you sign in.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        const std::pair<const char*, const wchar_t*> groups[] = {
            {"apps", L"START WHEN YOU SIGN IN"}, {"store", L"MICROSOFT STORE APPS"}, {"tasks", L"SCHEDULED AT SIGN-IN (SHOWN ONLY)"}};
        for (size_t g = 0; g < 3; ++g) {
            std::vector<ToolRow> mine;
            for (size_t i = 0; i < entries_.size(); ++i) {
                const Json& e = entries_[i];
                if (S(e, "group") != groups[g].first) continue;
                if (!matches(WS(e, "name") + L" " + WS(e, "publisher") + L" " + WS(e, "command"))) continue;
                ToolRow r;
                r.key = static_cast<std::int64_t>(i) + 1;
                r.icon = has_icon(icons_, r.key) ? r.key : kPlainIcon;
                r.tick = B(e, "readonly") ? -1 : ticked_.count(i) ? 1 : 0;
                r.title = WS(e, "name");
                std::vector<std::wstring> bits;
                if (!S(e, "publisher").empty()) bits.push_back(WS(e, "publisher"));
                bits.push_back(WS(e, "verified"));
                if (!S(e, "impact").empty()) bits.push_back(WS(e, "impact") + L" impact");
                bits.push_back(WS(e, "source"));
                for (size_t b = 0; b < bits.size(); ++b) r.sub += (b ? L" · " : L"") + bits[b];
                const int delay = static_cast<int>(I(e, "delay"));
                r.right = B(e, "missing") ? L"Program missing" : delay ? L"After " + fmt_delay(delay) : is_on(e) ? L"On" : L"Off";
                const std::wstring target = WS(e, "target");
                if (!target.empty() && fs::isfile(target)) r.path = target;
                mine.push_back(std::move(r));
            }
            if (mine.empty()) continue;
            out.push_back(heading(-static_cast<std::int64_t>(g) - 1, groups[g].second));
            for (auto& m : mine) out.push_back(std::move(m));
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        int on = 0, off = 0, look = 0;
        std::string impact_note;
        for (auto& e : entries_) {
            if (B(e, "readonly")) continue;
            (is_on(e) ? on : off)++;
            if (needs_look(e)) ++look;
            impact_note = S(e, "impact_note");
        }
        std::wstring sub = std::to_wstring(on) + L" on · " + std::to_wstring(off) + L" off";
        if (look) sub += L" · " + std::to_wstring(look) + L" need a look (missing or unsigned)";
        if (impact_note == "admin") sub += L". Startup impact shows when Orbit runs as administrator.";
        return {L"Startup apps", sub};
    }
    std::pair<std::wstring, bool> action() const override {
        auto [on, off] = counts();
        if (on) return {L"Turn off (" + std::to_wstring(on) + L")", true};
        return {L"Turn on (" + std::to_wstring(off) + L")", off > 0};
    }
    std::pair<std::wstring, std::wstring> empty() const override {
        return {L"Nothing starts with Windows", L"Nothing matches the filter."};
    }
    std::wstring footer() const override { return std::to_wstring(ticked_.size()) + L" ticked"; }

    void toggle(std::int64_t key) override {
        if (key <= 0) return;
        const size_t i = static_cast<size_t>(key - 1);
        if (i >= entries_.size() || B(entries_[i], "readonly")) return;
        if (!ticked_.erase(i)) ticked_.insert(i);
    }
    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Needs a look", "look"}, {L"All on", "on"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        for (size_t i = 0; i < entries_.size(); ++i) {
            const Json& e = entries_[i];
            if (B(e, "readonly")) continue;
            if ((key == "look" && needs_look(e)) || (key == "on" && is_on(e))) ticked_.insert(i);
        }
    }
    std::string preset_now() const override {
        if (ticked_.empty()) return "none";
        std::set<size_t> look, on;
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (B(entries_[i], "readonly")) continue;
            if (needs_look(entries_[i])) look.insert(i);
            if (is_on(entries_[i])) on.insert(i);
        }
        return ticked_ == look ? "look" : ticked_ == on ? "on" : "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "look") return L"Tick entries whose program is missing or isn't signed";
        if (key == "on") return L"Tick everything that starts now";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"See what starts with Windows. Reading only: nothing changes until you choose";
    }

    std::vector<Extra> extras() const override {
        auto [on, off] = counts();
        std::vector<Extra> x;
        if (on && off) x.push_back({"on", L"Turn on (" + std::to_wstring(off) + L")", L"Start the ticked ones that are off", true});
        bool movable = !ticked_.empty();
        for (auto i : ticked_) {
            const std::string k = S(entries_[i], "kind");
            movable = movable && (k == "run" || k == "folder");
        }
        x.push_back({"delay", L"Delay…", movable ? L"Start them a little after you sign in, so Windows is ready sooner"
                                               : L"Only Run-key and Startup-folder entries can be delayed",
                     movable});
        x.push_back({"remove", L"Remove…", movable ? L"Take them out of startup for good (saved first, so Undo puts them back)"
                                                 : L"Only Run-key and Startup-folder entries can be removed here",
                     movable});
        return x;
    }
    std::optional<Choice> choice() const override {
        if (action_ != "delay") return std::nullopt;
        return Choice{L"Start them later?",
                      L"They start this long after you sign in, through a Task Scheduler task. Their normal start is switched off meanwhile.",
                      L"Delay",
                      {L"Straight away (no delay)", L"30 seconds", L"1 minute", L"2 minutes", L"5 minutes"},
                      2};
    }
    void chose(int i) override {
        static const int secs[] = {0, 30, 60, 120, 300};
        delay_ = secs[(std::max)(0, (std::min)(i, 4))];
    }
    std::optional<Confirm> confirm() const override {
        if (action_ != "remove") return std::nullopt;
        std::vector<std::wstring> names;
        for (auto i : ticked_) names.push_back(WS(entries_[i], "name"));
        return Confirm{L"Remove " + plural_w(static_cast<std::int64_t>(names.size()), "startup entry") + L"?",
                       join_lines(names) + L"\n\nThe programs stay installed; they just won't start with Windows. Each entry is "
                                           L"saved first (shortcuts go to the Recycle Bin), so Undo can put it back.",
                       L"Remove"};
    }

    Job job() const override {
        std::vector<Json> chosen;
        for (auto i : ticked_) chosen.push_back(entries_[i]);
        const std::string act = action_.empty() ? (counts().first ? "off" : "on") : action_;
        const int delay = delay_;
        return [chosen, act, delay](const Progress& progress) {
            Json failed = Json::array();
            int done = 0;
            for (size_t i = 0; i < chosen.size(); ++i) {
                Json e = chosen[i];
                const std::string name = S(e, "name");
                progress(W(name), double(i) / double(chosen.size()));
                try {
                    if (act == "off" || act == "on") {
                        const bool want = act == "on";
                        if (want == is_on(e)) continue;
                        if (!want && I(e, "delay")) startup::set_delay(e, 0);   // a delayed start switched off: its task goes too
                        startup::set_enabled(e, want);
                        add_history(name + (want ? " will start" : " no longer starts") + " with Windows", S(e, "source"), "startup",
                                    {{"type", "startup"}, {"id", e["id"]}, {"enabled", !want}});
                    } else if (act == "delay") {
                        const int prev = static_cast<int>(I(e, "delay"));
                        const bool was_on = B(e, "enabled");
                        startup::set_delay(e, delay);
                        if (!delay) startup::set_enabled(e, true);
                        add_history(name + " starts " + (delay ? utf8(fmt_delay(delay)) + " after sign-in" : std::string("straight away again")),
                                    "Delayed start", "startup",
                                    prev || was_on ? Json{{"type", "delay"}, {"id", e["id"]}, {"prev", prev}} : Json());
                    } else if (act == "remove") {
                        Json undo = startup::remove(e);
                        add_history("Removed " + name + " from startup", S(e, "source"), "startup", undo);
                    }
                    ++done;
                } catch (const std::exception& ex) {
                    failed.push_back({{"name", name}, {"why", ex.what()}});
                }
            }
            progress(L"Reading the list again…", 1);
            Json fresh = startup::read_entries();
            startup::add_delays(fresh);
            return Json{{"done", done}, {"failed", failed}, {"entries", fresh}, {"act", act}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        // the fresh list keeps the signatures and impact already worked out
        std::map<std::string, Json> old;
        for (auto& e : entries_) old[S(e, "id")] = e;
        Json fresh = out.value("entries", Json::array());
        for (auto& e : fresh) {
            auto it = old.find(S(e, "id"));
            if (it == old.end()) continue;
            for (const char* k : {"publisher", "verified", "verify_kind", "impact", "cpu", "disk", "impact_note"})
                if (it->second.contains(k)) e[k] = it->second[k];
        }
        entries_ = fresh;
        ticked_.clear();
        const std::string act = S(out, "act");
        const int done = static_cast<int>(I(out, "done"));
        a.status = act == "off"     ? L"Turned off " + plural_w(done, "app") + L"."
                   : act == "on"    ? L"Turned on " + plural_w(done, "app") + L"."
                   : act == "delay" ? (delay_ ? L"Delayed " + plural_w(done, "app") + L" by " + fmt_delay(delay_) + L"." : L"Removed the delay.")
                                    : L"Removed " + plural_w(done, "startup entry") + L".";
        if (!out["failed"].empty()) {
            std::vector<std::wstring> lines;
            for (auto& f : out["failed"]) lines.push_back(WS(f, "name") + L": " + why_text(S(f, "why")));
            a.warning = Confirm{L"Some couldn't be changed", join_lines(lines), L""};
        }
        return a;
    }

private:
    static bool is_on(const Json& e) { return B(e, "enabled") || I(e, "delay") > 0; }
    static bool needs_look(const Json& e) {
        return B(e, "missing") || S(e, "verify_kind") == "bad" || S(e, "verified") == "Not signed";
    }
    std::pair<int, int> counts() const {
        int on = 0, off = 0;
        for (auto i : ticked_) (is_on(entries_[i]) ? on : off)++;
        return {on, off};
    }
    std::shared_ptr<Icons> icons_ = std::make_shared<Icons>();
    Json entries_ = Json::array();
    std::set<size_t> ticked_;
    int delay_ = 60;
};

// ============================================================================================================
// Move: save this PC's apps and Orbit's settings to a .orbit file; on the new PC, open it and
// reinstall them with winget.

class Move final : public ToolModel {
public:
    Move(Json& settings, std::function<void()> save) : settings_(settings), save_(std::move(save)) {}

    Scanner scanner() const override {
        return [](const std::atomic<bool>& cancel, const Progress& progress) {
            // what a move file made now would hold (nothing is written)
            const auto tmp = std::filesystem::temp_directory_path() /
                             (L"orbit-move-preview-" + std::to_wstring(GetCurrentProcessId()) + L".orbit");
            Json b = move::export_bundle(tmp, [&](const std::string& s) { progress(W(s) + L"…", -1); });
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            if (cancel) return Json();
            return Json{{"mode", "export"}, {"apps", b["apps"]}};
        };
    }
    void set_result(Json result) override {
        mode_ = S(result, "mode");
        apps_ = result.value("apps", Json::array());
        ticked_.clear();
        state_.clear();
        if (mode_ == "import")
            for (size_t i = 0; i < apps_.size(); ++i)
                if (S(apps_[i], "state") == "install") ticked_.insert(i);
    }
    void clear() override {
        apps_ = Json::array();
        ticked_.clear();
        state_.clear();
        mode_.clear();
    }
    std::wstring scan_status() const override {
        return mode_ == "import" ? L"Read the move file." : L"Ready to save " + plural_w(static_cast<std::int64_t>(apps_.size()), "app") + L".";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        auto add_group = [&](std::int64_t hk, const std::wstring& title, auto pred, bool tickable) {
            std::vector<ToolRow> mine;
            for (size_t i = 0; i < apps_.size(); ++i) {
                const Json& a = apps_[i];
                if (!pred(a)) continue;
                if (!matches(WS(a, "name") + L" " + WS(a, "publisher") + L" " + WS(a, "id"))) continue;
                ToolRow r;
                r.key = static_cast<std::int64_t>(i) + 1;
                auto st = state_.find(i);
                r.tick = tickable && st == state_.end() ? (ticked_.count(i) ? 1 : 0) : -1;
                r.title = WS(a, "name");
                std::vector<std::wstring> bits;
                if (!S(a, "publisher").empty()) bits.push_back(WS(a, "publisher"));
                if (!S(a, "id").empty()) bits.push_back(WS(a, "id") + (S(a, "source") == "msstore" ? L" (Microsoft Store)" : L""));
                if (st != state_.end()) bits.insert(bits.begin(), st->second);
                for (size_t b = 0; b < bits.size(); ++b) r.sub += (b ? L" · " : L"") + bits[b];
                r.right = WS(a, "version");
                if (!S(a, "site").empty()) r.path = WS(a, "site");
                mine.push_back(std::move(r));
            }
            if (mine.empty()) return;
            out.push_back(heading(hk, title, std::to_wstring(mine.size())));
            for (auto& m : mine) out.push_back(std::move(m));
        };
        if (mode_ == "import") {
            add_group(-1, L"INSTALL WITH WINGET", [](const Json& a) { return S(a, "state") == "install"; }, true);
            add_group(-2, L"DOWNLOAD THESE YOURSELF", [](const Json& a) { return S(a, "state") == "manual"; }, false);
            add_group(-3, L"ALREADY ON THIS PC", [](const Json& a) { return S(a, "state") == "here"; }, false);
        } else {
            add_group(-1, L"REINSTALLED WITH WINGET ON THE NEW PC", [](const Json& a) { return !S(a, "id").empty(); }, false);
            add_group(-2, L"YOU'LL DOWNLOAD THESE YOURSELF", [](const Json& a) { return S(a, "id").empty(); }, false);
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        if (mode_ == "import")
            return {L"Moving in" + (from_.empty() ? std::wstring() : L" from " + from_),
                    L"Tick the apps to install here. winget installs them quietly, one after another."};
        int w = 0;
        for (auto& a : apps_)
            if (!S(a, "id").empty()) ++w;
        return {L"Moving to a new PC",
                L"Save a move file, then open it in Orbit on the new PC: " + std::to_wstring(w) + L" of " +
                    std::to_wstring(apps_.size()) + L" apps can be reinstalled there with winget. It holds names, versions and "
                    L"Orbit's settings; no passwords or personal files."};
    }
    std::pair<std::wstring, bool> action() const override {
        if (mode_ == "import") return {L"Install (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
        return {L"Save move file…", !apps_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override { return {L"No apps", L"Nothing matches the filter."}; }
    std::wstring footer() const override {
        if (mode_ == "import") return std::to_wstring(ticked_.size()) + L" ticked";
        return plural_w(static_cast<std::int64_t>(apps_.size()), "app");
    }

    void toggle(std::int64_t key) override {
        if (mode_ != "import" || key <= 0) return;
        const size_t i = static_cast<size_t>(key - 1);
        if (i >= apps_.size() || S(apps_[i], "state") != "install" || state_.count(i)) return;
        if (!ticked_.erase(i)) ticked_.insert(i);
    }
    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        if (mode_ != "import") return {};
        return {{L"All", "all"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        if (key == "all")
            for (size_t i = 0; i < apps_.size(); ++i)
                if (S(apps_[i], "state") == "install" && !state_.count(i)) ticked_.insert(i);
    }
    std::string preset_now() const override {
        if (ticked_.empty()) return "none";
        size_t all = 0;
        for (size_t i = 0; i < apps_.size(); ++i)
            if (S(apps_[i], "state") == "install" && !state_.count(i)) ++all;
        return ticked_.size() == all ? "all" : "";
    }
    std::wstring start_tip() const override {
        return L"List the apps a move file would hold. Nothing is saved until you choose where";
    }

    std::vector<Extra> extras() const override {
        std::vector<Extra> x{{"open", L"Open a move file…", L"On the new PC: open the .orbit file you saved on the old one", true}};
        if (mode_ == "import" && bundle_.contains("settings"))
            x.push_back({"settings", L"Use its Orbit settings", L"Take Orbit's settings from the move file (this PC's own window and profile settings stay)", true});
        return x;
    }
    std::optional<Pick> pick() const override {
        if (action_.empty() && mode_ != "import")
            return Pick{true, L"Save the move file", L"Orbit move file", L"*.orbit", L"My apps.orbit"};
        if (action_ == "open") return Pick{false, L"Open a move file", L"Orbit move file", L"*.orbit", L""};
        return std::nullopt;
    }
    void picked(const std::wstring& path) override { path_ = path; }
    std::optional<Confirm> confirm() const override {
        if (action_ == "settings")
            return Confirm{L"Use the move file's settings?",
                           L"Orbit's settings from the old PC replace the ones here (theme, schedules, what Cleanup ticks…). This "
                           L"PC's own window, profile and Autopilot settings stay.",
                           L"Use them"};
        if (action_.empty() && mode_ == "import") {
            std::vector<std::wstring> names;
            for (auto i : ticked_) names.push_back(WS(apps_[i], "name"));
            return Confirm{L"Install " + plural_w(static_cast<std::int64_t>(names.size()), "app") + L"?",
                           join_lines(names) + L"\n\nwinget installs each one quietly, one after another, from its usual source.",
                           L"Install"};
        }
        return std::nullopt;
    }

    Job job() const override {
        const std::wstring path = path_;
        if (action_ == "open")
            return [path](const Progress& progress) {
                Json b = move::read_bundle(path);
                Json plan = move::plan(b, [&](const std::string& s) { progress(W(s) + L"…", -1); });
                return Json{{"stage", "open"}, {"bundle", b}, {"apps", plan}};
            };
        if (action_ == "settings") {
            Json b = bundle_;
            return [b](const Progress&) { return Json{{"stage", "settings"}, {"bundle", b}}; };
        }
        if (mode_ == "import") {
            std::vector<std::pair<size_t, Json>> chosen;
            for (auto i : ticked_) chosen.emplace_back(i, apps_[i]);
            return [chosen](const Progress& progress) {
                Json results = Json::array();
                for (size_t n = 0; n < chosen.size(); ++n) {
                    const Json& a = chosen[n].second;
                    const double base = double(n) / double(chosen.size()), span = 1.0 / double(chosen.size());
                    progress(L"Installing " + WS(a, "name") + L"…", base);
                    Json r = move::install(S(a, "id"), S(a, "source"), [&](const std::string& phase, double f) {
                        progress((phase == "download" ? L"Downloading " : L"Installing ") + WS(a, "name") + L"…",
                                 base + span * (f < 0 ? 0.3 : f));
                    });
                    r["index"] = chosen[n].first;
                    results.push_back(r);
                }
                std::vector<std::string> names;
                for (size_t n = 0; n < chosen.size(); ++n)
                    if (B(results[n], "ok") && S(results[n], "message") != "Already installed") names.push_back(S(chosen[n].second, "name"));
                if (!names.empty()) {
                    std::string list;
                    for (size_t k = 0; k < names.size() && k < 8; ++k) list += (k ? ", " : "") + names[k];
                    if (names.size() > 8) list += " and more";
                    add_history("Installed " + plural(static_cast<std::int64_t>(names.size()), "app") + " from a move file", list, "update");
                }
                return Json{{"stage", "install"}, {"results", results}};
            };
        }
        return [path](const Progress& progress) {
            Json b = move::export_bundle(path, [&](const std::string& s) { progress(W(s) + L"…", -1); });
            return Json{{"stage", "save"}, {"path", utf8(path)}, {"count", b["apps"].size()}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        const std::string stage = S(out, "stage");
        if (stage == "save") {
            a.status = L"Saved " + plural_w(I(out, "count"), "app") + L" to " + WS(out, "path") + L". Open it in Orbit on the new PC.";
            a.note = a.status;
            a.back_to_planet = true;
            clear();
        } else if (stage == "open") {
            bundle_ = out["bundle"];
            from_ = WS(bundle_, "from");
            set_result({{"mode", "import"}, {"apps", out["apps"]}});
            int install = 0;
            for (auto& x : apps_)
                if (S(x, "state") == "install") ++install;
            a.status = L"Read " + plural_w(static_cast<std::int64_t>(apps_.size()), "app") + L" from the move file; " +
                       std::to_wstring(install) + L" can be installed with winget.";
        } else if (stage == "settings") {
            settings_ = move::apply_settings(out["bundle"], settings_);
            if (save_) save_();
            add_history("Used Orbit's settings from a move file", utf8(fs::basename(path_)), "other");
            a.status = L"Orbit now uses the settings from the move file.";
        } else if (stage == "install") {
            int ok = 0, failed = 0;
            std::vector<std::wstring> problems;
            for (auto& r : out["results"]) {
                const size_t i = static_cast<size_t>(I(r, "index"));
                ticked_.erase(i);
                state_[i] = B(r, "ok") ? WS(r, "message") : L"Failed: " + WS(r, "message");
                if (B(r, "ok")) ++ok;
                else {
                    ++failed;
                    if (i < apps_.size()) problems.push_back(WS(apps_[i], "name") + L": " + WS(r, "message"));
                }
            }
            a.status = L"Installed " + std::to_wstring(ok) + L" of " + std::to_wstring(ok + failed) + L" apps.";
            if (!problems.empty()) a.warning = Confirm{L"Some apps didn't install", join_lines(problems), L""};
        }
        return a;
    }

private:
    Json& settings_;
    std::function<void()> save_;
    std::string mode_;
    Json apps_ = Json::array(), bundle_ = Json::object();
    std::wstring from_, path_;
    std::set<size_t> ticked_;
    std::map<size_t, std::wstring> state_;
};

}  // namespace

std::unique_ptr<ToolModel> make_uninstaller() { return std::make_unique<Uninstaller>(); }
std::unique_ptr<ToolModel> make_updates() { return std::make_unique<Updates>(); }
std::unique_ptr<ToolModel> make_startup() { return std::make_unique<Startup>(); }
std::unique_ptr<ToolModel> make_move(Json& settings, std::function<void()> save_settings) {
    return std::make_unique<Move>(settings, std::move(save_settings));
}

}  // namespace orbit::app
