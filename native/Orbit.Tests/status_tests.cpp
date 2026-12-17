// Status on made-up readings: the health rules, the alerts (no popup is shown: they are only
// returned), the saved results, and the monitor's pure parts. The live readers are only checked
// for sane values (read-only).
#include "test.h"

#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "orbit/monitor.h"
#include "orbit/status.h"

using orbit::Json;
namespace st = orbit::status;
namespace mon = orbit::monitor;

TEST(status_health_score) {
    const double now = 1'790'000'000;
    CHECK(!st::health_score(Json::object(), Json::array(), 0, now).score);
    CHECK_EQ(st::health_word(std::nullopt), std::string("Not checked"));
    const Json res = {{"drivers", {{"updates", 2}, {"at", now - 3600}}},
                      {"pkg:Programs", {{"updates", 9}, {"at", now - 3600}}},
                      {"startup", {{"enabled", 20}, {"unverified", 1}, {"at", now}}},
                      {"cleaner", {{"bytes", 6LL << 30}, {"err", true}, {"at", now}}}};
    const Json drives = Json::array({{{"letter", "C:"}, {"pct", 96.0}, {"removable", false}},
                                     {{"letter", "E:"}, {"pct", 99.0}, {"removable", true}}});
    const auto h = st::health_score(res, drives, 1, now);
    // drivers 12, programs 15, failed 5, unverified 3, >15 apps 5, clutter 10, full drive 12, alert 5
    CHECK(h.score && *h.score == 100 - (12 + 15 + 5 + 3 + 5 + 10 + 12 + 5));
    CHECK_EQ(h.lost.front().points, 15);
    CHECK_EQ(h.lost.front().why, std::string("9 program updates waiting"));
    CHECK_EQ(st::health_word(h.score), std::string("Needs care"));
}

TEST(status_live_health) {
    st::LiveReadings r;
    CHECK(st::live_health(r) == std::make_pair(100, std::string("Excellent")));
    r.cpu_avg = 90;
    r.mem_pct = 85;
    r.drive_pct = 91;
    r.cpu_temp = 85;
    r.gpu_temp = 86;
    CHECK(st::live_health(r) == std::make_pair(100 - 15 - 10 - 15 - 6 - 10, std::string("Poor")));
}

TEST(status_alerts_sustain_cooldown_and_clear) {
    st::Alerts a;
    const Json cfg = st::alert_config(Json{{"alerts", {{"cpu", 80}}}});
    std::vector<st::Alerts::Popup> pops;
    const Json none = Json::array();
    double t = 1'790'000'000;
    CHECK(!a.check(t, cfg, 95.0, 20.0, none, Json::object(), pops));
    t += 299;
    CHECK(!a.check(t, cfg, 95.0, 20.0, none, Json::object(), pops));   // not five minutes yet
    t += 1;
    CHECK(a.check(t, cfg, 95.0, 20.0, none, Json::object(), pops));
    CHECK(pops.size() == 1 && pops[0].title == "Your processor has been very busy");
    CHECK_EQ(a.active().at("cpu")["sub"].get<std::string>(), std::string("Above 80% for over 5 minutes"));
    pops.clear();
    CHECK(a.check(t + 5, cfg, 75.0, 20.0, none, Json::object(), pops) == false);   // within 10 of the limit: stays
    CHECK(a.check(t + 10, cfg, 69.0, 20.0, none, Json::object(), pops));            // well below: cleared
    CHECK(a.active().empty());
    for (double u = t + 15; u <= t + 15 + 300; u += 5) a.check(u, cfg, 95.0, 20.0, none, Json::object(), pops);
    CHECK(a.active().count("cpu") == 1 && pops.empty());   // raised again within the hour: no second popup
    // heat and a full drive
    const Json sensors = {{"cpu_temp", 93}, {"gpus", Json::array({{{"name", "RTX"}, {"temp", 90}}})}};
    const Json drives = Json::array({{{"letter", "D:"}, {"pct", 97.0}, {"free", 1024.0 * 1024 * 300}, {"removable", false}}});
    a.check(t + 400, cfg, 95.0, 20.0, drives, sensors, pops);
    CHECK(a.active().count("cpu_temp") && a.active().count("gpu_temp0") && a.active().count("disk:D:"));
    CHECK_EQ(a.active().at("cpu_temp")["sub"].get<std::string>(), std::string("93 °C (alert at 90 °C)"));
    CHECK_EQ(a.active().at("disk:D:")["sub"].get<std::string>(), std::string("300.0 MB left"));
    CHECK(a.check(t + 405, st::alert_config(Json{{"alerts", {{"on", false}}}}), 95.0, 20.0, none, sensors, pops));
    CHECK(a.active().empty());
}

