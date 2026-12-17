#include "pch.h"
#include "ToolPages.h"

#include <algorithm>
#include <map>
#include <sstream>

#include "orbit/clean_engine.h"
#include "orbit/cleaner.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/junk.h"
#include "orbit/programs.h"
#include "orbit/purge.h"

namespace orbit::app {

namespace {

using ::orbit::fs::utf8;
using ::orbit::fs::wide;

std::wstring W(const std::string& s) { return wide(s); }

std::int64_t i64(const Json& v, const char* key, std::int64_t fallback = 0) {
    if (!v.contains(key)) return fallback;
    const Json& x = v[key];
    if (x.is_number_integer()) return x.get<std::int64_t>();
    if (x.is_number()) return static_cast<std::int64_t>(x.get<double>());
    if (x.is_boolean()) return x.get<bool>() ? 1 : 0;
    return fallback;
}

std::string str(const Json& v, const char* key) {
    return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string();
}

double now_seconds() {
    FILETIME ft;
    ::GetSystemTimePreciseAsFileTime(&ft);
    return fs::filetime_to_unix(ft);
}

std::int64_t row_key(size_t a, size_t b = SIZE_MAX) {
    return (static_cast<std::int64_t>(a + 1) << 32) | (b == SIZE_MAX ? 0 : static_cast<std::int64_t>(b + 1));
}
size_t key_a(std::int64_t k) { return static_cast<size_t>((k >> 32) - 1); }
bool key_is_group(std::int64_t k) { return (k & 0xffffffff) == 0; }
size_t key_b(std::int64_t k) { return static_cast<size_t>((k & 0xffffffff) - 1); }

// The first n code points of a UTF-8 string (Python's s[:n]).
std::string first_chars(const std::string& s, size_t n) {
    size_t i = 0, count = 0;
    while (i < s.size() && count < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        ++count;
    }
    return s.substr(0, (std::min)(i, s.size()));
}

// Ticks shown as one box: all, some or none of these.
int tri(size_t on, size_t of) { return of && on >= of ? 1 : on ? 2 : 0; }


const std::vector<std::pair<std::string, std::string>>& junk_cats() {
    static const std::vector<std::pair<std::string, std::string>> cats{
        {"junk_installers", "Old installer"},
        {"junk_leftovers", "Leftover folder"},
        {"junk_large", "Large unused file"},
        {"junk_dups", "Duplicate"}};
    return cats;
}

bool is_junk(const std::string& id) {
    for (const auto& [k, v] : junk_cats())
        if (k == id) return true;
    return false;
}



std::wstring path_lines(const std::vector<std::wstring>& paths, size_t most) {
    std::wstring out;
    for (size_t i = 0; i < paths.size() && i < most; ++i) out += (i ? L"\n" : L"") + paths[i];
    if (paths.size() > most) out += L"\n… and " + std::to_wstring(paths.size() - most) + L" more";
    return out;
}

}  // namespace

std::wstring ToolModel::preset_tip(const std::string& key) const {
    if (key == "all") return L"Tick everything (protected items stay unticked)";
    if (key == "none") return L"Untick everything";
    return L"Tick what hasn't changed in the last week";
}

bool ToolModel::matches(const std::wstring& text) const {
    if (filter_.empty()) return true;
    const std::wstring hay = fs::py_lower(text);
    std::wistringstream in(filter_);
    for (std::wstring w; in >> w;)
        if (hay.find(w) == std::wstring::npos) return false;
    return true;
}

// ---- Cleanup ------------------------------------------------------------------------------------
// The engine's categories (orbit/clean_engine.h) under group headings, each opening to its items,
// plus the deeper look's four (old installers, leftovers, large files, duplicates: to the Recycle
// Bin). Scanning only reads; Clean asks first, listing what goes. Shielded items are never cleaned.

namespace {

struct Meta {
    std::string id, group, app, label, desc, warn;
    bool on = false, admin = false;
    std::vector<std::string> processes;
};

const std::vector<std::string>& group_order() {
    static const std::vector<std::string> g{"Browsers", "Windows", "System", "Apps", "Advanced", "Your folders", "Deeper look"};
    return g;
}

std::vector<Meta> cleanup_meta(const clean::Options& o) {
    std::vector<Meta> out;
    for (const auto& c : clean::catalogue(o)) out.push_back({c.id, c.group, c.app, c.label, c.desc, c.warn, c.on, c.admin, c.processes});
    out.push_back({"junk_installers", "Deeper look", "", "Old installers", "Setup files of programs you already have. They go to the Recycle Bin.", "", false, false, {}});
    out.push_back({"junk_leftovers", "Deeper look", "", "Leftover app folders", "Left behind by programs you removed. They go to the Recycle Bin.", "", false, false, {}});
    out.push_back({"junk_large", "Deeper look", "", "Large unused files", "Big files untouched for months. Check them first; they go to the Recycle Bin.", "", false, false, {}});
    out.push_back({"junk_dups", "Deeper look", "", "Duplicate files", "Extra copies of the same file. The first copy stays; the rest go to the Recycle Bin.", "", false, false, {}});
    // headings in a fixed order, categories in catalogue order within each
    std::stable_sort(out.begin(), out.end(), [](const Meta& a, const Meta& b) {
        const auto& g = group_order();
        return std::find(g.begin(), g.end(), a.group) < std::find(g.begin(), g.end(), b.group);
    });
    return out;
}

std::wstring entries_text(std::int64_t n) {
    return n == 1 ? L"1 entry" : W(commas(n)) + L" entries";
}

// What an item amounts to, for the right-hand column.
std::wstring amount(const Json& it) {
    const std::int64_t bytes = i64(it, "bytes");
    if (bytes > 0) return W(fmt_clean_size(bytes));
    if (it.contains("size")) return W(fmt_clean_size(i64(it, "size"))) + L" to compact";
    if (it.contains("rows")) {
        const std::int64_t rows = i64(it, "rows");
        if (rows < 0) return L"in use";
        return entries_text(rows);
    }
    if (it.contains("entries")) return entries_text(i64(it, "entries"));
    return W(fmt_clean_size(0));
}

std::int64_t entries_of(const Json& it) {
    if (it.contains("rows")) return (std::max)(std::int64_t{0}, i64(it, "rows"));
    if (it.contains("entries") && !it.contains("bytes")) return i64(it, "entries");
    return i64(it, "bytes") ? 0 : i64(it, "entries");
}

}  // namespace

class Cleanup final : public ToolModel {
public:
    Cleanup(Json& settings, std::function<void()> save) : settings_(settings), save_(std::move(save)) {
        reload_meta();
        if (settings_.contains("clean_protected") && settings_["clean_protected"].is_array())
            for (const auto& k : settings_["clean_protected"])
                if (k.is_string()) protected_.insert(k.get<std::string>());
    }

