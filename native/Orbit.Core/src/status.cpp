// Ports of driver_updater.py's health_score / health_word, StatusPage._health, App._compute_health,
// App.dash_record / _dash_hist_push and AlertWatcher (see orbit/status.h). Python's rules are kept
// line for line; the readings are passed in instead of read here.
#include "orbit/status.h"

#include <algorithm>
#include <cmath>
#include <format>

#include "orbit/app_info.h"
#include "orbit/format.h"

#include <windows.h>

#include <fstream>
#include <iterator>

namespace orbit::status {
namespace {

double num(const Json& v, double dflt = 0) {
    if (v.is_number_unsigned()) return static_cast<double>(v.get<std::uint64_t>());
    if (v.is_number_integer()) return static_cast<double>(v.get<std::int64_t>());
    if (v.is_number_float()) return v.get<double>();
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    return dflt;
}

const Json& field(const Json& obj, const char* k) {
    static const Json none;
    if (!obj.is_object()) return none;
    auto it = obj.find(k);
    return it == obj.end() ? none : *it;
}

bool truthy(const Json& v) {
    if (v.is_null()) return false;
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return num(v) != 0;
    if (v.is_string()) return !v.get<std::string>().empty();
    return !v.empty();
}

// str() of a number the way Python prints it (an int as "90", a float as "90.0")
std::string pystr(const Json& v) {
    if (v.is_number_integer() || v.is_number_unsigned()) return v.dump();
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (d == std::trunc(d) && std::fabs(d) < 1e16) return std::format("{:.1f}", d);
        return std::format("{}", d);
    }
    return v.is_string() ? v.get<std::string>() : v.dump();
}

std::string s_if(std::int64_t n) { return n != 1 ? "s" : ""; }

}  // namespace

// ------------------------------------------------------------------ health_score
Health health_score(const Json& res, const Json& drives, int alerts, double now) {
    Health h;
    if (!res.is_object() || res.empty()) return h;
    auto take = [&](double pts, std::string why, std::string page) {
        if (pts > 0) h.lost.push_back({static_cast<int>(std::nearbyint(pts)), std::move(why), std::move(page)});
    };
    auto upd = [&](std::initializer_list<const char*> keys) {
        std::int64_t n = 0;
        for (const char* k : keys)
            if (res.contains(k)) n += static_cast<std::int64_t>(num(field(res[k], "updates")));
        return n;
    };
    std::int64_t n = upd({"drivers"});
    take(static_cast<double>(std::min<std::int64_t>(25, 6 * n)), std::format("{} driver update{} waiting", n, s_if(n)), "drivers");
    n = upd({"pkg:Programs"});
    take(static_cast<double>(std::min<std::int64_t>(15, 2 * n)), std::format("{} program update{} waiting", n, s_if(n)), "programs");
    n = upd({"pkg:Python", "pkg:.NET", "pkg:VC++"});
    take(static_cast<double>(std::min<std::int64_t>(10, 2 * n)), std::format("{} runtime update{} waiting", n, s_if(n)), "runtimes");
    std::int64_t failed = 0;
    for (const auto& [k, r] : res.items())
        if (truthy(field(r, "err"))) ++failed;
    take(static_cast<double>(5 * failed), std::format("{} check{} failed", failed, s_if(failed)), "dashboard");
    const Json& st = field(res, "startup");
    n = static_cast<std::int64_t>(num(field(st, "unverified")));
    take(static_cast<double>(std::min<std::int64_t>(10, 3 * n)), std::format("{} startup app{} not verified", n, s_if(n)), "startup");
    if (num(field(st, "enabled")) > 15) take(5, std::format("{} apps start with Windows", pystr(field(st, "enabled"))), "startup");
    const double b = num(field(field(res, "cleaner"), "bytes"));
    take(b >= static_cast<double>(5LL << 30) ? 10 : b >= static_cast<double>(1LL << 30) ? 5 : 0, fmt_bytes(b) + " of clutter", "cleaner");
    std::int64_t nfull = 0, pts = 0;
    if (drives.is_array())
        for (const Json& d : drives) {
            const double pct = num(field(d, "pct"));
            if (pct >= 90 && !truthy(field(d, "removable"))) {
                ++nfull;
                pts += pct >= 95 ? 12 : 8;
            }
        }
    take(static_cast<double>(std::min<std::int64_t>(25, pts)), std::format("{} drive{} almost full", nfull, s_if(nfull)), "cleaner");
    take(static_cast<double>(std::min(15, 5 * alerts)), std::format("{} live alert{}", alerts, s_if(alerts)), "monitor");
    double last = 0;
    bool any = false;
    for (const auto& [k, r] : res.items()) {
        const double at = num(field(r, "at"));
        last = any ? std::max(last, at) : at;
        any = true;
    }
    const double days = (now - last) / 86400;
    take(days > 14 ? 10 : days > 7 ? 5 : 0, std::format("Last check {} days ago", static_cast<std::int64_t>(std::trunc(days))), "dashboard");
    std::stable_sort(h.lost.begin(), h.lost.end(), [](const Lost& a, const Lost& b) { return a.points > b.points; });
    int total = 0;
    for (const Lost& l : h.lost) total += l.points;
    h.score = std::max(0, 100 - total);
    return h;
}