TEST(status_dash_record_and_trend) {
    Json s = Json::object();
    st::dash_record(s, "startup", {{"apps", 3}, {"enabled", 2}}, 100);
    CHECK(!s["dash"].contains("upd_hist"));   // not an update check
    st::dash_record(s, "drivers", {{"updates", 2}}, 200);
    st::dash_record(s, "pkg:Programs", {{"updates", 0}}, 300);   // total still 2: no new point
    st::dash_record(s, "pkg:Programs", {{"updates", 3}}, 400, false);   // during "check everything"
    CHECK_EQ(s["dash"]["upd_hist"].size(), size_t{1});
    st::dash_record(s, "pkg:Programs", {{"updates", 3}}, 500);
    CHECK_EQ(s["dash"]["upd_hist"].size(), size_t{2});
    CHECK_EQ(s["dash"]["upd_hist"][1][1].get<int>(), 5);
    CHECK_EQ(s["dash"]["res"]["pkg:Programs"]["at"].get<double>(), 500.0);
    for (int i = 0; i < 20; ++i) st::dash_record(s, "drivers", {{"updates", i}}, 600.0 + i);
    CHECK_EQ(s["dash"]["upd_hist"].size(), size_t{12});
}

TEST(status_section_health) {
    const double now = 1'790'000'000;
    const Json drives = Json::array({{{"letter", "C:"}, {"total", 100.0 * (1LL << 30)}, {"free", 10.0 * (1LL << 30)}, {"removable", false}},
                                     {{"letter", "D:"}, {"total", 4.0 * (1LL << 30)}, {"free", 0.0}, {"removable", false}}});
    const Json res = {{"drivers", {{"updates", 1}, {"at", now - 86400}}}, {"crashes", {{"score", 80}, {"at", now - 8 * 86400}}}};
    const Json h = st::section_health(res, drives, "C:", now);
    CHECK(std::fabs(h["Clean"]["h"].get<double>() - 0.4) < 1e-9);
    CHECK(std::fabs(h["Drivers"]["h"].get<double>() - 0.85) < 1e-9);
    CHECK_EQ(h["Drivers"]["line"].get<std::string>(), std::string("1 driver update available"));
    CHECK(!h.contains("Insights"));   // a week old: not counted
    CHECK_EQ(h["Status"]["line"].get<std::string>(), std::string("Fullest drive: C: with 10.0 GB free"));   // (D: is under 8 GB)
}