    Scanner scanner() const override {
        const clean::Options opts = clean::load_options();
        std::vector<std::pair<std::string, std::wstring>> cats;
        for (const auto& c : clean::catalogue(opts)) cats.push_back({c.id, W(c.app.empty() ? c.label : c.app + " \xC2\xB7 " + c.label)});
        return [opts, cats](const std::atomic<bool>& cancel, const Progress& progress) -> Json {
            Json out = Json::object();
            out["data"] = Json::object();
            std::int64_t found = 0;
            for (size_t k = 0; k < cats.size() && !cancel; ++k) {
                progress(cats[k].second + L" · " + W(fmt_clean_size(found)) + L" found so far",
                         0.6 * static_cast<double>(k) / static_cast<double>(cats.size()));
                Json d = Json::object();
                try {
                    d["items"] = clean::scan(cats[k].first, opts, &cancel);
                    d["error"] = nullptr;
                } catch (const std::exception& e) {
                    d["items"] = Json::array();
                    d["error"] = e.what();
                }
                for (const auto& it : d["items"]) found += i64(it, "bytes");
                out["data"][cats[k].first] = std::move(d);
            }
            if (!cancel) {
                const std::wstring so_far = W(fmt_clean_size(found)) + L" found so far";
                progress(L"Looking deeper: old installers, leftovers, large files, duplicates · " + so_far, 0.6);
                Json progs = Json::array();
                try {
                    progs = programs::read_installed_programs();
                } catch (...) {
                }
                Json err = nullptr;
                junk::Result res;
                try {
                    double last = 0.6;
                    res = junk::scan(junk::context(), progs, cancel, [&](const std::string& text, std::optional<double> frac) {
                        if (frac) last = 0.6 + 0.4 * *frac;
                        progress(W(text) + L" · " + so_far, last);
                    });
                } catch (const std::exception& e) {
                    err = e.what();
                }
                if (!res.cancelled && !cancel) {
                    for (const auto& [id, cat] : junk_cats()) {
                        Json rows = Json::array();
                        for (const auto& it : res.items) {
                            if (str(it, "cat") != cat) continue;
                            std::wstring path = W(str(it, "path"));
                            std::wstring trimmed = path;
                            while (!trimmed.empty() && trimmed.back() == L'\\') trimmed.pop_back();
                            std::wstring name = W(str(it, "name"));
                            if (name.empty()) name = fs::basename(trimmed);
                            if (name.empty()) name = path;
                            Json r = Json::object();
                            r["label"] = utf8(name);
                            r["bytes"] = i64(it, "size");
                            r["path"] = utf8(path);
                            r["files"] = i64(it, "files", 1) ? i64(it, "files", 1) : 1;
                            r["junk"] = true;
                            rows.push_back(std::move(r));
                        }
                        std::stable_sort(rows.begin(), rows.end(), [](const Json& a, const Json& b) { return i64(a, "bytes") > i64(b, "bytes"); });
                        Json d = Json::object();
                        d["items"] = std::move(rows);
                        d["error"] = err;
                        out["data"][id] = std::move(d);
                    }
                }
            }
            Json running = Json::array();
            try {
                for (const auto& p : cleaner::running_processes()) running.push_back(p);
            } catch (...) {
            }
            out["running"] = std::move(running);
            out["admin"] = clean::is_admin();
            return out;
        };
    }

    void set_result(Json r) override {
        reload_meta();
        data_ = r.contains("data") ? r["data"] : Json::object();
        admin_ = r.value("admin", true);
        running_.clear();
        if (r.contains("running"))
            for (const auto& p : r["running"]) running_.insert(p.get<std::string>());
        ticked_.clear();
        open_.clear();
        for (const auto& m : meta_)
            if (data_.contains(m.id)) ticked_[m.id] = cat_tick_[m.id] ? tickable(m.id) : std::set<int>{};
    }

    void clear() override {
        data_ = Json::object();
        ticked_.clear();
        open_.clear();
    }
    std::vector<std::pair<std::string, Json>> dash(bool failed) const override {
        bool err = failed;
        for (const auto& m : meta_)
            if (data_.contains(m.id) && !data_[m.id]["error"].is_null()) err = true;
        return {{"cleaner", Json{{"bytes", failed ? 0 : selected_bytes()}, {"err", err}}}};
    }

