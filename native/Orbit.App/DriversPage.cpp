// The Drivers page as a model for the results list. The engine is Orbit.Core's drivers (devices,
// Windows Update, the makers' own drivers, restore points, backups); this decides what the list shows,
// what's ticked and what each button does. Scans and actions run on worker threads over copies.
//
// Above the list, three tiles: updates, what needs a look, and how many drivers there are. Two tabs:
// "Updates & problems" (devices Device Manager flags, with those that share a cause merged into one
// row; the updates by kind of device; updates hidden in Windows Update; what couldn't be checked) and
// "All drivers" (every driver on this PC, folded by kind).
#include "pch.h"
#include "ToolPages.h"

#include <shellapi.h>

#include <algorithm>
#include <map>
#include <regex>
#include <set>

#include "orbit/drivers.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/settings.h"

namespace orbit::app {
namespace {

using ::orbit::fs::utf8;
using ::orbit::fs::wide;
namespace dr = ::orbit::drivers;

std::wstring W(const std::string& s) { return wide(s); }
std::string S(const Json& v, const char* key) { return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string(); }
std::wstring WS(const Json& v, const char* key) { return W(S(v, key)); }
bool B(const Json& v, const char* key) { return v.contains(key) && v[key].is_boolean() && v[key].get<bool>(); }
std::wstring plural_w(std::int64_t n, const std::string& word) { return W(plural(n, word)); }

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

// '2026-11-02' -> '2 Nov 2026' (the Python app's short_date)
std::wstring short_date(const std::string& iso) {
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const std::regex re(R"(^(\d{4})-(\d{2})-(\d{2})$)");
    std::smatch m;
    if (!std::regex_match(iso, m, re)) return W(iso);
    const int mon = std::stoi(m[2].str()), day = std::stoi(m[3].str());
    if (mon < 1 || mon > 12 || day < 1 || day > 31) return W(iso);
    return std::to_wstring(day) + L" " + W(months[mon - 1]) + L" " + W(m[1].str());
}

// How one update is shown (the Python app's driver_row): its name (the device model when Windows
// Update gives one) and a details line (maker · kind · version · note).
std::pair<std::wstring, std::wstring> describe(const Json& u) {
    std::string title = S(u, "title");
    static const std::regex ver_re(R"(\s-\s*v?(\d+(?:\.\d+)+)\s*$)");
    std::smatch m;
    std::string version, head = title;
    if (std::regex_search(title, m, ver_re)) {
        version = m[1].str();
        head = title.substr(0, static_cast<size_t>(m.position(0)));
    }
    const std::string kind = dr::driver_kind(S(u, "klass"));
    std::string name = S(u, "model");
    if (name.empty()) {   // 'Realtek Semiconductor Corp. - MEDIA' -> 'Realtek Semiconductor Corp. audio driver'
        std::vector<std::string> rest;
        size_t from = 0;
        for (;;) {
            size_t at = head.find(" - ", from);
            std::string part = head.substr(from, at == std::string::npos ? std::string::npos : at - from);
            while (!part.empty() && part.back() == ' ') part.pop_back();
            while (!part.empty() && part.front() == ' ') part.erase(0, 1);
            if (!part.empty() && dr::driver_kind(part) != kind) rest.push_back(part);
            if (at == std::string::npos) break;
            from = at + 3;
        }
        std::string lk = kind;
        std::transform(lk.begin(), lk.end(), lk.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        name = !rest.empty() ? rest[0] + " " + lk + " driver" : title;
    }
    std::vector<std::string> bits = {S(u, "manufacturer"), kind};
    if (!version.empty()) bits.push_back("version " + version);
    if (!S(u, "note").empty()) {
        bits.push_back(S(u, "note"));
    } else if (!S(u, "installed").empty()) {
        bits.push_back("installed " + S(u, "installed"));
    }
    std::string sub;
    for (auto& b : bits)
        if (!b.empty()) sub += (sub.empty() ? "" : " \xC2\xB7 ") + b;
    return {W(name.empty() ? "Driver update" : name), W(sub)};
}

// The kind of device a driver is for, as the page groups them (driver_kind, plus names for the classes
// it leaves raw).
std::string kind_of(const std::string& klass) {
    std::string up;
    for (char c : klass) up += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (up.empty()) return "Other devices";
    if (up == "MIDIENDPOINT") return "MIDI";
    return dr::driver_kind(klass);
}

// 'PCI\VEN_8086&DEV_7ACC&SUBSYS_86941043&REV_11' -> 'PCI\VEN_8086&DEV_7ACC': enough to tell devices apart
std::wstring short_hwid(const std::string& id) {
    std::string out;
    int parts = 0;
    for (char c : id) {
        if (c == '&' && ++parts == 2) break;
        out += c;
    }
    return W(out);
}

// Who made a device, from its hardware ID: ('PCI', 'Intel') for 'PCI\VEN_8086&DEV_7ACC...'. The
// vendor is empty when the ID names none, or the number isn't one of the common makers (then
// 'vendor 1235').
std::pair<std::string, std::string> maker_of(const std::string& hwid) {
    std::string up;
    for (char c : hwid) up += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string bus = up.substr(0, up.find('\\'));
    size_t at = up.find("VEN_");
    if (at == std::string::npos) at = up.find("VID_");
    if (at == std::string::npos || at + 8 > up.size()) return {bus, ""};
    const std::string id = up.substr(at + 4, 4);
    static const std::map<std::string, const char*> pci = {
        {"8086", "Intel"}, {"8087", "Intel"}, {"10DE", "NVIDIA"}, {"1002", "AMD"}, {"1022", "AMD"}, {"10EC", "Realtek"},
        {"14E4", "Broadcom"}, {"168C", "Qualcomm"}, {"17CB", "Qualcomm"}, {"1969", "Qualcomm"}, {"1B21", "ASMedia"},
        {"144D", "Samsung"}, {"15B7", "Western Digital"}, {"1987", "Phison"}, {"1C5C", "SK hynix"}};
    static const std::map<std::string, const char*> usb = {
        {"8087", "Intel"}, {"046D", "Logitech"}, {"1235", "Focusrite"}, {"0BDA", "Realtek"}, {"1532", "Razer"},
        {"045E", "Microsoft"}, {"05AC", "Apple"}, {"0B05", "ASUS"}, {"1B1C", "Corsair"}, {"054C", "Sony"},
        {"057E", "Nintendo"}, {"0A12", "Cambridge Silicon Radio"}, {"2109", "VIA Labs"}, {"0781", "SanDisk"}};
    const auto& table = up.compare(0, 3, "USB") == 0 || up.compare(0, 3, "HID") == 0 ? usb : pci;
    const auto it = table.find(id);
    return {bus, it != table.end() ? it->second : "vendor " + id};
}

std::wstring device_name(const Json& d) {
    const std::string f = S(d, "FriendlyName");
    return W(f.empty() ? S(d, "DeviceName") : f);
}

class Drivers final : public ToolModel {
public:
    explicit Drivers(Json& settings) : settings_(settings) {}

    Scanner scanner() const override {
        return [](const std::atomic<bool>& cancel, const Progress& progress) {
            static const std::map<std::string, std::pair<std::wstring, double>> next = {
                {"installed", {L"Asking Windows Update for driver updates (a minute or so)…", 0.15}},
                {"wu", {L"Asking Intel, NVIDIA and AMD…", 0.8}},
                {"intel", {L"Asking NVIDIA and AMD…", 0.88}},
                {"nvidia", {L"Asking AMD…", 0.95}},
                {"amd", {L"Done", 1.0}}};
            progress(L"Reading this PC's devices and drivers…", 0.02);
            Json r = dr::scan(
                [&](const std::string& key, const std::string&, const std::string&) {
                    auto it = next.find(key);
                    if (it != next.end()) progress(it->second.first, it->second.second);
                },
                &cancel, [](const std::string&) {});
            if (B(r, "aborted")) return Json();
            return r;
        };
    }

    std::vector<Tile> tiles() const override {
        std::vector<Tile> t;
        const auto open = static_cast<std::int64_t>(open_updates());
        if (!errors_.empty() && updates_.empty())
            t.push_back({L"?", L"updates: couldn't check", L"Windows Update didn't answer. Scan again in a moment", 0});
        else
            t.push_back({std::to_wstring(open), open == 1 ? L"driver update" : L"driver updates",
                         open ? L"Newer drivers found. Tick the ones you want, then Install" : L"Nothing newer from Windows Update or the makers",
                         0});
        const auto look = static_cast<std::int64_t>(problem_groups().size());
        t.push_back({std::to_wstring(look), look == 1 ? L"needs a look" : L"need a look",
                     look ? L"Devices Device Manager flags: missing drivers, or devices that can't start" : L"No device has a problem",
                     0});
        t.push_back({std::to_wstring(installed_.size()), L"drivers on this PC", L"Every driver installed: see All drivers", 0});
        return t;
    }
    std::vector<std::pair<std::wstring, std::string>> views() const override {
        return {{L"Updates & problems", "main"}, {L"All drivers", "all"}};
    }
    std::string view() const override { return view_; }
    void set_view(const std::string& key) override { view_ = key == "all" ? "all" : "main"; }

    void set_result(Json result) override {
        installed_ = result.value("installed", Json::array());
        updates_ = result.value("updates", Json::array());
        hidden_ = result.value("hidden", Json::array());
        problems_ = result.value("problems", Json::array());
        errors_ = result.value("errors", Json::array());
        steps_ = result.value("steps", Json::object());
        done_.clear();
        open_.clear();
        view_ = "main";
        preset("all");
    }
    std::vector<std::pair<std::string, Json>> dash(bool failed) const override {
        const bool err = failed || (!errors_.empty() && updates_.empty());
        return {{"drivers", Json{{"updates", static_cast<std::int64_t>(updates_.size())},
                                 {"installed", static_cast<std::int64_t>(installed_.size())}, {"err", err}}}};
    }
    void clear() override {
        installed_ = updates_ = hidden_ = problems_ = errors_ = Json::array();
        steps_ = Json::object();
        ticked_.clear();
        done_.clear();
    }
    std::wstring scan_status() const override {
        if (!errors_.empty() && updates_.empty()) return L"Couldn't check Windows Update. Try again in a moment.";
        if (!updates_.empty()) return L"Found " + plural_w(static_cast<std::int64_t>(updates_.size()), "driver update") + L".";
        if (!problems_.empty()) {
            const auto n = static_cast<std::int64_t>(problem_groups().size());
            return L"No driver updates. " + std::to_wstring(n) + (n == 1 ? L" thing needs a look." : L" things need a look.");
        }
        return L"Your drivers are up to date.";
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        if (view_ == "all") {
            all_drivers(out);
            return out;
        }
        // devices with a problem (those with the same cause as one row that folds open)
        {
            std::vector<ToolRow> mine;
            std::int64_t g = 0;
            for (const auto& grp : problem_groups()) {
                std::vector<ToolRow> kids;
                for (auto i : grp.members) {
                    const Json& p = problems_[i];
                    if (!matches(device_name(p) + L" " + WS(p, "ProblemText") + L" " + WS(p, "DeviceID") + L" " + grp.title)) continue;
                    ToolRow r;
                    r.key = kProblem + static_cast<std::int64_t>(i);
                    r.title = device_name(p);
                    const bool fix = !S(p, "fix").empty();
                    const int code = p.value("Problem", 0);
                    r.sub = WS(p, "ProblemText") + (fix ? L" · A driver for it is listed below"
                                                        : code == 28 ? L" · Windows Update has no driver for it" : L"") +
                            (S(p, "HardWareID").empty() ? L"" : L" · " + short_hwid(S(p, "HardWareID")));
                    r.right = fix ? L"Fix below" : L"";
                    kids.push_back(std::move(r));
                }
                if (kids.empty()) continue;
                if (grp.members.size() == 1) {
                    mine.push_back(std::move(kids[0]));
                    continue;
                }
                const std::int64_t key = kFoldProblem - g++;
                const bool open = open_.count(key) || !filter_.empty();
                ToolRow head;
                head.key = key;
                head.group = true;
                head.chevron = true;
                head.open = open;
                head.title = grp.title;
                head.sub = grp.sub;
                head.right = std::to_wstring(grp.members.size());
                mine.push_back(std::move(head));
                if (open)
                    for (auto& k : kids) {
                        k.indent = 1;
                        k.sub = short_hwid(S(problems_[static_cast<size_t>(k.key - kProblem)], "HardWareID"));
                        mine.push_back(std::move(k));
                    }
            }
            if (!mine.empty()) {
                out.push_back(heading(-1, L"NEEDS A LOOK", std::to_wstring(problem_groups().size())));
                for (auto& m : mine) out.push_back(std::move(m));
            }
        }
        // the updates, by kind of device
        {
            std::map<std::string, std::vector<size_t>> by_kind;
            for (size_t i = 0; i < updates_.size(); ++i) by_kind[dr::driver_kind(S(updates_[i], "klass"))].push_back(i);
            std::int64_t h = 0;
            for (auto& [kind, list] : by_kind) {
                std::vector<ToolRow> mine;
                for (auto i : list) {
                    const Json& u = updates_[i];
                    auto [name, sub] = describe(u);
                    if (!matches(name + L" " + sub + L" " + WS(u, "title"))) continue;
                    mine.push_back(update_row(u, kUpdate + static_cast<std::int64_t>(i), name, sub));
                }
                if (mine.empty()) continue;
                std::string up = kind;
                std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                out.push_back(heading(-10 - h++, W(up), plural_w(static_cast<std::int64_t>(mine.size()), "update")));
                for (auto& m : mine) out.push_back(std::move(m));
            }
        }
        // hidden in Windows Update: folded, tick to offer again
        {
            std::vector<ToolRow> kids;
            for (size_t i = 0; i < hidden_.size(); ++i) {
                const Json& u = hidden_[i];
                auto [name, sub] = describe(u);
                if (!matches(name + L" " + sub)) continue;
                ToolRow r = update_row(u, kHidden + static_cast<std::int64_t>(i), name, sub);
                r.indent = 1;
                kids.push_back(std::move(r));
            }
            add_fold(out, kFoldHidden, L"Hidden updates (Windows Update doesn't offer these)", kids);
        }
        // what couldn't be checked (what was checked is said under the title)
        if (!errors_.empty()) {
            std::vector<ToolRow> kids;
            for (size_t i = 0; i < errors_.size(); ++i) {
                ToolRow r;
                r.key = kStep + 50 + static_cast<std::int64_t>(i);
                r.indent = 1;
                r.title = L"Couldn't check";
                r.sub = W(errors_[i].get<std::string>());
                kids.push_back(std::move(r));
            }
            add_fold(out, kFoldSteps, L"What couldn't be checked", kids, true);
        }
        return out;
    }

    std::pair<std::wstring, std::wstring> header() const override {
        const std::wstring checked = checked_line();
        if (updates_.empty()) {
            if (!errors_.empty()) return {L"Couldn't check for updates", L"Windows Update didn't give an answer. Try again in a moment."};
            if (!problems_.empty()) return {L"No driver updates", checked};
            return {L"Your drivers are up to date", checked};
        }
        return {L"Ready to update", L"Tick the ones you want, then install · " + checked};
    }
    std::pair<std::wstring, bool> action() const override {
        const size_t n = ticked_updates().size();
        if (!open_updates()) return {L"", false};   // (no button when there's nothing to install)
        return {n ? L"Install " + plural_w(static_cast<std::int64_t>(n), "driver") : L"Install", n > 0};
    }
    std::pair<std::wstring, std::wstring> empty() const override {
        if (filter_.empty() && view_ == "main")
            return {L"Nothing needs you", L"No driver updates, and every device works. All drivers lists what's installed."};
        return {L"Nothing to show", L"Nothing matches the filter."};
    }
    std::wstring footer() const override {
        if (!open_updates()) return updates_.empty() ? L"Nothing to install" : L"All done";
        return std::to_wstring(ticked_updates().size()) + L" of " + std::to_wstring(open_updates()) + L" ticked";
    }

    void toggle(std::int64_t key) override {
        if (key == kFoldHidden || key == kFoldSteps || (key <= kFoldKind && key > kFoldKind - 500) ||
            (key <= kFoldProblem && key > kFoldProblem - 100)) {   // a fold
            if (!open_.erase(key)) open_.insert(key);
            return;
        }
        if (const Json* u = find(key); u && !done_.count(key))
            if (!ticked_.erase(key)) ticked_.insert(key);
    }

    std::vector<std::pair<std::wstring, std::string>> presets() const override {
        if (view_ == "all" || (!open_updates() && hidden_.empty())) return {};   // (nothing to tick)
        return {{L"All updates", "all"}, {L"None", "none"}};
    }
    void preset(const std::string& key) override {
        ticked_.clear();
        if (key != "all") return;
        for (size_t i = 0; i < updates_.size(); ++i)
            if (!done_.count(kUpdate + static_cast<std::int64_t>(i))) ticked_.insert(kUpdate + static_cast<std::int64_t>(i));
    }
    std::string preset_now() const override {
        if (ticked_.empty()) return "none";
        return ticked_updates().size() == open_updates() && ticked_hidden().empty() ? "all" : "";
    }
    std::wstring preset_tip(const std::string& key) const override {
        if (key == "all") return L"Tick every driver update found";
        return ToolModel::preset_tip(key);
    }
    std::wstring start_tip() const override {
        return L"Look for newer drivers on Windows Update and at Intel, NVIDIA and AMD. Scanning only reads; nothing is installed until "
               L"you choose";
    }

    std::vector<Extra> extras() const override {
        std::vector<Extra> x;
        size_t hideable = 0;
        for (auto k : ticked_updates())
            if (const Json* u = find(k); u && (S(*u, "source").empty() || S(*u, "source") == "wu")) ++hideable;
        if (open_updates() || !hidden_.empty())
        x.push_back({"hide", hideable ? L"Hide (" + std::to_wstring(hideable) + L")" : L"Hide",
                     hideable ? L"Windows Update stops offering the ticked updates. Undo, or ticking them under Hidden updates, offers them again"
                              : L"Tick Windows Update's updates to hide them (the makers' own can't be hidden)",
                     hideable > 0});
        if (!ticked_hidden().empty())
            x.push_back({"unhide", L"Offer again (" + std::to_wstring(ticked_hidden().size()) + L")",
                         L"Windows Update offers the ticked hidden updates again", true});
        x.push_back({"restore", L"Open System Restore", L"Take the PC back to a restore point, if a driver causes trouble", true});
        return x;
    }

    std::optional<Choice> choice() const override {
        if (!action_.empty()) return std::nullopt;
        std::vector<std::wstring> names;
        for (auto k : ticked_updates())
            if (const Json* u = find(k)) names.push_back(describe(*u).first);
        bool makers = false;
        for (auto k : ticked_updates())
            if (const Json* u = find(k); u && !S(*u, "source").empty() && S(*u, "source") != "wu") makers = true;
        protection_ = dr::sys().protection_on();
        std::wstring body = join_lines(names) + L"\n\nThe screen may flicker, and a restart may be needed afterwards.";
        if (makers) body += L" The makers' own installers open afterwards and ask their own questions.";
        if (B(settings_, "driver_backup") || !settings_.contains("driver_backup"))
            body += L" The drivers being replaced are backed up first, so History can roll them back.";
        if (!protection_) body += L"\n\nSystem Protection (restore points) is off for the system drive.";
        return Choice{L"Install " + plural_w(static_cast<std::int64_t>(names.size()), "driver") + L"?", body, L"Install",
                      {protection_ ? L"Make a restore point first (recommended)" : L"Turn System Protection on and make a restore point first",
                       L"Install without a restore point"},
                      0};
    }
    void chose(int i) override {
        restore_ = i == 0;
        enable_ = i == 0 && !protection_;
    }
    std::optional<Confirm> confirm() const override {
        if (action_ != "hide") return std::nullopt;
        std::vector<std::wstring> names;
        for (auto k : ticked_updates())
            if (const Json* u = find(k); u && (S(*u, "source").empty() || S(*u, "source") == "wu")) names.push_back(describe(*u).first);
        return Confirm{L"Hide " + plural_w(static_cast<std::int64_t>(names.size()), "update") + L"?",
                       join_lines(names) + L"\n\nWindows Update won't offer them again, here or in Settings, until you offer them again "
                                           L"(Undo, or tick them under Hidden updates).",
                       L"Hide"};
    }

    Job job() const override {
        if (action_ == "restore") {
            return [](const Progress&) {
                wchar_t dir[MAX_PATH]{};
                GetSystemDirectoryW(dir, MAX_PATH);
                const std::wstring exe = std::wstring(dir) + L"\\rstrui.exe";
                auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
                if (r <= 32) throw std::runtime_error("Couldn't open System Restore (error " + std::to_string(r) + ").");
                return Json{{"stage", "restore"}};
            };
        }
        if (action_ == "hide" || action_ == "unhide") {
            const bool hide = action_ == "hide";
            std::vector<std::pair<std::int64_t, Json>> chosen;
            for (auto k : hide ? ticked_updates() : ticked_hidden())
                if (const Json* u = find(k)) chosen.emplace_back(k, *u);
            return [chosen, hide](const Progress& progress) {
                progress(hide ? L"Hiding them in Windows Update…" : L"Offering them again…", -1);
                Json list = Json::array(), keys = Json::array();
                for (auto& [k, u] : chosen) {
                    list.push_back(u);
                    keys.push_back(k);
                }
                Json r = dr::hide_updates(list, hide);
                return Json{{"stage", hide ? "hide" : "unhide"}, {"keys", keys}, {"result", r}};
            };
        }
        // install
        std::vector<std::pair<std::int64_t, Json>> chosen;
        for (auto k : ticked_updates())
            if (const Json* u = find(k)) chosen.emplace_back(k, *u);
        dr::InstallOptions opt;
        opt.restore_point = restore_;
        opt.enable_protection = enable_;
        opt.backup = !settings_.contains("driver_backup") || B(settings_, "driver_backup");
        const Json installed = installed_;
        return [chosen, opt, installed](const Progress& progress) {
            Json list = Json::array();
            std::map<std::string, std::wstring> names;
            for (auto& [k, u] : chosen) {
                list.push_back(u);
                names[S(u, "id")] = describe(u).first;
            }
            std::atomic<bool> never{false};
            auto rep = dr::install(
                list, installed, opt,
                [&](const std::string& id, const std::string& text, double frac) {
                    auto it = names.find(id);
                    progress(it == names.end() ? W(text) : it->second + L": " + W(text), frac);
                },
                &never, [](const std::string&) {});
            Json status = Json::object();
            for (auto& [k, u] : chosen)
                if (rep.row_status.contains(S(u, "id"))) status[std::to_string(k)] = rep.row_status[S(u, "id")];
            Json errors = Json::array();
            for (auto& e : rep.errors) errors.push_back(e);
            return Json{{"stage", "install"}, {"stopped_before", rep.stopped_before}, {"restore", rep.restore},
                        {"ok", rep.wu.ok}, {"failed", rep.wu.failed}, {"reboot", rep.wu.reboot}, {"opened", rep.opened},
                        {"errors", errors}, {"status", status}};
        };
    }

    ActResult finish(const Json& out) override {
        ActResult a;
        const std::string stage = S(out, "stage");
        if (stage == "restore") {
            a.status = L"System Restore is open.";
            return a;
        }
        if (stage == "hide" || stage == "unhide") {
            const Json& r = out["result"];
            const bool hide = stage == "hide";
            // move what changed between the lists
            std::set<std::string> changed;
            if (r.value("done", 0)) {
                for (auto& k : out["keys"])
                    if (const Json* u = find(k.get<std::int64_t>()); u && (S(*u, "source").empty() || S(*u, "source") == "wu"))
                        changed.insert(S(*u, "id"));
            }
            Json& from = hide ? updates_ : hidden_;
            Json& to = hide ? hidden_ : updates_;
            Json keep = Json::array();
            for (auto& u : from) {
                if (changed.count(S(u, "id"))) {
                    Json moved = u;
                    moved["hidden"] = hide;
                    to.push_back(moved);
                } else {
                    keep.push_back(u);
                }
            }
            from = keep;
            ticked_.clear();
            done_.clear();
            const auto n = static_cast<std::int64_t>(changed.size());
            a.status = hide ? L"Hid " + plural_w(n, "update") + L"." : L"Windows Update offers " + plural_w(n, "update") + L" again.";
            if (!S(r, "error").empty())
                a.warning = Confirm{L"Some couldn't be changed",
                                    S(r, "error") == "admin" ? L"That needs administrator rights (run Orbit as administrator)." : WS(r, "error"), L""};
            return a;
        }
        // install
        if (B(out, "stopped_before")) {
            a.status = L"Nothing was installed.";
            a.warning = Confirm{L"No restore point",
                                W(S(out, "restore")) + L"\n\nNothing was installed. To go ahead anyway, install again and choose "
                                                     L"\"Install without a restore point\".",
                                L""};
            return a;
        }
        for (auto& [k, st] : out["status"].items()) {
            const std::int64_t key = std::stoll(k);
            done_[key] = {st[0].get<std::string>(), W(st[1].get<std::string>())};
            ticked_.erase(key);
        }
        const int ok = out.value("ok", 0), failed = out.value("failed", 0), opened = out.value("opened", 0);
        std::wstring status = L"Finished: " + std::to_wstring(ok) + L" installed, " + std::to_wstring(failed) + L" failed.";
        if (opened) status += L" " + std::wstring(opened == 1 ? L"A maker's installer is" : L"The makers' installers are") +
                              L" open: follow it, then scan again.";
        if (B(out, "reboot")) status += L" Restart the PC to finish.";
        a.status = status;
        if (!out["errors"].empty()) {
            std::vector<std::wstring> lines;
            for (auto& e : out["errors"]) lines.push_back(W(e.get<std::string>()));
            a.warning = Confirm{L"Some drivers didn't install", join_lines(lines), L""};
        }
        return a;
    }

private:
    static constexpr std::int64_t kUpdate = 1, kHidden = 20000, kProblem = 40000, kStep = 60000, kDevice = 100000;
    static constexpr std::int64_t kFoldHidden = -100, kFoldSteps = -101, kFoldKind = -200, kFoldProblem = -1000;

    // Devices with a problem, those with the same cause together: the same problem code and the same
    // maker on the same bus, with no driver found for them (one found is shown on its own, with it).
    struct ProblemGroup {
        std::vector<size_t> members;
        std::wstring title, sub;
    };
    std::vector<ProblemGroup> problem_groups() const {
        std::vector<ProblemGroup> out;
        std::map<std::string, size_t> at;   // cause -> index in out
        for (size_t i = 0; i < problems_.size(); ++i) {
            const Json& p = problems_[i];
            const auto [bus, maker] = maker_of(S(p, "HardWareID"));
            const int code = p.value("Problem", 0);
            const std::string cause = std::to_string(code) + "|" + bus + "|" + maker;
            if (!S(p, "fix").empty() || maker.empty()) {
                out.push_back({{i}, {}, {}});
                continue;
            }
            auto it = at.find(cause);
            if (it == at.end()) {
                at[cause] = out.size();
                out.push_back({{i}, {}, {}});
            } else {
                out[it->second].members.push_back(i);
            }
        }
        for (auto& g : out) {
            if (g.members.size() < 2) continue;
            const Json& p = problems_[g.members[0]];
            const auto [bus, maker] = maker_of(S(p, "HardWareID"));
            const int code = p.value("Problem", 0);
            const auto n = std::to_wstring(g.members.size());
            if (maker == "Intel" && bus == "PCI" && code == 28) {
                g.title = L"Intel chipset devices without a driver";
                g.sub = n + L" devices · Usually all fixed at once by Intel's Chipset Device Software (from Intel or your PC's maker)";
            } else {
                g.title = W(maker) + L" devices: " + WS(p, "ProblemText");
                g.sub = n + L" devices with the same problem" +
                        (code == 28 ? L" · Windows Update has no driver for them; " + W(maker) + L"'s support site may" : L"");
            }
        }
        return out;
    }
    // "Checked Windows Update, Intel, NVIDIA and AMD"
    std::wstring checked_line() const {
        static const std::pair<const char*, const wchar_t*> order[] = {{"wu", L"Windows Update"}, {"intel", L"Intel"}, {"nvidia", L"NVIDIA"}, {"amd", L"AMD"}};
        std::vector<std::wstring> names;
        for (auto& [key, name] : order)
            if (steps_.contains(key)) names.push_back(name);
        if (names.empty()) return L"Checked this PC's devices";
        std::wstring line = L"Checked ";
        for (size_t i = 0; i < names.size(); ++i) line += (i == 0 ? L"" : i + 1 == names.size() ? L" and " : L", ") + names[i];
        return line;
    }
    // Every driver on this PC, folded by kind (the All drivers tab).
    void all_drivers(std::vector<ToolRow>& out) const {
        std::map<std::string, std::vector<size_t>> by_kind;
        for (size_t i = 0; i < installed_.size(); ++i) by_kind[kind_of(S(installed_[i], "DeviceClass"))].push_back(i);
        std::int64_t g = 0;
        for (auto& [kind, list] : by_kind) {
            std::vector<ToolRow> kids;
            for (auto i : list) {
                const Json& d = installed_[i];
                const std::wstring name = device_name(d);
                const std::wstring sub = WS(d, "DriverProviderName") + (S(d, "DriverDate").empty() ? L"" : L" · " + short_date(S(d, "DriverDate"))) +
                                         (S(d, "InfName").empty() ? L"" : L" · " + WS(d, "InfName"));
                if (!matches(name + L" " + sub + L" " + WS(d, "DeviceName") + L" " + W(kind))) continue;
                ToolRow r;
                r.key = kDevice + static_cast<std::int64_t>(i);
                r.indent = 1;
                r.title = name;
                r.sub = sub;
                r.right = S(d, "DriverVersion").empty() ? L"no driver" : WS(d, "DriverVersion");
                kids.push_back(std::move(r));
            }
            add_fold(out, kFoldKind - g++, W(kind), kids);
        }
    }

    const Json* find(std::int64_t key) const {
        if (key >= kUpdate && key < kHidden) {
            const auto i = static_cast<size_t>(key - kUpdate);
            return i < updates_.size() ? &updates_[i] : nullptr;
        }
        if (key >= kHidden && key < kProblem) {
            const auto i = static_cast<size_t>(key - kHidden);
            return i < hidden_.size() ? &hidden_[i] : nullptr;
        }
        return nullptr;
    }
    std::vector<std::int64_t> ticked_updates() const {
        std::vector<std::int64_t> v;
        for (auto k : ticked_)
            if (k >= kUpdate && k < kHidden && find(k)) v.push_back(k);
        return v;
    }
    std::vector<std::int64_t> ticked_hidden() const {
        std::vector<std::int64_t> v;
        for (auto k : ticked_)
            if (k >= kHidden && k < kProblem && find(k)) v.push_back(k);
        return v;
    }
    size_t open_updates() const {
        size_t n = 0;
        for (size_t i = 0; i < updates_.size(); ++i)
            if (!done_.count(kUpdate + static_cast<std::int64_t>(i))) ++n;
        return n;
    }
    ToolRow update_row(const Json& u, std::int64_t key, const std::wstring& name, const std::wstring& sub) const {
        ToolRow r;
        r.key = key;
        r.title = name;
        auto d = done_.find(key);
        r.tick = d != done_.end() ? -1 : ticked_.count(key) ? 1 : 0;
        r.sub = sub;
        r.right = d != done_.end() ? d->second.second : !S(u, "date").empty() ? short_date(S(u, "date")) : WS(u, "size");
        const Json v = u.value("vendor", Json::object());
        const std::string page = !S(v, "details").empty() ? S(v, "details") : S(v, "page");
        if (!page.empty()) r.path = W(page);
        return r;
    }
    void add_fold(std::vector<ToolRow>& out, std::int64_t key, const std::wstring& title, std::vector<ToolRow>& kids,
                  bool start_open = false) const {
        if (kids.empty()) return;
        const bool open = open_.count(key) ? !start_open : start_open;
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

    Json& settings_;
    Json installed_ = Json::array(), updates_ = Json::array(), hidden_ = Json::array(), problems_ = Json::array(),
         errors_ = Json::array(), steps_ = Json::object();
    std::set<std::int64_t> ticked_, open_;
    std::string view_ = "main";   // the tab: "main" (updates & problems) or "all" (every driver)
    std::map<std::int64_t, std::pair<std::string, std::wstring>> done_;   // key -> (ok|failed, what happened)
    mutable bool protection_ = true;
    bool restore_ = true, enable_ = false;
};

}  // namespace

std::unique_ptr<ToolModel> make_drivers(Json& settings) { return std::make_unique<Drivers>(settings); }

}  // namespace orbit::app
