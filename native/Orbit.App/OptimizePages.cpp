// The Optimize section's tools (Analyze, Registry, Maintenance, Shutdown) as models for the results
// list. The engines are in Orbit.Core (analyze, registry_clean, maintenance, power); these decide what
// the list shows, what's ticked and what each button does. Scans and actions run on worker threads.
#include "pch.h"
#include "ToolPages.h"

#include <shellapi.h>

#include <algorithm>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "orbit/analyze.h"
#include "orbit/cleaner.h"
#include "orbit/drivers.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/maintenance.h"
#include "orbit/power.h"
#include "orbit/registry_clean.h"
#include "orbit/winutil.h"

namespace orbit::app {
namespace {

using ::orbit::fs::utf8;
using ::orbit::fs::wide;

std::wstring W(const std::string& s) { return wide(s); }
std::string S(const Json& v, const char* key) { return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string(); }
std::wstring WS(const Json& v, const char* key) { return W(S(v, key)); }
bool B(const Json& v, const char* key) { return v.contains(key) && v[key].is_boolean() && v[key].get<bool>(); }
std::wstring plural_w(std::int64_t n, const std::string& word) { return W(plural(n, word)); }
std::wstring disk(std::uint64_t n) { return W(fmt_disk(static_cast<std::int64_t>(n))); }

std::wstring join_lines(const std::vector<std::wstring>& items, size_t most = 12) {
    std::wstring out;
    for (size_t i = 0; i < items.size() && i < most; ++i) out += (i ? L"\n" : L"") + std::wstring(L"• ") + items[i];
    if (items.size() > most) out += L"\n… and " + std::to_wstring(items.size() - most) + L" more";
    return out;
}

ToolRow heading(std::int64_t key, const std::wstring& title, const std::wstring& right = L"") {
    ToolRow r;
    r.key = key;
    r.heading = true;
    r.title = title;
    r.right = right;
    return r;
}

ToolRow fold(std::int64_t key, const std::wstring& title, const std::wstring& right, bool open, int indent = 0) {
    ToolRow g;
    g.key = key;
    g.group = true;
    g.chevron = true;
    g.open = open;
    g.title = title;
    g.right = right;
    g.indent = indent;
    return g;
}

// ============================================================================================================
// Analyze: where a drive's space went, as a tree of folders (biggest first) with each folder's largest
// files; the largest files anywhere and the kinds of file. Tick folders or files to send them to the
// Recycle Bin (never Windows' own folders).

// pdu's protected_path: folders Windows or every program needs
bool protected_path(const std::wstring& path) {
    std::wstring p = fs::normcase(fs::abspath(path));
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    if (p.size() <= 3) return true;
    const std::wstring win = fs::normcase(fs::abspath(fs::env_or(L"SystemRoot", L"C:\\Windows")));
    if (p == win || p.rfind(win + L"\\", 0) == 0) return true;
    const std::wstring home = fs::expanduser(L"~");
    for (const std::wstring& k : {fs::env_or(L"SystemRoot", L"C:\\Windows"), fs::env_or(L"ProgramFiles", L"C:\\Program Files"),
                                  fs::env_or(L"ProgramFiles(x86)", L"C:\\Program Files (x86)"), fs::env_or(L"ProgramData", L"C:\\ProgramData"),
                                  fs::dirname(home), home, fs::env_or(L"APPDATA", L""), fs::env_or(L"LOCALAPPDATA", L""), fs::join(home, L"AppData")}) {
        if (k.empty()) continue;
        std::wstring n = fs::normcase(fs::abspath(k));
        while (n.size() > 3 && n.back() == L'\\') n.pop_back();
        if (p == n) return true;
    }
    return false;
}

struct TreeSlot {
    std::mutex mu;
    std::shared_ptr<analyze::Tree> tree;
};

class Analyze final : public ToolModel {
public:
    Analyze() : slot_(std::make_shared<TreeSlot>()) {
        drive_ = fs::env_or(L"SystemDrive", L"C:") + L"\\";
    }