    std::wstring scan_status() const override {
        bool failed = false;
        for (const auto& m : meta_)
            if (data_.contains(m.id) && !data_[m.id]["error"].is_null()) failed = true;
        if (failed) return L"Scan finished, but some places couldn't be read.";
        return L"Found " + W(fmt_clean_size(total_bytes())) + L" you can clean · " + W(fmt_clean_size(selected_bytes())) + L" ticked.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        std::string group;
        for (size_t ci = 0; ci < meta_.size(); ++ci) {
            const Meta& m = meta_[ci];
            if (!data_.contains(m.id)) continue;
            const Json& d = data_[m.id];
            const Json& items = d["items"];
            const bool error = !d["error"].is_null();
            if (items.empty() && !error) continue;
            const std::wstring title = W(m.app.empty() ? m.label : m.app + " \xC2\xB7 " + m.label);
            // (searching: a category shows when its name or any of its items match, opened to them)
            std::vector<size_t> shown;
            const bool cat_match = matches(title + L" " + W(m.group));
            for (size_t i = 0; i < items.size(); ++i)
                if (cat_match || matches(W(str(items[i], "label")) + L" " + where_of(items[i]))) shown.push_back(i);
            if (!filter_.empty() && shown.empty() && !cat_match) continue;

            if (m.group != group) {   // a heading
                group = m.group;
                const auto& g = group_order();
                ToolRow head;
                head.key = -1 - static_cast<std::int64_t>(std::find(g.begin(), g.end(), group) - g.begin());
                head.heading = true;
                head.title = W(group);
                out.push_back(head);
            }
            ToolRow cat;
            cat.key = row_key(ci);
            cat.group = true;
            cat.chevron = !items.empty();
            cat.open = open_.count(m.id) || (!filter_.empty() && !shown.empty());
            cat.title = title;
            if (error && items.empty()) {
                cat.sub = L"Couldn't be read: " + W(d["error"].get<std::string>());
            } else {
                const size_t k = ticked_count(m.id);
                cat.tick = cat_state(m.id);
                cat.sub = W(m.desc) + L"  ·  " + std::to_wstring(k) + L" of " + std::to_wstring(items.size()) + L" ticked";
                for (const auto& p : m.processes)
                    if (running_.count(p)) {
                        cat.sub += L"  ·  Close " + W(m.app) + L" first to clean it";
                        break;
                    }
                if (m.admin && !admin_) cat.sub += L"  ·  Some of it needs Orbit run as administrator";
                std::int64_t b = 0, e = 0, compact = 0;
                for (const auto& it : items) b += i64(it, "bytes"), e += entries_of(it), compact += i64(it, "size");
                cat.right = b ? W(fmt_clean_size(b)) : e ? entries_text(e) : compact ? W(fmt_clean_size(compact)) + L" to compact" : W(fmt_clean_size(0));
            }
            out.push_back(cat);
            if (!cat.open) continue;
            const auto& t = ticked_.count(m.id) ? ticked_.at(m.id) : std::set<int>{};
            for (size_t i : shown) {
                const Json& it = items[i];
                ToolRow r;
                r.key = row_key(ci, i);
                r.indent = 1;
                r.shield = true;
                r.shielded = protected_.count(clean_item_key(it)) > 0;
                r.tick = r.shielded ? 0 : (t.count(static_cast<int>(i)) ? 1 : 0);
                r.title = W(str(it, "label"));
                r.sub = where_of(it);
                if (it.contains("detail") && it["detail"].is_array()) {
                    std::wstring d2;
                    for (const auto& x : it["detail"]) d2 += (d2.empty() ? L"" : L"; ") + W(x.get<std::string>());
                    r.sub = d2;
                }
                r.path = reveal_of(it);
                r.right = amount(it);
                out.push_back(std::move(r));
            }
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        size_t n = 0;
        std::int64_t e = 0;
        for (const auto& m : meta_)
            if (data_.contains(m.id))
                for (const auto& it : data_[m.id]["items"]) ++n, e += entries_of(it);
        if (!n) return {L"Nothing to clean", L"Your PC is already tidy. Scan again any time."};
        std::wstring sub = W(fmt_clean_size(total_bytes())) + L" found";
        if (e) sub += L" and " + entries_text(e);
        return {L"Ready to clean", sub + L" · " + W(plural(static_cast<std::int64_t>(n), "item"))};
    }

    std::pair<std::wstring, bool> action() const override {
        if (selection().empty()) return {L"Clean", false};
        return {L"Clean " + W(fmt_clean_size(selected_bytes())), true};
    }

    std::pair<std::wstring, std::wstring> empty() const override {
        if (!filter_.empty()) return {L"No matches", L"Nothing found here matches what you typed."};
        return {L"Nothing to clean", L"Your PC is already tidy. Scan again any time."};
    }

    std::wstring footer() const override {
        return W(plural(static_cast<std::int64_t>(selection().size()), "item")) + L" ticked · " + W(fmt_clean_size(selected_bytes()));
    }

    void toggle(std::int64_t key) override {
        if (key < 0) return;
        const size_t ci = key_a(key);
        if (ci >= meta_.size()) return;
        const std::string& id = meta_[ci].id;
        if (key_is_group(key)) {
            const bool on = cat_state(id) != 1;
            cat_tick_[id] = on;
            if (data_.contains(id)) ticked_[id] = on ? tickable(id) : std::set<int>{};
            return;
        }
        const size_t i = key_b(key);
        if (!data_.contains(id) || i >= data_[id]["items"].size()) return;
        if (protected_.count(clean_item_key(data_[id]["items"][i]))) return;
        auto& s = ticked_[id];
        if (!s.erase(static_cast<int>(i))) s.insert(static_cast<int>(i));
        cat_tick_[id] = !s.empty() && s.size() >= tickable(id).size();
    }

    void click(std::int64_t key) override {
        if (key < 0) return;
        if (!key_is_group(key)) return toggle(key);
        const size_t ci = key_a(key);
        if (ci >= meta_.size()) return;
        if (!open_.erase(meta_[ci].id)) open_.insert(meta_[ci].id);
    }

    std::wstring shield(std::int64_t key) override {
        if (key < 0 || key_is_group(key)) return {};
        const size_t ci = key_a(key), i = key_b(key);
        if (ci >= meta_.size() || !data_.contains(meta_[ci].id)) return {};
        const std::string& id = meta_[ci].id;
        const Json& items = data_[id]["items"];
        if (i >= items.size()) return {};
        const std::string k = clean_item_key(items[i]);
        auto& s = ticked_[id];
        std::wstring msg;
        if (protected_.erase(k)) {
            s.insert(static_cast<int>(i));
            msg = W(str(items[i], "label")) + L" can be cleaned again.";
        } else {
            protected_.insert(k);
            s.erase(static_cast<int>(i));
            msg = W(str(items[i], "label")) + L" is protected: it won't be cleaned until you click its shield again.";
        }
        cat_tick_[id] = !s.empty() && s.size() >= tickable(id).size();
        Json list = Json::array();
        for (const auto& p : protected_) list.push_back(p);
        settings_["clean_protected"] = std::move(list);
        if (save_) save_();
        return msg;
    }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Recommended", "rec"}, {L"All", "all"}, {L"None", "none"}};
    }