std::string health_word(std::optional<int> score) {
    if (!score) return "Not checked";
    return *score >= 90 ? "Excellent" : *score >= 75 ? "Good" : *score >= 55 ? "Fair" : "Needs care";
}

// ------------------------------------------------------------------ StatusPage._health
std::pair<int, std::string> live_health(const LiveReadings& r) {
    double score = 100.0;
    const double cpu = r.cpu_avg;
    score -= cpu > 85 ? 15 : cpu > 60 ? 6 : 0;
    const double mp = r.mem_pct.value_or(0);
    score -= mp > 90 ? 20 : mp > 80 ? 10 : mp > 70 ? 4 : 0;
    if (r.drive_pct) {
        const double dp = *r.drive_pct;
        score -= dp > 95 ? 25 : dp > 90 ? 15 : dp > 80 ? 6 : 0;
    }
    if (r.cpu_temp) score -= *r.cpu_temp > 90 ? 15 : *r.cpu_temp > 80 ? 6 : 0;
    if (r.gpu_temp) score -= *r.gpu_temp > 85 ? 10 : 0;
    const int s = static_cast<int>(std::max(0.0, std::min(100.0, std::nearbyint(score))));
    return {s, s >= 90 ? "Excellent" : s >= 75 ? "Good" : s >= 55 ? "Fair" : "Poor"};
}