    Scanner scanner() const override {
        auto slot = slot_;
        const std::wstring drive = drive_;
        return [slot, drive](const std::atomic<bool>& cancel, const Progress& progress) {
            return read(slot, drive, &cancel, progress);
        };
    }
    void set_result(Json) override {
        std::lock_guard g(slot_->mu);
        tree_ = slot_->tree;
        open_.clear();
        ticked_.clear();
        if (tree_ && !tree_->nodes.empty()) open_.insert(kFolder);   // the drive itself starts open
    }
    void clear() override {
        tree_.reset();
        ticked_.clear();
    }
    std::wstring scan_status() const override {
        if (!tree_) return L"";
        return L"Read " + W(commas(static_cast<std::int64_t>(tree_->files))) + L" files in " + std::to_wstring(static_cast<int>(tree_->seconds + 0.5)) + L" s.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        if (!tree_ || tree_->nodes.empty()) return out;
        const analyze::Tree& t = *tree_;
        if (!filter_.empty()) {   // a search: every folder and kept file whose name matches, biggest first
            std::vector<std::pair<std::uint64_t, ToolRow>> hits;
            for (std::uint32_t n = 1; n < t.nodes.size() && hits.size() < 400; ++n) {
                if (matches(t.nodes[n].name)) hits.emplace_back(t.nodes[n].size, folder_row(n, 0));
                for (size_t f = 0; f < t.nodes[n].files.size() && hits.size() < 400; ++f)
                    if (matches(t.nodes[n].files[f].name)) hits.emplace_back(t.nodes[n].files[f].size, file_row(n, f, 0));
            }
            std::stable_sort(hits.begin(), hits.end(), [](auto& a, auto& b) { return a.first > b.first; });
            out.push_back(heading(-1, L"MATCHES", std::to_wstring(hits.size()) + (hits.size() >= 400 ? L"+" : L"")));
            for (auto& [s, r] : hits) {
                r.sub = r.path;
                out.push_back(std::move(r));
            }
            return out;
        }
        out.push_back(heading(-1, L"FOLDERS", disk(t.size)));
        emit(out, 0, 0);
        // the largest files anywhere
        {
            std::vector<ToolRow> kids;
            for (size_t i = 0; i < t.largest.size() && i < 100; ++i) {
                const auto& b = t.largest[i];
                ToolRow r;
                r.key = kBig + static_cast<std::int64_t>(i);
                r.indent = 1;
                r.title = b.name;
                r.path = fs::join(analyze::path_of(t, b.node), b.name);
                r.sub = analyze::path_of(t, b.node);
                r.right = disk(b.size);
                r.tick = protected_path(r.path) ? -1 : ticked_.count(r.key) ? 1 : 0;
                kids.push_back(std::move(r));
            }
            if (!kids.empty()) {
                const bool open = open_.count(kFoldBig) != 0;
                out.push_back(fold(kFoldBig, L"Largest files on the drive", std::to_wstring(kids.size()), open));
                if (open)
                    for (auto& k : kids) out.push_back(std::move(k));
            }
        }
        // kinds of file
        {
            std::vector<std::pair<std::string, analyze::TypeStat>> types(t.types.begin(), t.types.end());
            std::sort(types.begin(), types.end(), [](auto& a, auto& b) { return a.second.size > b.second.size; });
            const bool open = open_.count(kFoldTypes) != 0;
            out.push_back(fold(kFoldTypes, L"Kinds of file", std::to_wstring(types.size()), open));
            if (open)
                for (size_t i = 0; i < types.size(); ++i) {
                    ToolRow r;
                    r.key = kType + static_cast<std::int64_t>(i);
                    r.indent = 1;
                    r.title = W(types[i].first);
                    r.sub = plural_w(static_cast<std::int64_t>(types[i].second.files), "file") + L" · " + share(types[i].second.size);
                    r.right = disk(types[i].second.size);
                    out.push_back(std::move(r));
                }
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        if (!tree_) return {L"Where the space went", L""};
        const analyze::Tree& t = *tree_;
        std::wstring sub = t.root + L" · " + disk(t.size) + L" in " + W(commas(static_cast<std::int64_t>(t.files))) + L" files";
        if (t.alloc > t.size) sub += L" (" + disk(t.alloc) + L" on disk)";
        if (t.hardlinks) sub += L" · " + W(commas(static_cast<std::int64_t>(t.hardlinks))) + L" hard links counted once";
        sub += t.method == "mft" ? L" · read from the drive's file table" : L"";
        return {L"Where the space went", sub};
    }
    std::pair<std::wstring, bool> action() const override {
        return {ticked_.empty() ? L"Recycle" : L"Recycle (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override { return {L"Nothing to show", L"Nothing matches the filter."}; }
    std::wstring footer() const override {
        std::uint64_t total = 0;
        for (auto k : ticked_) total += size_of(k);
        return ticked_.empty() ? L"Tick folders or files to recycle them" : std::to_wstring(ticked_.size()) + L" ticked · " + disk(total);
    }

    void toggle(std::int64_t key) override {   // the tick box
        if (key == kFoldBig || key == kFoldTypes) {
            click(key);
            return;
        }
        const std::wstring p = path_for(key);
        if (p.empty() || key == kFolder || protected_path(p)) return;
        if (!ticked_.erase(key)) ticked_.insert(key);
    }
    void click(std::int64_t key) override {   // the row: a folder opens or closes, a file is ticked
        if (is_fold(key)) {
            if (!open_.erase(key)) open_.insert(key);
            return;
        }
        toggle(key);
    }
    std::wstring start_tip() const override {
        return L"Read every folder on the drive and add up what's in it. Reading changes nothing";
    }

    std::vector<Extra> extras() const override {
        return {{"drive", L"Other drive…", L"Analyze another drive", true}};
    }
    std::optional<Choice> choice() const override {
        if (action_ != "drive") return std::nullopt;
        drives_.clear();
        std::vector<std::wstring> labels;
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i))) continue;
            const std::wstring root = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\";
            const UINT type = GetDriveTypeW(root.c_str());
            if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
            ULARGE_INTEGER avail{}, total{}, fr{};
            if (!GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &fr)) continue;
            wchar_t label[MAX_PATH]{};
            GetVolumeInformationW(root.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0);
            drives_.push_back(root);
            labels.push_back(root.substr(0, 2) + L"  " + (label[0] ? std::wstring(label) : L"Local Disk") + L" · " +
                             disk(total.QuadPart - fr.QuadPart) + L" used of " + disk(total.QuadPart));
        }
        int pre = 0;
        for (size_t i = 0; i < drives_.size(); ++i)
            if (_wcsicmp(drives_[i].c_str(), drive_.c_str()) == 0) pre = static_cast<int>(i);
        return Choice{L"Analyze which drive?", L"Every folder on it is read and added up. Nothing is changed.", L"Analyze", labels, pre};
    }
    void chose(int i) override {
        if (i >= 0 && static_cast<size_t>(i) < drives_.size()) drive_ = drives_[static_cast<size_t>(i)];
    }
    std::optional<Confirm> confirm() const override {
        if (!action_.empty()) return std::nullopt;
        std::vector<std::wstring> names;
        std::uint64_t total = 0;
        for (auto k : ticked_) {
            names.push_back(path_for(k) + L"  (" + disk(size_of(k)) + L")");
            total += size_of(k);
        }
        return Confirm{L"Move " + plural_w(static_cast<std::int64_t>(names.size()), "item") + L" to the Recycle Bin?",
                       join_lines(names) + L"\n\n" + disk(total) + L" in all. You can restore them from the Recycle Bin, or with Undo.",
                       L"Recycle"};
    }