    std::wstring preset_tip(const std::string& key) const override {
        if (key == "rec")
            return L"Tick what's safe for anyone: temp files, caches, error reports, crash dumps and old installers";
        return ToolModel::preset_tip(key);
    }

    void preset(const std::string& key) override {
        for (const auto& m : meta_) {
            const bool on = key == "all" || (key == "rec" && recommended(m));
            cat_tick_[m.id] = on;
            if (data_.contains(m.id)) ticked_[m.id] = on ? tickable(m.id) : std::set<int>{};
        }
    }

    std::string preset_now() const override {
        std::vector<const Meta*> found;
        for (const auto& m : meta_)
            if (data_.contains(m.id) && data_[m.id]["error"].is_null() && !data_[m.id]["items"].empty()) found.push_back(&m);
        if (found.empty()) return {};
        auto full = [&](const Meta* m) { return ticked_count(m->id) >= tickable(m->id).size(); };
        auto none = [&](const Meta* m) { return ticked_count(m->id) == 0; };
        if (std::all_of(found.begin(), found.end(), full)) return "all";
        if (std::all_of(found.begin(), found.end(), none)) return "none";
        if (std::all_of(found.begin(), found.end(), [&](const Meta* m) { return recommended(*m) ? full(m) : none(m); })) return "rec";
        return {};
    }

    std::optional<Confirm> confirm() const override {
        std::wstring lines, warnings;
        bool forever = false;
        for (const auto& m : meta_) {
            size_t n = 0;
            std::int64_t b = 0, e = 0;
            for (const auto& [id, it] : selection())
                if (id == m.id) ++n, b += i64(it, "bytes"), e += entries_of(it);
            if (!n) continue;
            const bool junk = is_junk(m.id);
            if (!junk) forever = true;
            std::wstring what = b ? W(fmt_clean_size(b)) : e ? entries_text(e) : W(plural(static_cast<std::int64_t>(n), "item"));
            lines += L"• " + W(m.app.empty() ? m.label : m.app + " \xC2\xB7 " + m.label) + L": " + what +
                     (junk ? L" (to the Recycle Bin)" : m.id.rfind("explorer.", 0) == 0 || m.id.rfind("adv.", 0) == 0 || m.id == "wmp.recent"
                                                            ? L" (backed up; Undo puts it back)"
                                                            : L"") +
                     L"\n";
            if (!m.warn.empty()) warnings += L"\n" + W(m.warn);
        }
        if (!forever) return std::nullopt;
        std::wstring body = L"Clean " + W(fmt_clean_size(selected_bytes())) + L"?\n\n" + lines +
                            L"\nAnything not marked otherwise is deleted for good. Files in use, and apps that are open, are skipped.";
        if (!warnings.empty()) body += L"\n" + warnings;
        return Confirm{L"Clean up", body, L"Clean"};
    }

