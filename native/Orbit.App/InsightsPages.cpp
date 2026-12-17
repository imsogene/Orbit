// The Insights section (Crashes, Boot, Privacy, Health) as models for the results list. They only read
// what Windows records (Orbit.Core's insights and dumps); each finding opens to say why and what to do.
#include "pch.h"
#include "ToolPages.h"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>
#include <map>
#include <set>

#include "orbit/dumps.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/insights.h"
#include "orbit/winutil.h"

namespace orbit::app {
namespace {

using ::orbit::fs::utf8;
using ::orbit::fs::wide;
namespace in = ::orbit::insights;

std::wstring W(const std::string& s) { return wide(s); }
std::string S(const Json& v, const char* key) { return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string(); }
std::wstring WS(const Json& v, const char* key) { return W(S(v, key)); }
bool B(const Json& v, const char* key) { return v.contains(key) && v[key].is_boolean() && v[key].get<bool>(); }
double D(const Json& v, const char* key) { return v.contains(key) && v[key].is_number() ? v[key].get<double>() : 0; }
long long L(const Json& v, const char* key) { return v.contains(key) && v[key].is_number() ? v[key].get<long long>() : 0; }

ToolRow heading(std::int64_t key, const std::wstring& title, const std::wstring& right = L"") {
    ToolRow r;
    r.key = key;
    r.heading = true;
    r.title = title;
    r.right = right;
    return r;
}

ToolRow line(std::int64_t key, const std::wstring& title, const std::wstring& sub = L"", const std::wstring& right = L"", int indent = 0) {
    ToolRow r;
    r.key = key;
    r.title = title;
    r.sub = sub;
    r.right = right;
    r.indent = indent;
    return r;
}

std::wstring secs(double s) { return std::format(L"{:.1f} s", s); }
std::wstring crashes_w(long long n) { return W(commas(n)) + (n == 1 ? L" program crash" : L" program crashes"); }

Job open_uri(const std::wstring& uri, const std::string& stage) {
    return [uri, stage](const Progress&) {
        ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return Json{{"stage", stage}};
    };
}

// A list of findings that open to say more (the shape the four pages share).
class InsightModel : public ToolModel {
public:
    std::pair<std::wstring, std::wstring> empty() const override { return {L"Nothing to show", L"Nothing matches the filter."}; }
    std::wstring footer() const override { return L"Read-only: nothing on the PC is changed"; }
    void toggle(std::int64_t key) override {
        if (!open_.erase(key)) open_.insert(key);
    }
    void clear() override { open_.clear(); }

protected:
    // A finding: a row with a chevron; opened, its details underneath.
    void finding(std::vector<ToolRow>& out, std::int64_t key, const std::wstring& title, const std::wstring& sub, const std::wstring& right,
                 const std::vector<std::pair<std::wstring, std::wstring>>& details, const std::wstring& path = L"") const {
        if (!matches(title + L" " + sub)) return;
        ToolRow r = line(key, title, sub, right);
        r.group = !details.empty();
        r.chevron = !details.empty();
        r.open = open_.count(key) != 0;
        r.path = path;
        out.push_back(std::move(r));
        if (!open_.count(key)) return;
        std::int64_t k = 10'000'000 + key * 16;   // (apart from every finding's own key)
        for (auto& [t, s] : details) out.push_back(line(++k, t, s, L"", 1));
    }
    std::set<std::int64_t> open_;
};

// ============================================================================================================
// Crashes: blue screens (with the driver each stopped in, from its dump), unexpected restarts, hardware
// errors and program crashes, each explained, with a verdict and Windows' own stability index by week.

class Crashes final : public InsightModel {
public:
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress& progress) {
            Json r = in::scan_crashes(90, [&](const std::string& s) { progress(W(s) + L"…", -1); });
            progress(L"Reading Windows' stability index…", -1);
            r["index"] = in::stability_index();
            progress(L"Reading the blue screens' dump files…", -1);
            r["dumps"] = dumps::read_all();
            return r;
        };
    }
    void set_result(Json result) override {
        r_ = std::move(result);
        open_.clear();
    }
    std::wstring scan_status() const override { return W(S(r_["summary"], "verdict")) + L"."; }
    std::vector<std::pair<std::string, Json>> dash(bool failed) const override {
        if (failed || !r_.contains("summary")) return {};
        return {{"crashes", Json{{"score", r_["summary"].value("score", 100)}, {"verdict", S(r_["summary"], "verdict")}, {"err", false}}}};
    }

    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        const Json& found = r_.value("found", Json::array());
        const Json& dumps_list = r_.contains("dumps") ? r_["dumps"].value("dumps", Json::array()) : Json::array();
        const bool dumps_locked = r_.contains("dumps") && B(r_["dumps"], "needs_admin");
        if (!found.empty()) out.push_back(heading(-1, L"WHAT HAPPENED, LAST 90 DAYS", std::to_wstring(found.size())));
        for (size_t i = 0; i < found.size(); ++i) {
            const Json& f = found[i];
            const std::string kind = S(f, "kind");
            std::wstring sub = W(in::ago(D(f, "when")));
            if (L(f, "count") > 1) sub += L" · " + std::to_wstring(L(f, "count")) + (kind == "pattern" ? L" events" : L" times");
            std::vector<std::pair<std::wstring, std::wstring>> details = {{L"Why", WS(f, "why")}, {L"What to do", WS(f, "advice")}};
            std::wstring path;
            if (kind == "bsod") {
                Json d = dumps::match(dumps_list, L(f, "code"), D(f, "when"), S(f, "dump"));
                if (d.is_object() && d["driver"].is_object()) {
                    const Json& dr = d["driver"];
                    std::wstring who = WS(dr, "name");
                    if (!S(dr, "company").empty()) who += L" (" + WS(dr, "company") + (S(dr, "version").empty() ? L"" : L", " + WS(dr, "version")) + L")";
                    sub += L" · stopped in " + WS(dr, "name");
                    details.insert(details.begin(), {L"It stopped in " + who, L"Found in " + WS(d, "path") + L". Update or roll back this driver first."});
                } else if (d.is_object()) {
                    details.push_back({L"Its dump", WS(d, "path") + L" · " + W(fmt_disk(L(d, "size"))) +
                                                        (S(d, "kind") == "small" ? L"" : L" (a full dump doesn't list the drivers at known places)")});
                } else if (dumps_locked) {
                    details.push_back({L"Which driver?", L"Run Orbit as administrator to read the blue screen's dump file and name the driver."});
                } else if (!S(f, "dump").empty()) {
                    details.push_back({L"Its dump", WS(f, "dump") + L" (no longer there)"});
                }
                path = S(f, "dump").empty() ? L"" : WS(f, "dump");
            }
            if ((kind == "app" || kind == "hang") && !S(f, "module").empty()) details.push_back({L"Where it failed", WS(f, "module")});
            if ((kind == "app" || kind == "hang") && !S(f, "path").empty()) path = WS(f, "path");
            const std::string sev = S(f, "severity");
            finding(out, 1 + static_cast<std::int64_t>(i), WS(f, "title"), sub, sev == "high" ? L"Serious" : sev == "medium" ? L"Worth a look" : L"Minor",
                    details, path);
        }
        // Windows' stability index, by week
        const Json t = in::timeline(r_.value("daily", Json::object()), r_.value("index", Json::object()), 91);
        std::vector<ToolRow> weeks;
        for (size_t w = 0; w + 7 <= t.size(); w += 7) {
            double lowest = 11;
            long long bsod = 0, restart = 0, whea = 0, apps = 0;
            for (size_t d = w; d < w + 7; ++d) {
                if (t[d]["index"].is_number()) lowest = std::min(lowest, t[d]["index"].get<double>());
                bsod += L(t[d], "bsod");
                restart += L(t[d], "restart");
                whea += L(t[d], "whea");
                apps += L(t[d], "app") + L(t[d], "hang");
            }
            std::vector<std::wstring> bits;
            if (bsod) bits.push_back(W(plural(bsod, "blue screen")));
            if (restart) bits.push_back(W(plural(restart, "unexpected restart")));
            if (whea) bits.push_back(W(plural(whea, "hardware error")));
            if (apps) bits.push_back(crashes_w(apps));
            std::wstring sub;
            for (auto& b : bits) sub += (sub.empty() ? L"" : L" · ") + b;
            weeks.push_back(line(100000 + static_cast<std::int64_t>(w), L"Week of " + W(S(t[w], "date")), sub.empty() ? L"Nothing recorded" : sub,
                                 lowest <= 10 ? std::format(L"index {:.1f}", lowest) : L"", 1));
        }
        std::reverse(weeks.begin(), weeks.end());   // newest first
        ToolRow g = line(-50, L"Stability by week", L"Windows' own stability index (Reliability Monitor, 10 is best) and what happened",
                         std::to_wstring(weeks.size()) + L" weeks");
        g.group = g.chevron = true;
        g.open = open_.count(-50) != 0;
        out.push_back(g);
        if (g.open)
            for (auto& w : weeks) out.push_back(std::move(w));
        return out;
    }
    void toggle(std::int64_t key) override { InsightModel::toggle(key); }
    std::pair<std::wstring, std::wstring> header() const override {
        const Json& s = r_.value("summary", Json::object());
        std::wstring sub = L"Stability score " + std::to_wstring(L(s, "score")) + L"/100 for the last 30 days";
        std::vector<std::wstring> bits;
        if (L(s, "bsod")) bits.push_back(W(plural(L(s, "bsod"), "blue screen")));
        if (L(s, "restarts")) bits.push_back(W(plural(L(s, "restarts"), "unexpected restart")));
        if (L(s, "whea")) bits.push_back(W(plural(L(s, "whea"), "hardware error")));
        if (L(s, "apps")) bits.push_back(crashes_w(L(s, "apps")));
        for (auto& b : bits) sub += L" · " + b;
        return {WS(s, "verdict"), sub};
    }
    std::pair<std::wstring, bool> action() const override { return {L"Reliability Monitor", true}; }
    std::optional<Confirm> confirm() const override { return std::nullopt; }
    Job job() const override { return open_uri(L"perfmon.exe", "rel"); }
    ActResult finish(const Json&) override { return {L"Reliability Monitor is open.", std::nullopt, false, L""}; }
    std::wstring start_tip() const override { return L"Read Windows' own records of crashes. Nothing is changed"; }