    Job job() const override {
        if (action_ == "drive") {
            auto slot = slot_;
            const std::wstring drive = drive_;
            return [slot, drive](const Progress& progress) {
                std::atomic<bool> never{false};
                Json r = read(slot, drive, &never, progress);
                return Json{{"stage", "drive"}, {"ok", !r.is_null()}};
            };
        }
        std::vector<std::pair<std::int64_t, std::wstring>> chosen;
        for (auto k : ticked_) chosen.emplace_back(k, path_for(k));
        return [chosen](const Progress& progress) {
            Json done = Json::array(), failed = Json::array(), paths = Json::array();
            for (size_t i = 0; i < chosen.size(); ++i) {
                progress(L"Recycling " + fs::basename(chosen[i].second) + L"…", double(i) / double(chosen.size()));
                try {
                    cleaner::recycle(chosen[i].second);
                    done.push_back(chosen[i].first);
                    paths.push_back(utf8(chosen[i].second));
                } catch (const std::exception& e) {
                    failed.push_back({{"path", utf8(chosen[i].second)}, {"why", e.what()}});
                }
            }
            if (paths.size() == 1)
                add_history("Moved to the Recycle Bin: " + utf8(fs::basename(wide(paths[0].get<std::string>()))), paths[0].get<std::string>(),
                            "clean", {{"type", "recycle"}, {"path", paths[0]}});
            else if (paths.size() > 1)
                add_history("Moved " + std::to_string(paths.size()) + " items to the Recycle Bin", "From Analyze", "clean",
                            {{"type", "recycle_many"}, {"paths", paths}});
            return Json{{"stage", "recycle"}, {"done", done}, {"failed", failed}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        if (S(out, "stage") == "drive") {
            set_result(Json());
            a.status = scan_status();
            return a;
        }
        std::uint64_t freed = 0;
        // files first (their folder indexes stay put), then folders
        std::vector<std::int64_t> keys;
        for (auto& k : out["done"]) keys.push_back(k.get<std::int64_t>());
        std::sort(keys.begin(), keys.end(), [](auto x, auto y) { return x > y; });
        for (auto k : keys) {
            freed += size_of(k);
            remove(k);
            ticked_.erase(k);
        }
        a.status = L"Moved " + plural_w(static_cast<std::int64_t>(keys.size()), "item") + L" (" + disk(freed) + L") to the Recycle Bin.";
        if (!out["failed"].empty()) {
            std::vector<std::wstring> lines;
            for (auto& f : out["failed"]) lines.push_back(WS(f, "path") + L": " + WS(f, "why"));
            a.warning = Confirm{L"Some couldn't be moved", join_lines(lines), L""};
        }
        return a;
    }

private:
    // keys: folders 1+n; their files kFile + n*64 + i; the largest list kBig + i; kinds kType + i
    static constexpr std::int64_t kFolder = 1, kFile = 1'000'000'000LL, kBig = 900'000'000LL, kType = 950'000'000LL;
    static constexpr std::int64_t kFoldBig = -50, kFoldTypes = -51;

    static Json read(const std::shared_ptr<TreeSlot>& slot, const std::wstring& drive, const std::atomic<bool>* cancel, const Progress& progress) {
        try {
            auto tree = analyze::scan(drive, cancel, [&](std::uint64_t files, std::uint64_t bytes, const std::wstring& where) {
                if (bytes)
                    progress(L"Read " + W(commas(static_cast<std::int64_t>(files))) + L" files (" + disk(bytes) + L")…", -1);
                else
                    progress(where + L" " + W(commas(static_cast<std::int64_t>(files))), -1);
            });
            std::lock_guard g(slot->mu);
            slot->tree = tree;
            return Json{{"ok", true}};
        } catch (const analyze::Cancelled&) {
            return Json();
        }
    }
    static bool is_fold(std::int64_t key) { return key == kFoldBig || key == kFoldTypes || (key >= kFolder && key < kBig); }

    std::wstring share(std::uint64_t size) const {
        if (!tree_ || !tree_->size) return L"";
        const double pct = 100.0 * static_cast<double>(size) / static_cast<double>(tree_->size);
        return pct >= 1 ? std::to_wstring(static_cast<int>(pct + 0.5)) + L"%" : L"under 1%";
    }
    ToolRow folder_row(std::uint32_t n, int indent) const {
        const analyze::Node& nd = tree_->nodes[n];
        ToolRow r;
        r.key = kFolder + n;
        r.group = true;
        r.chevron = !nd.kids.empty() || !nd.files.empty();
        r.open = open_.count(r.key) != 0;
        r.indent = indent;
        r.title = n == 0 ? tree_->root : nd.name;
        r.path = analyze::path_of(*tree_, n);
        r.sub = plural_w(static_cast<std::int64_t>(nd.all_files), "file") + L" · " + share(nd.size) + (nd.denied ? L" · couldn't be read" : L"");
        r.right = disk(nd.size);
        r.tick = n == 0 || protected_path(r.path) ? -1 : ticked_.count(r.key) ? 1 : 0;
        return r;
    }
    ToolRow file_row(std::uint32_t n, size_t f, int indent) const {
        const analyze::File& fl = tree_->nodes[n].files[f];
        ToolRow r;
        r.key = kFile + static_cast<std::int64_t>(n) * 64 + static_cast<std::int64_t>(f);
        r.indent = indent;
        r.title = fl.name;
        r.path = fs::join(analyze::path_of(*tree_, n), fl.name);
        r.right = disk(fl.size);
        r.sub = W(analyze::file_type(fl.name));
        r.tick = protected_path(r.path) ? -1 : ticked_.count(r.key) ? 1 : 0;
        return r;
    }
    void emit(std::vector<ToolRow>& out, std::uint32_t n, int indent) const {
        out.push_back(folder_row(n, indent));
        if (!open_.count(kFolder + n) || indent >= 12) return;
        const analyze::Node& nd = tree_->nodes[n];
        size_t shown = 0;
        for (auto k : nd.kids) {
            if (++shown > 300) break;   // (a folder with thousands of sub-folders: the biggest 300)
            emit(out, k, indent + 1);
        }
        for (size_t f = 0; f < nd.files.size(); ++f) out.push_back(file_row(n, f, indent + 1));
    }
    std::wstring path_for(std::int64_t key) const {
        if (!tree_) return L"";
        if (key >= kFile) {
            const auto n = static_cast<std::uint32_t>((key - kFile) / 64);
            const auto f = static_cast<size_t>((key - kFile) % 64);
            if (n < tree_->nodes.size() && f < tree_->nodes[n].files.size()) return fs::join(analyze::path_of(*tree_, n), tree_->nodes[n].files[f].name);
            return L"";
        }
        if (key >= kBig && key < kType) {
            const auto i = static_cast<size_t>(key - kBig);
            if (i < tree_->largest.size()) return fs::join(analyze::path_of(*tree_, tree_->largest[i].node), tree_->largest[i].name);
            return L"";
        }
        if (key >= kFolder && key < kBig && static_cast<size_t>(key - kFolder) < tree_->nodes.size())
            return analyze::path_of(*tree_, static_cast<std::uint32_t>(key - kFolder));
        return L"";
    }
    std::uint64_t size_of(std::int64_t key) const {
        if (!tree_) return 0;
        if (key >= kFile) {
            const auto n = static_cast<std::uint32_t>((key - kFile) / 64);
            const auto f = static_cast<size_t>((key - kFile) % 64);
            return n < tree_->nodes.size() && f < tree_->nodes[n].files.size() ? tree_->nodes[n].files[f].size : 0;
        }
        if (key >= kBig && key < kType) {
            const auto i = static_cast<size_t>(key - kBig);
            return i < tree_->largest.size() ? tree_->largest[i].size : 0;
        }
        const auto n = static_cast<size_t>(key - kFolder);
        return n < tree_->nodes.size() ? tree_->nodes[n].size : 0;
    }
    void remove(std::int64_t key) {
        if (!tree_) return;
        if (key >= kFile) {
            const auto n = static_cast<std::uint32_t>((key - kFile) / 64);
            const auto f = static_cast<size_t>((key - kFile) % 64);
            if (n < tree_->nodes.size() && f < tree_->nodes[n].files.size()) analyze::remove_file(*tree_, n, tree_->nodes[n].files[f].name);
        } else if (key >= kBig && key < kType) {
            const auto i = static_cast<size_t>(key - kBig);
            if (i < tree_->largest.size()) {
                const auto b = tree_->largest[i];
                analyze::remove_file(*tree_, b.node, b.name);
            }
        } else {
            analyze::remove_node(*tree_, static_cast<std::uint32_t>(key - kFolder));
        }
        ticked_.clear();   // (file positions move when one goes)
    }

    std::shared_ptr<TreeSlot> slot_;
    std::shared_ptr<analyze::Tree> tree_;
    std::wstring drive_;
    mutable std::vector<std::wstring> drives_;
    std::set<std::int64_t> open_, ticked_;
};

// ============================================================================================================
// Registry: entries left behind by programs that are gone (pdu_registry's rules), by rule; fix the
// ticked ones (each rechecked, backed up, verified, a related group put back if one fails), ignore some
// for good, or offer the ignored ones again.

class Registry final : public ToolModel {
public:
    Registry(Json& settings, std::function<void()> save) : settings_(settings), save_(std::move(save)) {}

    Scanner scanner() const override {
        std::vector<std::string> ignore = ignored();
        auto icons = icons_;
        return [ignore, icons](const std::atomic<bool>& cancel, const Progress& progress) {
            {
                // the Registry Editor's own icon, beside every finding (it bobs in as the rows appear)
                wchar_t win[MAX_PATH]{};
                ::GetWindowsDirectoryW(win, MAX_PATH);
                auto px = win::icon_bgra(std::wstring(win) + L"\\regedit.exe", 0, 48);
                std::lock_guard g(icons->lock);
                icons->pixels.clear();
                if (!px.empty()) icons->pixels[kRegIcon] = {48, std::move(px)};
            }
            try {
                size_t n = 0;
                const size_t total = regclean::rules().size();
                Json r = regclean::scan(&cancel, [&](const std::string& key, const Json&) {
                    ++n;
                    std::string title = key;
                    for (auto& rule : regclean::rules())
                        if (key == rule.key) title = rule.title;
                    progress(L"Checked " + W(title) + L"…", double(n) / double(total));
                }, ignore);
                r["report_file"] = utf8(regclean::save_report(S(r, "report"), regclean::backups_folder()));
                return r;
            } catch (const regclean::Cancelled&) {
                return Json();
            }
        };
    }
    std::shared_ptr<Icons> icons() const override { return icons_; }
    void set_result(Json result) override {
        issues_ = result.value("issues", Json::array());
        report_ = WS(result, "report_file");
        admin_ = result.contains("env") && B(result["env"], "admin");
        preset("recommended");
    }
    void clear() override {
        issues_ = Json::array();
        ticked_.clear();
    }
    std::wstring scan_status() const override {
        return issues_.empty() ? L"No registry leftovers found." : L"Found " + plural_w(static_cast<std::int64_t>(issues_.size()), "registry leftover") + L".";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        std::int64_t h = 0;
        for (auto& rule : regclean::rules()) {
            std::vector<ToolRow> mine;
            for (size_t i = 0; i < issues_.size(); ++i) {
                const Json& x = issues_[i];
                if (S(x, "cat") != rule.key) continue;
                if (!matches(WS(x, "title") + L" " + WS(x, "why") + L" " + WS(x, "path"))) continue;
                ToolRow r;
                r.key = 1 + static_cast<std::int64_t>(i);
                r.title = WS(x, "title");
                std::wstring sub = WS(x, "why");
                if (x["owner"].is_string()) sub += L" · its program " + WS(x, "owner") + L" is still installed";
                if (x.contains("also")) sub += L" · " + plural_w(static_cast<std::int64_t>(x["also"].size()) + 1, "place");
                if (B(x, "locked")) sub += L" · needs administrator rights";
                if (!S(x, "alt").empty()) sub += L" · Windows will use " + WS(x, "alt") + L" instead";
                r.sub = sub;
                r.right = W(S(x, "kind"));
                r.icon = kRegIcon;
                r.tick = B(x, "locked") ? -1 : ticked_.count(r.key) ? 1 : 0;
                mine.push_back(std::move(r));
            }
            if (mine.empty()) continue;
            out.push_back(heading(-1 - h++, W(rule.title), W(std::string(rule.risk)) + L" risk · " + std::to_wstring(mine.size())));
            for (auto& m : mine) out.push_back(std::move(m));
        }
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        if (issues_.empty()) return {L"No registry leftovers", L"Every entry the 15 rules check points to something that's there"};
        size_t locked = 0;
        for (auto& x : issues_) locked += B(x, "locked");
        std::wstring sub = plural_w(static_cast<std::int64_t>(issues_.size()), "leftover") + L" found";
        if (locked) sub += L" · " + std::to_wstring(locked) + L" need administrator rights";
        sub += L" · only entries whose file is certainly gone are offered";
        return {L"Registry leftovers", sub};
    }
    std::pair<std::wstring, bool> action() const override {
        return {ticked_.empty() ? L"Fix" : L"Fix (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override { return {L"Nothing to show", L"Nothing matches the filter."}; }
    std::wstring footer() const override { return std::to_wstring(ticked_.size()) + L" of " + std::to_wstring(issues_.size()) + L" ticked"; }

    void toggle(std::int64_t key) override {
        const Json* x = find(key);
        if (!x || B(*x, "locked")) return;
        if (!ticked_.erase(key)) ticked_.insert(key);
    }
    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Recommended", "recommended"}, {L"All", "all"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        for (size_t i = 0; i < issues_.size(); ++i) {
            const Json& x = issues_[i];
            if (B(x, "locked") || key == "none") continue;
            if (key == "all" || B(x, "tick")) ticked_.insert(1 + static_cast<std::int64_t>(i));
        }
    }
    std::string preset_now() const override {
        for (const char* p : {"recommended", "all", "none"}) {
            std::set<std::int64_t> want;
            for (size_t i = 0; i < issues_.size(); ++i) {
                const Json& x = issues_[i];
                if (B(x, "locked") || std::string(p) == "none") continue;
                if (std::string(p) == "all" || B(x, "tick")) want.insert(1 + static_cast<std::int64_t>(i));
            }
            if (want == ticked_) return p;
        }
        return "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "recommended") return L"Low-risk entries whose program is certainly gone";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"Look for registry entries left by programs that are gone. Scanning only reads; nothing changes until you choose";
    }

    std::vector<Extra> extras() const override {
        std::vector<Extra> x;
        x.push_back({"ignore", ticked_.empty() ? L"Ignore" : L"Ignore (" + std::to_wstring(ticked_.size()) + L")",
                     L"Never offer the ticked entries again", !ticked_.empty()});
        const size_t n = ignored().size();
        if (n) x.push_back({"unignore", L"Ignored (" + std::to_wstring(n) + L")…", L"Offer the ignored entries again at the next scan", true});
        x.push_back({"report", L"Open report", L"The scan's full report (every finding, where it is, why)", !report_.empty()});
        return x;
    }
    std::optional<Confirm> confirm() const override {
        if (action_ == "report" || action_ == "ignore") return std::nullopt;
        if (action_ == "unignore")
            return Confirm{L"Offer the ignored entries again?",
                           L"The " + plural_w(static_cast<std::int64_t>(ignored().size()), "entry") + L" you ignored will show at the next scan.",
                           L"Offer again"};
        size_t risky = 0;
        std::vector<std::wstring> names;
        for (auto k : ticked_)
            if (const Json* x = find(k)) {
                names.push_back(WS(*x, "title"));
                risky += S(*x, "risk") != "low";
            }
        return Confirm{L"Fix " + plural_w(static_cast<std::int64_t>(names.size()), "registry leftover") + L"?",
                       join_lines(names) + L"\n\n" + (risky ? std::to_wstring(risky) + L" of them are rated medium or high risk.\n\n" : L"") +
                           L"Each one is checked again first, every key is backed up to a .reg file, each change is verified, and "
                           L"related changes are put back if one fails. Undo (here or in History) puts it all back." +
                           (admin_ ? L" A restore point is made first." : L""),
                       L"Fix"};
    }

    Job job() const override {
        if (action_ == "report") {
            const std::wstring file = report_;
            return [file](const Progress&) {
                ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return Json{{"stage", "report"}};
            };
        }
        if (action_ == "ignore" || action_ == "unignore") {
            const std::string stage = action_;
            return [stage](const Progress&) { return Json{{"stage", stage}}; };
        }
        Json chosen = Json::array();
        for (auto k : ticked_)
            if (const Json* x = find(k)) chosen.push_back(*x);
        const bool admin = admin_;
        return [chosen, admin](const Progress& progress) {
            std::string restore;
            if (admin) {
                progress(L"Making a restore point first…", 0.05);
                auto rp = drivers::sys().create_restore_point("Before registry fix (Orbit)");
                restore = rp.status;
            }
            progress(L"Backing up and fixing…", 0.3);
            Json r = regclean::fix(chosen, regclean::backups_folder());
            if (!r["fixed"].empty())
                add_history("Fixed " + plural(static_cast<std::int64_t>(r["fixed"].size()), "registry leftover"), "Backup: " + S(r, "backup"),
                            "clean", {{"type", "reg"}, {"file", r["backup"]}});
            r["stage"] = "fix";
            r["restore"] = restore;
            return r;
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        const std::string stage = S(out, "stage");
        if (stage == "report") {
            a.status = L"The report is open.";
            return a;
        }
        if (stage == "ignore") {
            Json list = settings_.contains("registry_ignore") && settings_["registry_ignore"].is_array() ? settings_["registry_ignore"] : Json::array();
            std::set<std::string> gone;
            for (auto k : ticked_)
                if (const Json* x = find(k)) {
                    list.push_back(S(*x, "id"));
                    gone.insert(S(*x, "id"));
                }
            settings_["registry_ignore"] = list;
            if (save_) save_();
            drop(gone);
            a.status = L"Ignored " + plural_w(static_cast<std::int64_t>(gone.size()), "entry") + L". They won't be offered again.";
            return a;
        }
        if (stage == "unignore") {
            settings_["registry_ignore"] = Json::array();
            if (save_) save_();
            a.status = L"The ignored entries will show at the next scan.";
            return a;
        }
        std::set<std::string> gone;
        for (auto& i : out["fixed"]) gone.insert(S(i, "id"));
        for (auto& i : out["skipped"]) gone.insert(S(i, "id"));
        drop(gone);
        const auto fixed = static_cast<std::int64_t>(out["fixed"].size());
        const auto bad = static_cast<std::int64_t>(out["failed"].size() + out["stopped"].size());
        a.status = L"Fixed " + plural_w(fixed, "registry leftover") + (bad ? L", " + std::to_wstring(bad) + L" left as they were" : L"") + L".";
        if (!out["failed"].empty()) {
            std::vector<std::wstring> lines;
            for (auto& f : out["failed"]) lines.push_back(WS(f[0], "title") + L": " + W(f[1].get<std::string>()));
            std::wstring more;
            if (!out["rolled_back"].empty()) more += std::to_wstring(out["rolled_back"].size()) + L" related changes were put back. ";
            if (!out["stopped"].empty()) more += std::to_wstring(out["stopped"].size()) + L" related entries were left alone. ";
            if (!out["unrecovered"].empty())
                more += std::to_wstring(out["unrecovered"].size()) + L" related changes couldn't be put back: restore them from the backup (" +
                        WS(out, "backup") + L").";
            a.warning = Confirm{L"Some couldn't be removed", join_lines(lines, 6) + (more.empty() ? L"" : L"\n\n" + more), L""};
        }
        if (fixed) a.note = L"Fixed " + plural_w(fixed, "registry leftover");
        return a;
    }

private:
    std::vector<std::string> ignored() const {
        std::vector<std::string> out;
        if (settings_.contains("registry_ignore") && settings_["registry_ignore"].is_array())
            for (auto& v : settings_["registry_ignore"])
                if (v.is_string()) out.push_back(v.get<std::string>());
        return out;
    }
    const Json* find(std::int64_t key) const {
        const auto i = static_cast<size_t>(key - 1);
        return key >= 1 && i < issues_.size() ? &issues_[i] : nullptr;
    }
    void drop(const std::set<std::string>& ids) {
        Json keep = Json::array();
        for (auto& x : issues_)
            if (!ids.count(S(x, "id"))) keep.push_back(x);
        issues_ = keep;
        preset("recommended");
    }

    static constexpr std::int64_t kRegIcon = 1;

    Json& settings_;
    std::function<void()> save_;
    Json issues_ = Json::array();
    std::wstring report_;
    bool admin_ = false;
    std::set<std::int64_t> ticked_;
    std::shared_ptr<Icons> icons_ = std::make_shared<Icons>();
};

// ============================================================================================================
// Maintenance: Windows' own refresh jobs. Optimize runs the safe ones straight away from the planet page;
// "Choose jobs" opens them all as a list to tick and run, each one's result on its row.

// The ones Optimize runs: quick, nothing closes, nothing needs a restart (the last two need
// administrator rights and are left out without them).
bool safe_job(const std::string& key) {
    return key == "dns" || key == "thumbs" || key == "icons" || key == "trim" || key == "standby";
}

class Maintenance final : public ToolModel {
public:
    bool one_click() const override { return true; }
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress&) { return Json{{"admin", win::is_admin()}}; };
    }
    void set_result(Json result) override {
        admin_ = B(result, "admin");
        if (!started_) preset("quick");
        started_ = true;
    }
    void clear() override {}
    std::wstring scan_status() const override { return L"Tick the jobs to run."; }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        const auto& jobs = maint::jobs();
        for (size_t i = 0; i < jobs.size(); ++i) {
            const auto& j = jobs[i];
            if (!matches(W(j.title) + L" " + W(j.what))) continue;
            ToolRow r;
            r.key = 1 + static_cast<std::int64_t>(i);
            r.title = W(j.title);
            const bool locked = j.admin && !admin_;
            auto d = done_.find(j.key);
            r.sub = d != done_.end() ? W(d->second.second) : W(j.what) + (locked ? L" · needs administrator rights" : L"");
            r.right = d != done_.end() ? (d->second.first ? L"Done" : L"Failed") : j.restart ? L"needs a restart" : L"";
            r.tick = locked ? -1 : ticked_.count(j.key) ? 1 : 0;
            out.push_back(std::move(r));
        }
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        return {L"Tune up Windows", admin_ ? L"Windows' own refresh jobs · tick the ones to run"
                                           : L"Windows' own refresh jobs · some need Orbit to run as administrator"};
    }
    std::pair<std::wstring, bool> action() const override {
        return {ticked_.empty() ? L"Run" : L"Run (" + std::to_wstring(ticked_.size()) + L")", !ticked_.empty()};
    }
    std::pair<std::wstring, std::wstring> empty() const override { return {L"Nothing to show", L"Nothing matches the filter."}; }
    std::wstring footer() const override { return std::to_wstring(ticked_.size()) + L" ticked"; }
    void toggle(std::int64_t key) override {
        const auto& jobs = maint::jobs();
        const auto i = static_cast<size_t>(key - 1);
        if (key < 1 || i >= jobs.size() || (jobs[i].admin && !admin_)) return;
        if (!ticked_.erase(jobs[i].key)) ticked_.insert(jobs[i].key);
    }
    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        return {{L"Quick", "quick"}, {L"All", "all"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        for (auto& j : maint::jobs()) {
            if (j.admin && !admin_) continue;
            if (key == "all" || (key == "quick" && (j.key == "dns" || j.key == "thumbs" || j.key == "icons"))) ticked_.insert(j.key);
        }
    }
    std::string preset_now() const override {
        for (const char* p : {"quick", "all", "none"}) {
            std::set<std::string> want;
            for (auto& j : maint::jobs()) {
                if (j.admin && !admin_) continue;
                if (std::string(p) == "all" || (std::string(p) == "quick" && (j.key == "dns" || j.key == "thumbs" || j.key == "icons")))
                    want.insert(j.key);
            }
            if (want == ticked_) return p;
        }
        return "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "quick") return L"The quick, harmless ones: DNS, thumbnails and icons";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"Runs Windows' quick, safe refresh jobs: DNS, thumbnails, icons, and as administrator SSD TRIM and standby memory";
    }

    std::optional<Confirm> confirm() const override {
        std::vector<std::wstring> notes;
        if (ticked_.count("explorer")) notes.push_back(L"Restart Explorer: the taskbar and folder windows close and come back.");
        if (ticked_.count("network")) notes.push_back(L"Reset the network stack: restart the PC afterwards; VPN and proxy settings may need setting up again.");
        if (ticked_.count("components")) notes.push_back(L"Clean up Windows updates: takes a while, and updates installed so far can't be uninstalled afterwards.");
        if (notes.empty()) return std::nullopt;
        return Confirm{L"Run " + plural_w(static_cast<std::int64_t>(ticked_.size()), "job") + L"?", join_lines(notes), L"Run"};
    }
    Job job() const override {
        std::vector<std::string> keys;
        if (action_ == "quick") {   // Optimize: the safe ones this PC can run
            const bool admin = win::is_admin();
            for (auto& j : maint::jobs())
                if (safe_job(j.key) && (!j.admin || admin)) keys.push_back(j.key);
        } else {
            for (auto& j : maint::jobs())
                if (ticked_.count(j.key)) keys.push_back(j.key);
        }
#ifndef NDEBUG
        // Tests: ORBIT_TEST_FAKE_JOBS=1 pretends to run them (progress, a short wait, "done"); nothing runs.
        const bool fake = ::GetEnvironmentVariableW(L"ORBIT_TEST_FAKE_JOBS", nullptr, 0) > 0;
#else
        constexpr bool fake = false;
#endif
        return [keys, fake](const Progress& progress) {
            Json res = Json::object();
            for (size_t i = 0; i < keys.size(); ++i) {
                std::string title = keys[i];
                for (auto& j : maint::jobs())
                    if (j.key == keys[i]) title = j.title;
                const double base = double(i) / double(keys.size()), span = 1.0 / double(keys.size());
                progress(W(title) + L"…", base);
                if (fake) {
                    for (int k = 1; k <= 8; ++k) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(120));
                        progress(W(title) + L" " + std::to_wstring(k * 100 / 8) + L"%", base + span * k / 8);
                    }
                    res[keys[i]] = Json::array({true, "(test) " + title + ": nothing was run"});
                    continue;
                }
                try {
                    std::string line = maint::run(keys[i], [&](double f, const std::string& what) {
                        progress(W(what.empty() ? title : what) + (f >= 0 ? L" " + std::to_wstring(static_cast<int>(f * 100)) + L"%" : L"…"),
                                 f >= 0 ? base + span * f : base);
                    }, nullptr);
                    res[keys[i]] = Json::array({true, line});
                } catch (const std::exception& e) {
                    res[keys[i]] = Json::array({false, std::string(e.what())});
                }
            }
            return res;
        };
    }
    ActResult finish(const Json& out) override {
        ActResult a;
        int ok = 0, bad = 0;
        std::vector<std::wstring> problems;
        for (auto& [k, v] : out.items()) {
            done_[k] = {v[0].get<bool>(), v[1].get<std::string>()};
            (v[0].get<bool>() ? ok : bad)++;
            if (!v[0].get<bool>()) {
                std::string title = k;
                for (auto& j : maint::jobs())
                    if (j.key == k) title = j.title;
                problems.push_back(W(title) + L": " + W(v[1].get<std::string>()));
            }
        }
        if (ok) add_history("Ran " + plural(ok, "maintenance job"), "", "other");
        a.status = L"Ran " + plural_w(ok + bad, "job") + L": " + std::to_wstring(ok) + L" done" + (bad ? L", " + std::to_wstring(bad) + L" failed" : L"") + L".";
        if (!problems.empty()) a.warning = Confirm{L"Some jobs didn't finish", join_lines(problems), L""};
        if (action_ == "quick") {   // Optimize: back to the planet, and the note says so (its number counts up)
            a.back_to_planet = true;
            a.note = !ok ? L"Optimization didn't finish"
                     : bad ? L"Optimization complete · " + std::to_wstring(ok) + L" of " + std::to_wstring(ok + bad) + L" jobs done"
                           : L"Optimization complete · " + plural_w(ok, "job") + L" done";
        }
        return a;
    }