    Job job() const override {
        struct Pick {
            std::string id, label;
            Json item;
        };
        std::vector<Pick> picks;
        for (const auto& [id, it] : selection()) {
            const Meta* m = meta(id);
            picks.push_back({id, m ? (m->app.empty() ? m->label : m->app + " \xC2\xB7 " + m->label) : id, it});
        }
        const clean::Options opts = clean::load_options();
        return [picks, opts](const Progress& progress) -> Json {
            std::int64_t freed = 0, files = 0, entries = 0, skipped = 0, failed = 0;
            std::vector<std::string> errors;
            for (size_t k = 0; k < picks.size(); ++k) {
                const auto& p = picks[k];
                progress(W(p.label) + L" · " + W(str(p.item, "label")), static_cast<double>(k) / static_cast<double>(picks.size()));
                try {
                    if (is_junk(p.id)) {   // (to the Recycle Bin, so it can come back)
                        const std::string path = str(p.item, "path");
                        cleaner::recycle(W(path));
                        std::wstring trimmed = W(path);
                        while (!trimmed.empty() && trimmed.back() == L'\\') trimmed.pop_back();
                        Json undo = Json::object();
                        undo["type"] = "recycle";
                        undo["path"] = path;
                        add_history("Moved to the Recycle Bin: " + utf8(fs::basename(trimmed)),
                                    path + " (" + fmt_clean_size(i64(p.item, "bytes")) + ")", "clean", undo);
                        freed += i64(p.item, "bytes");
                        files += i64(p.item, "files", 1);
                        continue;
                    }
                    const Json st = clean::clean(p.item, opts);
                    freed += i64(st, "bytes");
                    files += i64(st, "files");
                    entries += i64(st, "rows") + i64(st, "entries");
                    skipped += i64(st, "skipped");
                    if (!str(st, "backup").empty()) {   // a registry change: Undo puts the backup back
                        Json undo = Json::object();
                        undo["type"] = "reg";
                        undo["file"] = st["backup"];
                        add_history("Cleaned: " + p.label + " (" + str(p.item, "label") + ")", str(p.item, "where"), "clean", undo);
                    }
                    for (const auto& e : st["errors"])
                        if (errors.size() < 6 && i64(st, "files") == 0 && i64(st, "rows") == 0 && i64(st, "entries") == 0)
                            errors.push_back(e.get<std::string>());
                } catch (const std::exception& e) {
                    ++failed;
                    if (errors.size() < 6) errors.push_back(str(p.item, "label") + ": " + e.what());
                }
            }
            if (freed || files || entries) {
                std::set<std::string> labels;
                for (const auto& p : picks) labels.insert(p.label);
                std::string joined;
                for (const auto& l : labels) joined += (joined.empty() ? "" : ", ") + l;
                add_history("Cleaned up " + fmt_clean_size(freed), commas(files) + " files, " + commas(entries) + " entries: " + first_chars(joined, 300), "clean");
            }
            Json out = Json::object();
            out["freed"] = freed;
            out["files"] = files;
            out["entries"] = entries;
            out["skipped"] = skipped;
            out["failed"] = failed;
            out["errors"] = errors;
            return out;
        };
    }

    ActResult finish(const Json& out) override {
        ActResult r;
        const std::int64_t freed = i64(out, "freed"), files = i64(out, "files"), entries = i64(out, "entries"),
                           skipped = i64(out, "skipped"), failed = i64(out, "failed");
        std::wstring msg = L"Freed " + W(fmt_clean_size(freed)) + L" from " + W(commas(files)) + L" files";
        if (entries) msg += L" and cleared " + entries_text(entries);
        if (skipped) msg += L"; " + W(commas(skipped)) + L" in use or protected were skipped";
        r.status = msg + L".";
        if (failed || !out["errors"].empty()) {
            std::wstring body = failed ? W(plural(failed, "item")) + L" couldn't be cleaned:\n" : L"Some things were left alone:\n";
            for (const auto& e : out["errors"]) body += L"\n" + W(e.get<std::string>());
            r.warning = Confirm{L"Cleanup", body, L""};
        }
        r.back_to_planet = true;
        r.note = L"Freed " + W(fmt_clean_size(freed)) + (entries ? L" · cleared " + entries_text(entries) : L"");
        clear();
        return r;
    }

private:
    void reload_meta() {
        meta_ = cleanup_meta(clean::load_options());
        for (const auto& m : meta_)
            if (!cat_tick_.count(m.id)) cat_tick_[m.id] = m.on;
    }

    const Meta* meta(const std::string& id) const {
        for (const auto& m : meta_)
            if (m.id == id) return &m;
        return nullptr;
    }

    // Safe for anyone: what's ticked by default, without cookies (they sign you out) and the Recycle Bin.
    static bool recommended(const Meta& m) {
        if (m.id == "junk_installers") return true;
        if (!m.on) return false;
        return m.id.size() < 8 || m.id.compare(m.id.size() - 8, 8, ".cookies") != 0 ? m.id != "system.recycle" : false;
    }

    static std::wstring where_of(const Json& it) {
        if (it.contains("where") && it["where"].is_string()) return tilde_home(W(it["where"].get<std::string>()));
        return tilde_home(clean_item_where(it));
    }

    static std::wstring reveal_of(const Json& it) {
        if (it.contains("reveal") && it["reveal"].is_string()) return W(it["reveal"].get<std::string>());
        const std::string kind = str(it, "kind");
        if (kind == "reg" || kind == "path" || kind == "api" || kind == "bin") return L"";
        return clean_item_where(it);
    }

    std::set<int> tickable(const std::string& id) const {
        std::set<int> out;
        if (!data_.contains(id) || !data_[id]["error"].is_null()) return out;
        const Json& items = data_[id]["items"];
        for (size_t i = 0; i < items.size(); ++i)
            if (!protected_.count(clean_item_key(items[i]))) out.insert(static_cast<int>(i));
        return out;
    }

    size_t ticked_count(const std::string& id) const {
        auto it = ticked_.find(id);
        return it == ticked_.end() ? 0 : it->second.size();
    }