private:
    Json r_ = Json::object();
};

// ============================================================================================================
// Boot: how long the last boots took and what slowed them (Windows lets only administrators read it).

class Boot final : public InsightModel {
public:
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress& progress) {
            try {
                return in::scan_boot(12, [&](const std::string& s) { progress(W(s) + L"…", -1); });
            } catch (const in::NeedsAdmin& e) {
                return Json{{"needs_admin", e.what()}};
            }
        };
    }
    void set_result(Json result) override {
        r_ = std::move(result);
        open_.clear();
    }
    std::wstring scan_status() const override {
        if (r_.contains("needs_admin")) return L"Windows only lets administrators read its boot timings.";
        return L"Read " + W(plural(static_cast<std::int64_t>(r_.value("boots", Json::array()).size()), "boot")) + L".";
    }
    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        if (r_.contains("needs_admin")) {
            out.push_back(line(1, L"Run Orbit as administrator to read your boots",
                               L"Windows keeps each boot's timings in a log only administrators may read. Nothing else is needed."));
            return out;
        }
        const Json& boots = r_.value("boots", Json::array());
        if (!boots.empty()) out.push_back(heading(-1, L"RECENT BOOTS", std::to_wstring(boots.size())));
        for (size_t i = 0; i < boots.size(); ++i) {
            const Json& b = boots[i];
            if (!matches(W(in::ago(D(b, "when"))))) continue;
            out.push_back(line(1 + static_cast<std::int64_t>(i), W(in::ago(D(b, "when"))),
                               L"Windows ready in " + secs(D(b, "main_s")) + L", then " + secs(D(b, "post_s")) + L" until the desktop settled" +
                                   (B(b, "degraded") ? L" · slower than usual" : L""),
                               secs(D(b, "total_s"))));
        }
        const Json& slow = r_.value("slow", Json::array());
        if (!slow.empty()) out.push_back(heading(-2, L"WHAT SLOWED THEM", std::to_wstring(slow.size())));
        for (size_t i = 0; i < slow.size() && i < 40; ++i) {
            const Json& g = slow[i];
            static const std::map<std::string, const wchar_t*> kinds = {{"app", L"Program"}, {"driver", L"Driver"}, {"service", L"Service"},
                                                                        {"cache", L"Cache"}, {"core", L"Windows"}, {"optimization", L"Optimization"},
                                                                        {"device", L"Device"}};
            const auto it = kinds.find(S(g, "kind"));
            finding(out, 1000 + static_cast<std::int64_t>(i), WS(g, "name"),
                    std::wstring(it == kinds.end() ? L"" : it->second) + L" · in " + W(plural(L(g, "boots"), "boot")) + L" · up to " + secs(D(g, "max_s")),
                    L"+" + secs(D(g, "avg_s")),
                    {{L"What to do", S(g, "kind") == "app" || S(g, "kind") == "service"
                                         ? L"If you don't need it at sign-in, turn it off or delay it on the Startup page."
                                         : S(g, "kind") == "driver" || S(g, "kind") == "device"
                                               ? L"Look for a newer driver on the Drivers page."
                                               : L"Windows' own work; it usually settles after updates."},
                     {L"File", WS(g, "file")}});
        }
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        if (r_.contains("needs_admin")) return {L"What slows my startup?", L"Needs administrator rights"};
        const Json s = in::boot_summary(r_.value("boots", Json::array()));
        if (s["last"].is_null()) return {L"What slows my startup?", L"Windows hasn't recorded any boots yet"};
        const double trend = D(s, "trend");
        return {L"Last boot " + secs(D(s, "last")),
                L"Average " + secs(D(s, "avg")) + L" · best " + secs(D(s, "best")) +
                    (std::fabs(trend) >= 1 ? (trend > 0 ? L" · getting slower by " : L" · getting faster by ") + secs(std::fabs(trend)) : L"")};
    }
    std::pair<std::wstring, bool> action() const override { return {L"Startup apps", true}; }
    std::optional<Confirm> confirm() const override { return std::nullopt; }
    Job job() const override { return open_uri(L"ms-settings:startupapps", "startup"); }
    ActResult finish(const Json&) override { return {L"Windows' Startup apps settings are open.", std::nullopt, false, L""}; }
    std::wstring start_tip() const override { return L"Read Windows' own timings of your last boots. Nothing is changed"; }