// ------------------------------------------------------------------ App._compute_health
Json section_health(const Json& res, const Json& drives, const std::string& system_letter, double now) {
    Json out = Json::object();
    auto fresh = [&](const char* key, double days) -> const Json* {
        const Json& r = field(res, key);
        if (r.is_object() && now - num(field(r, "at")) < days * 86400 && !truthy(field(r, "err"))) return &r;
        return nullptr;
    };
    auto entry = [](double h, std::string line) { return Json{{"h", h}, {"line", std::move(line)}}; };
    // Clean: the system drive's free space, and the junk last found
    const Json* sys = nullptr;
    if (drives.is_array())
        for (const Json& d : drives)
            if (field(d, "letter").is_string() && field(d, "letter").get<std::string>() == system_letter) sys = &d;
    if (sys && num(field(*sys, "total")) > 0) {
        const double free_b = num(field(*sys, "free")), total = num(field(*sys, "total"));
        double h = std::min(1.0, (free_b / total) / 0.25);
        std::string line = fmt_disk(static_cast<std::int64_t>(free_b)) + " free on the system drive";
        const Json* cl = fresh("cleaner", 30);
        const double junk = cl ? num(field(*cl, "bytes")) : 0;
        if (junk != 0) {
            h = std::min(h, 1.0 - std::min(0.6, junk / (12.0 * 1024 * 1024 * 1024)));
            line += " · " + fmt_disk(static_cast<std::int64_t>(junk)) + " of junk found";
        }
        out["Clean"] = entry(std::max(0.0, h), line);
    }
    // Apps: updates waiting
    std::int64_t n = 0;
    bool any = false;
    for (const char* k : {"pkg:Programs", "pkg:Python", "pkg:Node.js", "pkg:.NET", "pkg:VC++"})
        if (const Json* u = fresh(k, 30)) {
            any = true;
            n += static_cast<std::int64_t>(num(field(*u, "updates")));
        }
    if (any)
        out["Apps"] = entry(std::max(0.25, 1 - 0.07 * static_cast<double>(n)),
                            n == 0 ? "Every app is up to date" : plural(n, "update") + " waiting");
    if (const Json* d = fresh("drivers", 30)) {
        n = static_cast<std::int64_t>(num(field(*d, "updates")));
        out["Drivers"] = entry(std::max(0.25, 1 - 0.15 * static_cast<double>(n)),
                               n == 0 ? "Drivers are up to date" : plural(n, "driver update") + " available");
    }
    if (const Json* st = fresh("startup", 90)) {
        n = static_cast<std::int64_t>(num(field(*st, "enabled")));
        out["Optimize"] = entry(std::max(0.3, 1 - 0.04 * static_cast<double>(std::max<std::int64_t>(0, n - 8))),
                                plural(n, "app") + " start with Windows");
    }
    if (const Json* cr = fresh("crashes", 7)) {
        const Json& scj = field(*cr, "score");
        const double sc = scj.is_null() ? 100 : num(scj);
        std::string line = "Stability " + (scj.is_null() ? std::string("100") : pystr(scj)) + "/100";
        if (truthy(field(*cr, "verdict"))) line += " · " + field(*cr, "verdict").get<std::string>();
        out["Insights"] = entry(sc / 100.0, line);
    }
    // Status: the fullest fixed drive (over 8 GB)
    const Json* worst = nullptr;
    double wf = 0;
    if (drives.is_array())
        for (const Json& d : drives) {
            if (truthy(field(d, "removable"))) continue;
            const double total = num(field(d, "total"));
            if (total > 8.0 * 1024 * 1024 * 1024) {
                const double f = num(field(d, "free")) / total;
                if (!worst || f < wf) worst = &d, wf = f;
            }
        }
    if (worst)
        out["Status"] = entry(std::min(1.0, wf / 0.15), "Fullest drive: " + field(*worst, "letter").get<std::string>() + " with " +
                                                            fmt_disk(static_cast<std::int64_t>(num(field(*worst, "free")))) + " free");
    return out;
}

// ------------------------------------------------------------------ dash_record
void dash_record(Json& settings, const std::string& key, Json data, double now, bool push_trend) {
    if (!data.is_object()) data = Json::object();
    data["at"] = now;
    if (!settings["dash"].is_object()) settings["dash"] = Json::object();
    Json& dash = settings["dash"];
    if (!dash["res"].is_object()) dash["res"] = Json::object();
    dash["res"][key] = std::move(data);
    if (push_trend && std::find_if(std::begin(kUpdateKeys), std::end(kUpdateKeys), [&](const char* k) { return key == k; }) !=
                          std::end(kUpdateKeys))
        dash_hist_push(settings, now);
}

void dash_hist_push(Json& settings, double now) {
    if (!settings["dash"].is_object()) settings["dash"] = Json::object();
    Json& dash = settings["dash"];
    const Json& res = field(dash, "res");
    bool known = false;
    std::int64_t total = 0;
    for (const char* k : kUpdateKeys)
        if (res.is_object() && res.contains(k)) {
            known = true;
            total += static_cast<std::int64_t>(num(field(res[k], "updates")));
        }
    if (!known) return;
    if (!dash["upd_hist"].is_array()) dash["upd_hist"] = Json::array();
    Json& hist = dash["upd_hist"];
    const bool add = hist.empty() || !hist.back().is_array() || hist.back().size() < 2 ||
                     static_cast<std::int64_t>(num(hist.back()[1])) != total || num(hist.back()[1]) != static_cast<double>(total) ||
                     now - num(hist.back()[0]) > 6 * 3600;
    if (add) {
        hist.push_back(Json::array({now, total}));
        while (hist.size() > 12) hist.erase(hist.begin());
    }
}

// ------------------------------------------------------------------ AlertWatcher
Json alert_config(const Json& settings) {
    Json c = {{"on", true}, {"popup", true}, {"tray", false}, {"cpu", 90}, {"mem", 90}, {"cpu_temp", 90}, {"gpu_temp", 87}};
    const Json& a = field(settings, "alerts");
    if (a.is_object())
        for (const auto& [k, v] : a.items()) c[k] = v;
    return c;
}