private:
    bool admin_ = false, started_ = false;
    std::set<std::string> ticked_;
    std::map<std::string, std::pair<bool, std::string>> done_;
};

// ============================================================================================================
// Shutdown: what Windows should do and when; Arm, and Windows does it then (even with Orbit closed).

std::wstring fmt_when(double ts) {   // "today at 4:45 PM", "tomorrow at ...", "Wed 17 Dec at ..."
    const std::time_t t = static_cast<std::time_t>(ts), now = std::time(nullptr);
    std::tm lt{}, ln{};
    localtime_s(&lt, &t);
    localtime_s(&ln, &now);
    std::tm tomorrow = ln;
    tomorrow.tm_mday += 1;
    std::mktime(&tomorrow);
    wchar_t clock[32], day[32];
    wcsftime(clock, 32, L"%I:%M %p", &lt);
    std::wstring c = clock;
    if (!c.empty() && c[0] == L'0') c.erase(0, 1);
    std::wstring d;
    if (lt.tm_year == ln.tm_year && lt.tm_yday == ln.tm_yday) d = L"today";
    else if (lt.tm_year == tomorrow.tm_year && lt.tm_yday == tomorrow.tm_yday) d = L"tomorrow";
    else {
        wcsftime(day, 32, L"%a %d %b", &lt);
        d = day;
    }
    return d + L" at " + c;
}