TEST(monitor_pure_parts) {
    CHECK_EQ(mon::tidy_cpu_name("13th Gen Intel(R) Core(TM) i9-13900K"), std::string("13th Gen Intel Core i9-13900K"));
    CHECK_EQ(mon::tidy_cpu_name("AMD Ryzen 9 7950X 16-Core Processor"), std::string("AMD Ryzen 9 7950X"));
    CHECK(std::isnan(mon::thermal_zone_celsius({0, 1500})));
    CHECK_EQ(mon::thermal_zone_celsius({3015, 3232, 4500}), 50.0);   // 28.4 and 50.05 °C; 176.9 is a placeholder
    CHECK_EQ(mon::usage_from({100, 100}, {150, 250}), 75.0);
    mon::Tracker tr;
    tr.update({{4, L"a.exe", 0, 10, 1, 1, 0}, {8, L"b.exe", 0, 20, 1, 1, 0}}, 0, 2);
    tr.update({{4, L"a.exe", 10'000'000, 10, 1, 1, 4000}, {8, L"c.exe", 50, 20, 1, 1, 0}}, 2.0, 2);
    CHECK_EQ(tr.rows().size(), size_t{2});
    CHECK_EQ(tr.rows()[0].cpu, 25.0);       // 1 s of CPU in 2 s on 2 processors
    CHECK_EQ(tr.rows()[0].io_rate, 2000.0);
    CHECK_EQ(tr.rows()[1].cpu, 0.0);        // a new program on a reused PID starts at zero
}

TEST(monitor_live_readings_are_sane) {
    const Json m = mon::memory_status();
    CHECK(m["total"].get<double>() > 0 && m["pct"].get<double>() > 0 && m["pct"].get<double>() <= 100);
    const auto snap = mon::process_snapshot();
    bool me = false;
    for (const auto& p : snap)
        if (p.pid == GetCurrentProcessId()) me = p.name.find(L"Orbit.Tests") != std::wstring::npos && p.threads > 0 && p.mem > 0;
    CHECK(me);
    CHECK(mon::uptime_seconds() > 0);
    CHECK(mon::core_times().size() >= 1);
    CHECK(!mon::system_specs()["cpu"].get<std::string>().empty());
    CHECK(mon::network().is_object());
    CHECK(mon::power_plans()["plans"].is_object());
}

TEST(status_history_by_minute) {
    st::History h;
    const double nan = std::nan("");
    const double m0 = 1'789'999'980;   // a whole minute
    const double t0 = m0 + 40;
    CHECK(!h.add(t0, {10, 50, nan, 40, nan}));
    CHECK(!h.add(t0 + 10, {30, 50, nan, nan, nan}));
    CHECK(h.add(t0 + 25, {90, 60, 5, 45, 50}));   // the next minute: the first one closes
    if (h.points().size() != 1) { CHECK(false); return; }
    CHECK_EQ(h.points()[0].t, m0);
    CHECK_EQ(h.points()[0].v[0], 20.0);
    CHECK_EQ(h.points()[0].v[3], 40.0);
    CHECK(std::isnan(h.points()[0].v[2]));
    // a day later the old minutes are gone
    const double later = m0 + 60 + 24 * 3600 - 5;   // the first minute is over a day old, the second not
    CHECK(h.add(later, {1, 1, 1, 1, 1}));
    if (h.points().size() != 1) { CHECK(false); return; }
    CHECK_EQ(h.points()[0].t, m0 + 60);
    CHECK_EQ(h.points()[0].v[0], 90.0);
    // saved and read back (bad rows dropped)
    Json j = h.to_json();
    j["points"].push_back(Json::array({"x", 1, 2, 3, 4, 5}));
    j["points"].push_back(Json::array({1.0, 1, 2}));
    st::History back;
    back.from_json(j, later);
    if (back.points().size() != 1) { CHECK(false); return; }
    CHECK_EQ(back.points()[0].v[4], 50.0);
    // saved next to the settings file: this test's own folder, never the real one
    wchar_t* v = nullptr;
    size_t n = 0;
    std::wstring old;
    const bool had = _wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v;
    if (had) old = v;
    std::free(v);
    const auto dir = std::filesystem::temp_directory_path() / (L"orbit-history-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
    CHECK(back.save());
    CHECK(std::filesystem::exists(dir / L"status_history.json"));
    st::History again;
    CHECK(again.load(later) && again.points().size() == 1);
    _wputenv_s(L"DRIVER_UPDATER_SETTINGS", had ? old.c_str() : L"");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