bool Alerts::check(double now, const Json& cfg, std::optional<double> cpu, std::optional<double> mem, const Json& drives,
                   const Json& sensors, std::vector<Popup>& popups) {
    if (!truthy(field(cfg, "on"))) {
        const bool had = !active_.empty();
        active_.clear();
        since_.clear();
        return had;
    }
    const bool popup = truthy(field(cfg, "popup"));
    std::vector<std::string> before;
    for (const auto& [k, v] : active_) before.push_back(k);
    const int m = static_cast<int>(kSustain / 60);
    const Json& ccpu = field(cfg, "cpu");
    const Json& cmem = field(cfg, "mem");
    sustained("cpu", cpu, num(ccpu), now, "Your processor has been very busy",
              std::format("Above {}% for over {} minutes", pystr(ccpu), m), "A program may be stuck. Open Monitor to see the busiest ones.",
              popup, popups);
    sustained("mem", mem, num(cmem), now, "Memory is almost used up", std::format("Above {}% for over {} minutes", pystr(cmem), m),
              "Close programs you are not using, or see which use most in Monitor.", popup, popups);
    const Json& ct = field(sensors, "cpu_temp");
    level("cpu_temp", ct.is_number() ? std::optional<double>(num(ct)) : std::nullopt, num(field(cfg, "cpu_temp")), now,
          "Your processor is running hot", "Check that the fans and vents are not blocked.", popup, popups);
    const Json& gpus = field(sensors, "gpus");
    if (gpus.is_array())
        for (size_t i = 0; i < gpus.size(); ++i) {
            const Json& g = gpus[i];
            const Json& t = field(g, "temp");
            const Json& name = field(g, "name");
            const std::string who = truthy(name) && name.is_string() ? name.get<std::string>() : "Graphics card";
            level("gpu_temp" + std::to_string(i), t.is_number() ? std::optional<double>(num(t)) : std::nullopt, num(field(cfg, "gpu_temp")),
                  now, who + " is running hot", "Check the case airflow; lower the game or render settings if it stays hot.", popup, popups);
        }
    if (drives.is_array()) {
        for (auto it = active_.begin(); it != active_.end();) {
            bool keep = true;
            if (it->first.rfind("disk:", 0) == 0) {
                keep = false;
                for (const Json& d : drives)
                    if ("disk:" + field(d, "letter").get<std::string>() == it->first && num(field(d, "pct")) >= 95) keep = true;
            }
            it = keep ? std::next(it) : active_.erase(it);
        }
        for (const Json& d : drives) {
            if (num(field(d, "pct")) >= 95 && !truthy(field(d, "removable"))) {
                const std::string letter = field(d, "letter").get<std::string>();
                raise("disk:" + letter, "Drive " + letter + " is nearly full", fmt_bytes(num(field(d, "free")), 1) + " left",
                      "Run Cleanup to free some space.", now, "clean", popup, popups);
            }
        }
    }
    std::vector<std::string> after;
    for (const auto& [k, v] : active_) after.push_back(k);
    return before != after;
}

void Alerts::sustained(const std::string& key, std::optional<double> value, double limit, double now, const std::string& title,
                       const std::string& sub, const std::string& detail, bool popup, std::vector<Popup>& out) {
    if (!value) return;
    if (*value >= limit) {
        since_.try_emplace(key, now);
        if (now - since_[key] >= kSustain) raise(key, title, sub, detail, now, "monitor", popup, out);
    } else if (*value < limit - 10) {
        since_.erase(key);
        active_.erase(key);
    }
}

void Alerts::level(const std::string& key, std::optional<double> value, double limit, double now, const std::string& title,
                   const std::string& detail, bool popup, std::vector<Popup>& out) {
    if (!value) return;
    if (*value >= limit) {
        const std::string lim = std::abs(limit - std::trunc(limit)) < 1e-9 ? std::to_string(static_cast<long long>(limit))
                                                                         : std::format("{}", limit);
        raise(key, title, std::format("{:.0f} °C (alert at {} °C)", *value, lim), detail, now, "monitor", popup, out);
    } else if (*value < limit - 8) {
        active_.erase(key);
    }
}