    int cat_state(const std::string& id) const {
        auto tick_it = cat_tick_.find(id);
        const bool on = tick_it != cat_tick_.end() && tick_it->second;
        if (!data_.contains(id) || !data_[id]["error"].is_null() || data_[id]["items"].empty()) return on ? 1 : 0;
        const size_t n = tickable(id).size();
        if (!n) return 0;
        return tri(ticked_count(id), n);
    }

    std::vector<std::pair<std::string, Json>> selection() const {
        std::vector<std::pair<std::string, Json>> out;
        for (const auto& m : meta_) {
            if (!data_.contains(m.id) || !data_[m.id]["error"].is_null()) continue;
            const Json& items = data_[m.id]["items"];
            auto t = ticked_.find(m.id);
            if (t == ticked_.end()) continue;
            for (int i : t->second)
                if (static_cast<size_t>(i) < items.size() && !protected_.count(clean_item_key(items[i]))) out.emplace_back(m.id, items[i]);
        }
        return out;
    }

    std::int64_t selected_bytes() const {
        std::int64_t b = 0;
        for (const auto& [id, it] : selection()) b += i64(it, "bytes");
        return b;
    }

    std::int64_t total_bytes() const {
        std::int64_t b = 0;
        for (const auto& m : meta_)
            if (data_.contains(m.id) && data_[m.id]["error"].is_null())
                for (const auto& it : data_[m.id]["items"]) b += i64(it, "bytes");
        return b;
    }

    Json& settings_;
    std::function<void()> save_;
    std::vector<Meta> meta_;
    bool admin_ = true;
    Json data_ = Json::object();
    std::map<std::string, bool> cat_tick_;
    std::map<std::string, std::set<int>> ticked_;
    std::set<std::string> protected_, open_, running_;
};

// ---- Purge and Installers: one list of found things, grouped, each ticked or not ----------------

class GroupedList : public ToolModel {
public:
    void clear() override { items_ = Json::array(); }

    void set_result(Json r) override {
        items_ = r.contains("items") ? r["items"] : Json::array();
        for (auto& a : items_) a["tick"] = default_tick(a);
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        const auto groups = grouped();
        for (size_t g = 0; g < groups.size(); ++g) {
            const auto& [name, idx] = groups[g];
            std::vector<size_t> shown;
            for (size_t i : idx)
                if (matches(W(str(items_[i], "name")) + L" " + W(str(items_[i], "path")) + L" " + W(str(items_[i], "kind"))))
                    shown.push_back(i);
            if (shown.empty()) continue;
            ToolRow head;
            head.key = row_key(g);
            head.group = true;
            size_t on = 0;
            std::int64_t b = 0;
            for (size_t i : idx) on += items_[i].value("tick", false), b += i64(items_[i], "size");
            head.tick = tri(on, idx.size());
            head.title = name;
            head.sub = W(plural(static_cast<std::int64_t>(idx.size()), noun())) + L"  ·  " + std::to_wstring(on) + L" ticked";
            head.right = W(fmt_disk(b));
            out.push_back(head);
            for (size_t i : shown) {
                ToolRow r;
                r.key = row_key(g, i);
                r.indent = 1;
                r.tick = items_[i].value("tick", false) ? 1 : 0;
                r.title = W(str(items_[i], "name"));
                r.sub = item_sub(items_[i]);
                r.right = W(fmt_disk(i64(items_[i], "size")));
                r.path = W(str(items_[i], "path"));
                out.push_back(std::move(r));
            }
        }
        return out;
    }

    std::wstring footer() const override {
        const auto ch = chosen();
        std::int64_t b = 0;
        for (size_t i : ch) b += i64(items_[i], "size");
        return std::to_wstring(ch.size()) + L" of " + std::to_wstring(items_.size()) + L" ticked · " + W(fmt_disk(b));
    }

    void toggle(std::int64_t key) override {
        const auto groups = grouped();
        const size_t g = key_a(key);
        if (g >= groups.size()) return;
        if (key_is_group(key)) {
            const auto& idx = groups[g].second;
            const bool all = std::all_of(idx.begin(), idx.end(), [&](size_t i) { return items_[i].value("tick", false); });
            for (size_t i : idx) items_[i]["tick"] = !all;
            return;
        }
        const size_t i = key_b(key);
        if (i < items_.size()) items_[i]["tick"] = !items_[i].value("tick", false);
    }

    void click(std::int64_t key) override {
        if (!key_is_group(key)) toggle(key);
    }

    void preset(const std::string& key) override {
        for (auto& a : items_) a["tick"] = key == "all" || (key == "rec" && default_tick(a));
    }

    std::string preset_now() const override {
        if (items_.empty()) return {};
        bool all = true, none = true, rec = true;
        for (const auto& a : items_) {
            const bool t = a.value("tick", false);
            all &= t;
            none &= !t;
            rec &= t == default_tick(a);
        }
        return all ? "all" : none ? "none" : rec ? "rec" : "";
    }

protected:
    virtual bool default_tick(const Json& a) const = 0;
    virtual std::wstring group_of(const Json& a) const = 0;
    virtual std::wstring item_sub(const Json& a) const = 0;
    virtual const char* noun() const = 0;