private:
    Json r_ = Json::object();
};

// ============================================================================================================
// Privacy: which apps used the camera, microphone, location and screen capture, and when; a live alert
// while Orbit is open.

class Privacy final : public InsightModel {
public:
    Privacy(Json& settings, std::function<void()> save, std::function<void(bool)> alert)
        : settings_(settings), save_(std::move(save)), alert_(std::move(alert)) {}
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress& progress) {
            return Json{{"uses", in::scan_privacy([&](const std::string& s) { progress(W(s) + L"…", -1); })}};
        };
    }
    void set_result(Json result) override { uses_ = result.value("uses", Json::array()); }
    std::wstring scan_status() const override { return W(plural(static_cast<std::int64_t>(uses_.size()), "app use")) + L" recorded."; }
    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        std::int64_t h = 0;
        for (const char* cap : {"webcam", "microphone", "location", "graphicsCaptureProgrammatic"}) {
            std::vector<ToolRow> mine;
            std::wstring label;
            for (size_t i = 0; i < uses_.size(); ++i) {
                const Json& u = uses_[i];
                if (S(u, "cap") != cap) continue;
                label = WS(u, "cap_label");
                const bool live = B(u, "live");
                std::wstring sub = live ? L"In use now, for " + W(in::duration_text(D(u, "start"), 0))
                                        : W(in::ago(D(u, "start"))) + L", for " + W(in::duration_text(D(u, "start"), D(u, "stop")));
                if (L(u, "times") > 1) sub += L" · " + std::to_wstring(L(u, "times")) + L" places recorded";
                if (!S(u, "path").empty()) sub += L" · " + WS(u, "path");
                if (!matches(WS(u, "app") + L" " + sub)) continue;
                ToolRow r = line(1 + static_cast<std::int64_t>(i), WS(u, "app"), sub, B(u, "allowed") ? (live ? L"Live" : L"Allowed") : L"Blocked");
                if (!S(u, "path").empty()) r.path = WS(u, "path");
                mine.push_back(std::move(r));
            }
            if (mine.empty()) continue;
            out.push_back(heading(-1 - h++, label, std::to_wstring(mine.size())));
            for (auto& m : mine) out.push_back(std::move(m));
        }
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        size_t live = 0;
        std::set<std::string> apps;
        for (auto& u : uses_) {
            live += B(u, "live");
            apps.insert(S(u, "app"));
        }
        return {live ? W(plural(static_cast<std::int64_t>(live), "app")) + L" using a device now" : L"Who used my camera?",
                W(plural(static_cast<std::int64_t>(apps.size()), "app")) + L" recorded by Windows · live alert " + (alert_on() ? L"on" : L"off")};
    }
    std::pair<std::wstring, bool> action() const override { return {L"Privacy settings", true}; }
    std::optional<Confirm> confirm() const override { return std::nullopt; }
    std::vector<Extra> extras() const override {
        return {{"alert", alert_on() ? L"Live alert: on" : L"Live alert: off",
                 L"While Orbit is open, a notice the moment an app starts using the camera or microphone (shown from Orbit's tray icon)", true}};
    }
    Job job() const override {
        if (action_ == "alert") return [](const Progress&) { return Json{{"stage", "alert"}}; };
        return open_uri(L"ms-settings:privacy", "settings");
    }
    ActResult finish(const Json& out) override {
        if (S(out, "stage") == "alert") {
            const bool on = !alert_on();
            settings_["privacy_alert"] = on;
            if (save_) save_();
            if (alert_) alert_(on);
            return {on ? L"Live alert on: you'll get a notice when an app starts using the camera or microphone." : L"Live alert off.",
                    std::nullopt, false, L""};
        }
        return {L"Windows' privacy settings are open.", std::nullopt, false, L""};
    }
    std::wstring start_tip() const override { return L"Read which apps Windows saw using your camera, microphone and location. Nothing is changed"; }