void Alerts::raise(const std::string& key, const std::string& title, const std::string& sub, const std::string& detail, double now,
                   const std::string& icon, bool popup, std::vector<Popup>& out) {
    const auto it = active_.find(key);
    const bool fresh = it == active_.end();
    const double at = fresh ? now : num(field(it->second, "at"), now);
    active_[key] = Json{{"title", title}, {"sub", sub}, {"detail", detail}, {"kind", "bad"}, {"icon", icon}, {"at", at}};
    const auto p = popped_.find(key);
    if (fresh && popup && now - (p == popped_.end() ? 0.0 : p->second) >= kCooldown) {
        popped_[key] = now;
        out.push_back({key, title, sub + ". " + detail});
    }
}

// ------------------------------------------------------------------ History
bool History::add(double t, const double (&values)[kN]) {
    const double minute = std::floor(t / 60) * 60;
    bool closed = false;
    if (minute_ >= 0 && minute != minute_) {
        Point p;
        p.t = minute_;
        bool any = false;
        for (size_t i = 0; i < kN; ++i) {
            p.v[i] = n_[i] > 0 ? sum_[i] / n_[i] : std::nan("");
            any = any || n_[i] > 0;
        }
        if (any && (points_.empty() || points_.back().t < p.t)) {
            points_.push_back(p);
            closed = true;
        }
        prune(t);
        std::fill(std::begin(sum_), std::end(sum_), 0.0);
        std::fill(std::begin(n_), std::end(n_), 0.0);
    }
    minute_ = minute;
    for (size_t i = 0; i < kN; ++i)
        if (std::isfinite(values[i])) sum_[i] += values[i], n_[i] += 1;
    return closed;
}

void History::prune(double now) {
    const double oldest = now - kMinutes * 60.0;
    auto it = std::find_if(points_.begin(), points_.end(), [&](const Point& p) { return p.t >= oldest; });
    points_.erase(points_.begin(), it);
}

std::vector<History::Point> History::since(double t0) const {
    std::vector<Point> out;
    for (const Point& p : points_)
        if (p.t >= t0) out.push_back(p);
    return out;
}

Json History::to_json() const {
    Json pts = Json::array();
    for (const Point& p : points_) {
        Json row = Json::array({p.t});
        for (size_t i = 0; i < kN; ++i) row.push_back(std::isfinite(p.v[i]) ? Json(std::round(p.v[i] * 10) / 10) : Json(nullptr));
        pts.push_back(std::move(row));
    }
    return Json{{"v", 1}, {"points", std::move(pts)}};
}

void History::from_json(const Json& j, double now) {
    points_.clear();
    const Json& pts = field(j, "points");
    if (!pts.is_array()) return;
    for (const Json& row : pts) {
        if (!row.is_array() || row.size() != kN + 1 || !row[0].is_number()) continue;
        Point p;
        p.t = num(row[0]);
        if (!std::isfinite(p.t) || p.t > now + 60 || p.t < now - kMinutes * 60.0) continue;
        if (!points_.empty() && p.t <= points_.back().t) continue;   // (in order, once each)
        for (size_t i = 0; i < kN; ++i) {
            const double v = row[i + 1].is_number() ? num(row[i + 1]) : std::nan("");
            p.v[i] = std::isfinite(v) && v >= 0 && v <= 1000 ? v : std::nan("");
        }
        points_.push_back(p);
    }
}

namespace {
std::optional<std::filesystem::path> history_file() {
    const auto s = settings_path();
    if (!s) return std::nullopt;
    return s->parent_path() / L"status_history.json";
}
}  // namespace

bool History::load(double now) {
    const auto f = history_file();
    if (!f) return false;
    std::ifstream in(*f, std::ios::binary);
    if (!in) return false;
    try {
        from_json(Json::parse(std::string(std::istreambuf_iterator<char>(in), {})), now);
    } catch (const std::exception&) {
        points_.clear();
        return false;
    }
    return true;
}

bool History::save() const {
    const auto f = history_file();
    if (!f) return false;
    std::error_code ec;
    std::filesystem::create_directories(f->parent_path(), ec);
    const std::filesystem::path tmp = f->wstring() + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << to_json().dump();
        if (!out) return false;
    }
    return ::MoveFileExW(tmp.c_str(), f->c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

}  // namespace orbit::status