    // [(name, indexes)] in the order the groups first appear.
    std::vector<std::pair<std::wstring, std::vector<size_t>>> grouped() const {
        std::vector<std::pair<std::wstring, std::vector<size_t>>> out;
        for (size_t i = 0; i < items_.size(); ++i) {
            const std::wstring g = group_of(items_[i]);
            auto it = std::find_if(out.begin(), out.end(), [&](const auto& p) { return p.first == g; });
            if (it == out.end()) out.push_back({g, {i}});
            else it->second.push_back(i);
        }
        return out;
    }

    std::vector<size_t> chosen() const {
        std::vector<size_t> out;
        for (size_t i = 0; i < items_.size(); ++i)
            if (items_[i].value("tick", false)) out.push_back(i);
        return out;
    }

    std::int64_t size_of(const std::vector<size_t>& idx) const {
        std::int64_t b = 0;
        for (size_t i : idx) b += i64(items_[i], "size");
        return b;
    }

    std::int64_t total() const {
        std::int64_t b = 0;
        for (const auto& a : items_) b += i64(a, "size");
        return b;
    }

    // Take out what an action dealt with (by path).
    void drop(const Json& gone) {
        std::set<std::string> paths;
        for (const auto& p : gone) paths.insert(p.get<std::string>());
        Json keep = Json::array();
        for (auto& a : items_)
            if (!paths.count(str(a, "path"))) keep.push_back(a);
        items_ = std::move(keep);
    }

    Json items_ = Json::array();
};

// Rebuildable leftovers in project folders (node_modules, Rust target, build output, caches).
class Purge final : public GroupedList {
public:
    Scanner scanner() const override {
        return [](const std::atomic<bool>& cancel, const Progress& progress) -> Json {
            const auto roots = purge::purge_roots();
            progress(L"Looking through " + W(plural(static_cast<std::int64_t>(roots.size()), "folder")), -1);
            Json out = Json::object();
            try {
                out["items"] = purge::find_project_artifacts(roots, &cancel, [&](const std::wstring& path, size_t n) {
                    progress(std::to_wstring(n) + L" found · " + path, -1);
                });
            } catch (const purge::Cancelled&) {
                out["items"] = Json::array();
            }
            return out;
        };
    }

    std::wstring scan_status() const override {
        return W(plural(static_cast<std::int64_t>(items_.size()), "leftover")) + L" found · " + W(fmt_disk(total())) + L".";
    }

    std::pair<std::wstring, std::wstring> header() const override {
        if (items_.empty()) return {L"Nothing to purge", L"No build leftovers were found in your project folders."};
        return {W(fmt_disk(total())) + L" in " + W(plural(static_cast<std::int64_t>(items_.size()), "leftover")),
                L"Your tools rebuild these when a project needs them. Folders changed in the last week start unticked."};
    }

    std::pair<std::wstring, bool> action() const override {
        const auto ch = chosen();
        if (ch.empty()) return {L"Delete", false};
        return {L"Delete " + std::to_wstring(ch.size()) + L" (" + W(fmt_disk(size_of(ch))) + L")", true};
    }

    std::pair<std::wstring, std::wstring> empty() const override {
        if (!filter_.empty()) return {L"No matches", L"Nothing found here matches what you typed."};
        return {L"Nothing to purge", L"No build leftovers were found in your project folders."};
    }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Older than a week", "rec"}, {L"All", "all"}, {L"None", "none"}};
    }

    std::optional<Confirm> confirm() const override {
        const auto ch = chosen();
        std::vector<std::wstring> paths;
        for (size_t i : ch) paths.push_back(W(str(items_[i], "path")));
        return Confirm{L"Delete project leftovers",
                       L"Delete " + W(plural(static_cast<std::int64_t>(ch.size()), "folder")) + L" (" + W(fmt_disk(size_of(ch))) +
                           L") for good?\n\n" + path_lines(paths, 8) +
                           L"\n\nYour tools download or build them again when a project needs them.",
                       L"Delete"};
    }

    Job job() const override {
        Json picks = Json::array();
        for (size_t i : chosen()) picks.push_back(items_[i]);
        return [picks](const Progress& progress) -> Json {
            Json gone = Json::array(), failed = Json::array();
            std::int64_t freed = 0;
            for (size_t k = 0; k < picks.size(); ++k) {
                const std::string path = str(picks[k], "path");
                progress(W(path), static_cast<double>(k) / static_cast<double>(picks.size()));
                try {
                    purge::remove_tree(W(path));
                    gone.push_back(path);
                    freed += i64(picks[k], "size");
                } catch (const std::exception& e) {
                    failed.push_back(path + " (" + e.what() + ")");
                }
            }
            if (!gone.empty())
                add_history("Purged " + std::to_string(gone.size()) + " project leftovers", fmt_disk(freed) + " freed", "clean");
            Json out = Json::object();
            out["gone"] = gone;
            out["failed"] = failed;
            out["freed"] = freed;
            return out;
        };
    }

    ActResult finish(const Json& out) override {
        ActResult r;
        drop(out["gone"]);
        r.status = L"Deleted " + W(plural(static_cast<std::int64_t>(out["gone"].size()), "project leftover")) + L", " +
                   W(fmt_disk(i64(out, "freed"))) + L" freed.";
        if (!out["failed"].empty()) {
            std::vector<std::wstring> lines;
            for (const auto& f : out["failed"]) lines.push_back(W(f.get<std::string>()));
            r.warning = Confirm{L"Delete project leftovers",
                                std::to_wstring(lines.size()) + L" couldn't be deleted (in use?):\n\n" + path_lines(lines, 6), L""};
        }
        return r;
    }

protected:
    bool default_tick(const Json& a) const override { return !a.value("recent", false) && !a.value("keep", false); }