private:
    bool alert_on() const { return B(settings_, "privacy_alert"); }
    Json& settings_;
    std::function<void()> save_;
    std::function<void(bool)> alert_;
    Json uses_ = Json::array();
};

// ============================================================================================================
// Health: each drive's health, wear, temperature and hours, and the battery's capacity.

class Health final : public InsightModel {
public:
    Scanner scanner() const override {
        return [](const std::atomic<bool>&, const Progress& progress) {
            return in::scan_health([&](const std::string& s) { progress(W(s) + L"…", -1); });
        };
    }
    void set_result(Json result) override { r_ = std::move(result); }
    std::wstring scan_status() const override { return L"Read " + W(plural(static_cast<std::int64_t>(r_.value("disks", Json::array()).size()), "drive")) + L"."; }
    std::vector<ToolRow> rows() const override {
        std::vector<ToolRow> out;
        const Json& disks = r_.value("disks", Json::array());
        if (!disks.empty()) out.push_back(heading(-1, L"DRIVES", std::to_wstring(disks.size())));
        for (size_t i = 0; i < disks.size(); ++i) {
            const Json& d = disks[i];
            std::wstring sub = WS(d, "media") + L" · " + WS(d, "bus") + L" · " + W(fmt_disk(L(d, "size")));
            if (d["wear"].is_number()) sub += L" · " + std::to_wstring(L(d, "wear")) + L"% worn";
            if (d["temp"].is_number() && L(d, "temp")) sub += L" · " + std::to_wstring(L(d, "temp")) + L" °C";
            if (d["hours"].is_number()) sub += L" · " + W(commas(L(d, "hours"))) + L" hours on";
            if (D(d, "life_hours") > 0) sub += L" · about " + std::to_wstring(static_cast<long long>(D(d, "life_hours") / 8760)) + L" years left at this pace";
            if (B(d, "denied")) sub += L" · wear and temperature need administrator rights";
            if (L(d, "rerr") || L(d, "werr")) sub += L" · " + std::to_wstring(L(d, "rerr") + L(d, "werr")) + L" uncorrected errors";
            const std::string h = S(d, "health");
            if (!matches(WS(d, "name") + L" " + sub)) continue;
            out.push_back(line(1 + static_cast<std::int64_t>(i), WS(d, "name"), sub, h == "Healthy" ? L"Healthy" : W(h)));
        }
        out.push_back(heading(-2, L"BATTERY"));
        const Json& b = r_.contains("battery") ? r_["battery"] : Json();
        if (b.is_object())
            out.push_back(line(100, WS(b, "name"),
                               W(commas(L(b, "full"))) + L" of " + W(commas(L(b, "design"))) + L" mWh when full" +
                                   (b["cycles"].is_number() ? L" · " + W(commas(L(b, "cycles"))) + L" charge cycles" : L""),
                               std::format(L"{:.0f}% worn", D(b, "wear_pct"))));
        else
            out.push_back(line(100, L"No battery", L"This PC runs from the mains"));
        return out;
    }
    std::pair<std::wstring, std::wstring> header() const override {
        size_t bad = 0;
        for (auto& d : r_.value("disks", Json::array())) bad += S(d, "health") != "Healthy";
        return {bad ? W(plural(static_cast<std::int64_t>(bad), "drive")) + L" need a look" : L"Your drives are healthy",
                B(r_, "admin_needed") ? L"Run Orbit as administrator to read wear and temperatures" : L"Health, wear and temperature from each drive"};
    }
    std::pair<std::wstring, bool> action() const override { return {L"Check again", true}; }
    std::optional<Confirm> confirm() const override { return std::nullopt; }
    Job job() const override {
        return [](const Progress& progress) {
            Json r = in::scan_health([&](const std::string& s) { progress(W(s) + L"…", -1); });
            r["stage"] = "again";
            return r;
        };
    }
    ActResult finish(const Json& out) override {
        r_ = out;
        return {scan_status(), std::nullopt, false, L""};
    }
    std::wstring start_tip() const override { return L"Ask each drive and the battery how they're doing. Nothing is changed"; }

private:
    Json r_ = Json::object();
};

}  // namespace

std::unique_ptr<ToolModel> make_crashes() { return std::make_unique<Crashes>(); }
std::unique_ptr<ToolModel> make_boot() { return std::make_unique<Boot>(); }
std::unique_ptr<ToolModel> make_privacy(Json& settings, std::function<void()> save_settings, std::function<void(bool)> set_alert) {
    return std::make_unique<Privacy>(settings, std::move(save_settings), std::move(set_alert));
}
std::unique_ptr<ToolModel> make_health() { return std::make_unique<Health>(); }

}  // namespace orbit::app