std::wstring fmt_left(long long secs) {
    secs = std::max(0LL, secs);
    const long long h = secs / 3600, m = secs % 3600 / 60;
    return h ? std::to_wstring(h) + L" h " + (m < 10 ? L"0" : L"") + std::to_wstring(m) + L" min" : std::to_wstring(m) + L" min";
}

class Shutdown final : public ToolModel {
public:
    Shutdown(Json& settings, std::function<void()> save) : settings_(settings), save_(std::move(save)) {
        if (settings_.contains("shutdown_action") && settings_["shutdown_action"].is_string() && power::valid_action(S(settings_, "shutdown_action")))
            action_kind_ = S(settings_, "shutdown_action");
    }
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress&) { return Json{{"hibernate", power::sys().can_hibernate()}}; };
    }
    void set_result(Json result) override {
        can_hibernate_ = !result.contains("hibernate") || B(result, "hibernate");
        if (action_kind_ == "hibernate" && !can_hibernate_) action_kind_ = "shutdown";
    }
    void clear() override {}
    std::wstring scan_status() const override { return armed() ? L"Armed." : L"Choose what and when, then Arm."; }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        out.push_back(heading(-1, L"WHAT WINDOWS DOES"));
        static const std::pair<const char*, const wchar_t*> actions[] = {
            {"shutdown", L"Closes open programs and turns the PC off"},
            {"restart", L"Closes open programs and starts Windows again"},
            {"sleep", L"Keeps your programs open; wakes in a moment"},
            {"hibernate", L"Saves your programs to disk and turns off"}};
        for (size_t i = 0; i < std::size(actions); ++i) {
            ToolRow r;
            r.key = 1 + static_cast<std::int64_t>(i);
            r.title = W(power::noun(actions[i].first));
            const bool off = std::string(actions[i].first) == "hibernate" && !can_hibernate_;
            r.sub = off ? L"Hibernation is turned off on this PC" : actions[i].second;
            r.tick = off || armed() ? -1 : action_kind_ == actions[i].first ? 1 : 0;
            if (armed() && scheduled_action() == actions[i].first) r.right = L"Armed";
            out.push_back(std::move(r));
        }
        out.push_back(heading(-2, L"WHEN"));
        const double now = static_cast<double>(std::time(nullptr));
        for (size_t i = 0; i < std::size(kMinutes); ++i) {
            ToolRow r;
            r.key = 100 + static_cast<std::int64_t>(i);
            const int m = kMinutes[i];
            r.title = m < 60 ? L"In " + std::to_wstring(m) + L" minutes"
                             : L"In " + std::to_wstring(m / 60) + (m % 60 ? L"½" : L"") + (m == 60 ? L" hour" : L" hours");
            r.sub = fmt_when(now + m * 60.0);
            r.tick = armed() ? -1 : minutes_ == m ? 1 : 0;
            out.push_back(std::move(r));
        }
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        if (armed()) {
            const double at = settings_["shutdown_at"].get<double>();
            return {W(power::noun(scheduled_action())) + L" " + fmt_when(at),
                    L"In " + fmt_left(static_cast<long long>(at - static_cast<double>(std::time(nullptr)))) +
                        L" · Windows does it even if Orbit is closed · Disarm cancels it"};
        }
        return {L"Shutdown Scheduler", L"Pick what Windows should do and when, then Arm. It happens even if Orbit is closed."};
    }
    std::pair<std::wstring, bool> action() const override { return {armed() ? L"Disarm" : L"Arm", true}; }
    std::pair<std::wstring, std::wstring> empty() const override { return {L"", L""}; }
    std::wstring footer() const override {
        if (armed()) return L"Armed by Orbit";
        return W(power::noun(action_kind_)) + L" " + fmt_when(static_cast<double>(std::time(nullptr)) + minutes_ * 60.0);
    }
    void toggle(std::int64_t key) override {
        if (armed()) return;
        static const char* actions[] = {"shutdown", "restart", "sleep", "hibernate"};
        if (key >= 1 && key <= 4) {
            const std::string a = actions[key - 1];
            if (a == "hibernate" && !can_hibernate_) return;
            action_kind_ = a;
            settings_["shutdown_action"] = a;
            if (save_) save_();
        } else if (key >= 100 && static_cast<size_t>(key - 100) < std::size(kMinutes)) {
            minutes_ = kMinutes[key - 100];
        }
    }
    std::wstring start_tip() const override { return L"Choose what Windows does and when"; }
    std::optional<Confirm> confirm() const override { return std::nullopt; }   // (armed at once; Disarm undoes it)

    Job job() const override {
        if (armed()) {
            return [](const Progress&) {
                auto [ok, msg] = power::cancel();
                return Json{{"stage", "disarm"}, {"ok", ok}, {"msg", msg}};
            };
        }
        const std::string what = action_kind_;
        const long long secs = minutes_ * 60LL;
        return [what, secs](const Progress&) {
            auto [ok, msg] = power::schedule(what, secs);
            return Json{{"stage", "arm"}, {"ok", ok}, {"msg", msg}, {"action", what}, {"at", static_cast<double>(std::time(nullptr) + secs)}};
        };
    }
    ActResult finish(const Json& out) override {
        ActResult a;
        if (S(out, "stage") == "disarm") {
            if (!B(out, "ok")) {
                a.warning = Confirm{L"Couldn't cancel it", WS(out, "msg"), L""};
                return a;
            }
            const std::string noun = power::noun(scheduled_action());
            settings_.erase("shutdown_at");
            settings_.erase("shutdown_set_at");
            if (save_) save_();
            a.status = L"Scheduled " + W(noun) + L" cancelled.";
            a.back_to_planet = true;   // (the Moon leaves the stage)
            return a;
        }
        if (!B(out, "ok")) {
            a.warning = Confirm{L"Windows refused the schedule", WS(out, "msg"), L""};
            return a;
        }
        const double at = out["at"].get<double>();
        settings_["shutdown_at"] = at;
        settings_["shutdown_set_at"] = static_cast<double>(std::time(nullptr));
        settings_["shutdown_action"] = S(out, "action");
        if (save_) save_();
        const std::string noun = power::noun(S(out, "action"));
        add_history(noun + " scheduled for " + utf8(fmt_when(at)), "Shutdown Scheduler", "power", {{"type", "power"}, {"at", at}});
        a.status = W(noun) + L" scheduled for " + fmt_when(at) + L".";
        a.back_to_planet = true;   // (the Moon takes the stage, with the countdown)
        return a;
    }

private:
    static constexpr int kMinutes[] = {15, 30, 45, 60, 90, 120, 180, 240, 360, 480};
    bool armed() const {
        return settings_.contains("shutdown_at") && settings_["shutdown_at"].is_number() &&
               settings_["shutdown_at"].get<double>() > static_cast<double>(std::time(nullptr));
    }
    std::string scheduled_action() const {
        const std::string a = S(settings_, "shutdown_action");
        return power::valid_action(a) ? a : "shutdown";
    }
    Json& settings_;
    std::function<void()> save_;
    std::string action_kind_ = "shutdown";
    int minutes_ = 60;
    bool can_hibernate_ = true;
};

}  // namespace

std::unique_ptr<ToolModel> make_analyze() { return std::make_unique<Analyze>(); }
std::unique_ptr<ToolModel> make_registry(Json& settings, std::function<void()> save_settings) {
    return std::make_unique<Registry>(settings, std::move(save_settings));
}
std::unique_ptr<ToolModel> make_maintenance() { return std::make_unique<Maintenance>(); }
std::unique_ptr<ToolModel> make_shutdown(Json& settings, std::function<void()> save_settings) {
    return std::make_unique<Shutdown>(settings, std::move(save_settings));
}

}  // namespace orbit::app