    std::wstring group_of(const Json& a) const override { return tilde_home(W(str(a, "project"))); }

    std::wstring item_sub(const Json& a) const override {
        const double newest = a.contains("newest") && a["newest"].is_number() ? a["newest"].get<double>() : 0;
        const std::wstring age = newest ? W(fmt_age((now_seconds() - newest) / 86400)) : L"unknown";
        return W(str(a, "kind")) + L" · changed " + age + (a.value("complete", true) ? L"" : L" · size is an estimate");
    }

    const char* noun() const override { return "leftover"; }
};

// Setup files left in Downloads, Desktop and Documents after the program was installed.
class Installers final : public GroupedList {
public:
    Scanner scanner() const override {
        return [](const std::atomic<bool>& cancel, const Progress& progress) -> Json {
            progress(L"Looking in Downloads, Desktop and Documents", -1);
            Json out = Json::object();
            try {
                out["items"] = purge::find_installers(&cancel);
            } catch (const purge::Cancelled&) {
                out["items"] = Json::array();
            }
            return out;
        };
    }

    std::wstring scan_status() const override {
        return W(plural(static_cast<std::int64_t>(items_.size()), "installer")) + L" found · " + W(fmt_disk(total())) + L".";
    }

    std::pair<std::wstring, std::wstring> header() const override {
        if (items_.empty()) return {L"No installers", L"No setup files were found in Downloads, Desktop or Documents."};
        return {W(fmt_disk(total())) + L" in " + W(plural(static_cast<std::int64_t>(items_.size()), "installer")),
                L"They go to the Recycle Bin, so you can put them back. Files from this week start unticked."};
    }

    std::pair<std::wstring, bool> action() const override {
        const auto ch = chosen();
        if (ch.empty()) return {L"Move to Recycle Bin", false};
        return {L"Move " + std::to_wstring(ch.size()) + L" to Recycle Bin (" + W(fmt_disk(size_of(ch))) + L")", true};
    }

    std::pair<std::wstring, std::wstring> empty() const override {
        if (!filter_.empty()) return {L"No matches", L"Nothing found here matches what you typed."};
        return {L"No installers", L"No setup files were found in Downloads, Desktop or Documents."};
    }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Older than a week", "rec"}, {L"All", "all"}, {L"None", "none"}};
    }

    // Recycling can be undone (the bar at the bottom, or Ctrl+Z), so it isn't asked about.
    std::optional<Confirm> confirm() const override { return std::nullopt; }

    Job job() const override {
        Json picks = Json::array();
        for (size_t i : chosen()) picks.push_back(items_[i]);
        return [picks](const Progress& progress) -> Json {
            Json gone = Json::array(), failed = Json::array();
            std::int64_t moved = 0;
            for (size_t k = 0; k < picks.size(); ++k) {
                const std::string path = str(picks[k], "path");
                progress(W(path), static_cast<double>(k) / static_cast<double>(picks.size()));
                try {
                    cleaner::recycle(W(path));
                    gone.push_back(path);
                    moved += i64(picks[k], "size");
                } catch (const std::exception& e) {
                    failed.push_back(path + " (" + e.what() + ")");
                }
            }
            if (!gone.empty()) {
                Json undo = Json::object();
                if (gone.size() == 1) {
                    undo["type"] = "recycle";
                    undo["path"] = gone[0];
                } else {
                    undo["type"] = "recycle_many";
                    undo["paths"] = gone;
                }
                add_history("Moved " + std::to_string(gone.size()) + " installers to the Recycle Bin", fmt_disk(moved), "clean", undo);
            }
            Json out = Json::object();
            out["gone"] = gone;
            out["failed"] = failed;
            out["moved"] = moved;
            return out;
        };
    }

    ActResult finish(const Json& out) override {
        ActResult r;
        drop(out["gone"]);
        r.status = L"Moved " + W(plural(static_cast<std::int64_t>(out["gone"].size()), "installer")) + L" (" +
                   W(fmt_disk(i64(out, "moved"))) + L") to the Recycle Bin.";
        if (!out["failed"].empty()) {
            std::vector<std::wstring> lines;
            for (const auto& f : out["failed"]) lines.push_back(W(f.get<std::string>()));
            r.warning = Confirm{L"Installers", W(plural(static_cast<std::int64_t>(lines.size()), "file")) +
                                                   L" couldn't be moved (in use?):\n\n" + path_lines(lines, 6), L""};
        }
        return r;
    }

protected:
    bool default_tick(const Json& a) const override {
        return a.contains("age_days") && a["age_days"].is_number() && a["age_days"].get<double>() >= 7;
    }
    std::wstring group_of(const Json& a) const override { return W(str(a, "where")); }
    std::wstring item_sub(const Json& a) const override {
        const double age = a.contains("age_days") && a["age_days"].is_number() ? a["age_days"].get<double>() : 0;
        return W(str(a, "kind")) + L" · " + W(fmt_age(age));
    }
    const char* noun() const override { return "installer"; }
};

std::unique_ptr<ToolModel> make_cleanup(Json& settings, std::function<void()> save_settings) {
    return std::make_unique<Cleanup>(settings, std::move(save_settings));
}
std::unique_ptr<ToolModel> make_purge() { return std::make_unique<Purge>(); }
std::unique_ptr<ToolModel> make_installers() { return std::make_unique<Installers>(); }

}  // namespace orbit::app
