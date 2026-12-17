// Command-line modes for tools/parity/check_live.py (it compares the port with the Python app on this
// PC's own files and winget output, without keeping any of it):
//   Orbit.Tests.exe --load-settings <file>        the settings as loaded, as Python's json.dumps writes them
//   Orbit.Tests.exe --load-history <file>
//   Orbit.Tests.exe --parse-winget <file> <cols>  a UTF-8 text file of winget output
#include <cstdio>
#include <fstream>
#include <iterator>
#include <atomic>
#include <string>
#include <vector>

#include "orbit/clean_engine.h"
#include "orbit/cleaner.h"
#include <chrono>
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/junk.h"
#include "orbit/programs.h"
#include "orbit/purge.h"
#include "orbit/settings.h"
#include "orbit/winget.h"
#include "orbit/winget_backend.h"
#include "orbit/startup.h"
#include "orbit/uninstall.h"
#include "orbit/updates.h"
#include "orbit/drivers.h"
#include "orbit/analyze.h"
#include "orbit/registry_clean.h"
#include "orbit/insights.h"
#include "orbit/dumps.h"
#include "orbit/zip.h"
#include "orbit/monitor.h"
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#include "orbit/status.h"
#include "orbit/background.h"
#include "orbit/update.h"
#include "orbit/app_info.h"
#include <algorithm>
#include <thread>
#include "orbit/winutil.h"

namespace {

orbit::Json fs_op(const std::wstring& op, const orbit::Json& args) {
    auto a = [&](size_t i) { return orbit::fs::wide(args.at(i).get<std::string>()); };
    auto s = [](const std::wstring& w) { return orbit::Json(orbit::fs::utf8(w)); };
    if (op == L"normcase") return s(orbit::fs::normcase(a(0)));
    if (op == L"normpath") return s(orbit::fs::normpath(a(0)));
    if (op == L"split") { auto [h, t] = orbit::fs::split(a(0)); return orbit::Json::array({s(h), s(t)}); }
    if (op == L"splitext") { auto [h, t] = orbit::fs::splitext(a(0)); return orbit::Json::array({s(h), s(t)}); }
    if (op == L"join") return s(orbit::fs::join(a(0), a(1)));
    if (op == L"isabs") return orbit::fs::isabs(a(0));
    if (op == L"abspath") return s(orbit::fs::abspath(a(0)));
    if (op == L"realpath") return s(orbit::fs::realpath(a(0)));
    if (op == L"expandvars") return s(orbit::fs::expandvars(a(0)));
    if (op == L"expanduser") return s(orbit::fs::expanduser(a(0)));
    if (op == L"lower") return s(orbit::fs::py_lower(a(0)));
    if (op == L"isdir") return orbit::fs::isdir(a(0));
    if (op == L"isfile") return orbit::fs::isfile(a(0));
    if (op == L"exists") return orbit::fs::exists(a(0));
    if (op == L"islink") return orbit::fs::islink(a(0));
    if (op == L"isjunction") return orbit::fs::isjunction(a(0));
    if (op == L"gettempdir") return s(orbit::fs::gettempdir());
    if (op == L"installer_kind") return orbit::Json(orbit::purge::installer_kind(a(0), orbit::fs::basename(a(0))));
    if (op == L"scandir") {
        orbit::Json r = orbit::Json::array();
        for (const auto& e : orbit::fs::scandir(a(0)))
            r.push_back(orbit::Json::array({s(e.name), s(e.path), e.is_symlink(), e.is_junction(), e.is_dir(),
                                            static_cast<std::uint64_t>(e.attrs), e.size, e.mtime, e.atime}));
        return r;
    }
    return "unknown op";
}

}  // namespace

int run_tool_mode(int argc, wchar_t** argv, bool& handled) {
    handled = false;
    if (argc < 2) return 0;
    const std::wstring mode = argv[1];
    const bool no_args = mode == L"--temp-roots" || mode == L"--programs" || mode == L"--purge-roots" ||
                         mode == L"--installers" || mode == L"--purge" || mode == L"--clean-scan-times" ||
                         mode == L"--winget-list" || mode == L"--startup" ||
                         mode == L"--uninstall-list" || mode == L"--drivers-installed" || mode == L"--drivers-scan" ||
                         mode == L"--registry-scan" || mode == L"--release-latest" || mode == L"--autopilot-dry";
    if (!no_args && argc < 3) return 0;
    std::string out;
    if (mode == L"--load-settings") {
        out = orbit::dump_json_like_python(orbit::load_settings_from(argv[2]));
    } else if (mode == L"--load-history") {
        out = orbit::dump_json_like_python(orbit::load_history_from(argv[2]));
    } else if (mode == L"--parse-winget" && argc >= 4) {
        std::ifstream in(argv[2], std::ios::binary);
        const std::string text(std::istreambuf_iterator<char>(in), {});
        const auto r = orbit::parse_winget_table(text, static_cast<size_t>(std::stoi(argv[3])));
        orbit::Json items = orbit::Json::array();
        for (const auto& it : r.items) items.push_back(orbit::to_json(it));
        out = orbit::dump_json_like_python(orbit::Json::array({items, r.saw_table}));
    } else if (mode == L"--fs-batch") {
        // --fs-batch <file>: a JSON list of [op, [args...]]; prints the list of results ("error: ..." on OSError)
        std::ifstream in(argv[2], std::ios::binary);
        const auto calls = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        orbit::Json results = orbit::Json::array();
        for (const auto& c : calls) {
            try {
                results.push_back(fs_op(orbit::fs::wide(c[0].get<std::string>()), c[1]));
            } catch (const orbit::fs::OsError&) {
                results.push_back("error");
            }
        }
        out = orbit::dump_json_like_python(results);
    } else if (mode == L"--clean-items") {
        out = orbit::dump_json_like_python(orbit::cleaner::clean_items(orbit::fs::utf8(argv[2])));
    } else if (mode == L"--clean-item" && argc >= 4) {
        std::ifstream in(argv[3], std::ios::binary);
        const auto item = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        out = orbit::dump_json_like_python(orbit::cleaner::clean_item(orbit::fs::utf8(argv[2]), item));
    } else if (mode == L"--walk-clean" && argc >= 5) {
        orbit::Json st = orbit::cleaner::empty_stats();
        orbit::cleaner::walk_clean(argv[2], std::wstring(argv[3]) == L"1", std::stod(argv[4]), st);
        out = orbit::dump_json_like_python(st);
    } else if (mode == L"--clean-scan-times") {   // read-only: how long each Cleanup category takes to scan here
        const orbit::clean::Options o;
        for (const auto& c : orbit::clean::catalogue(o)) {
            const auto t0 = std::chrono::steady_clock::now();
            const orbit::Json items = orbit::clean::scan(c.id, o);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            long long bytes = 0;
            for (const auto& it : items) bytes += it.value("bytes", 0LL);
            out += c.id + "\t" + std::to_string(ms) + " ms\t" + std::to_string(items.size()) + " items\t" + std::to_string(bytes / 1048576) + " MB\n";
        }
    } else if (mode == L"--winget-list") {   // read-only: what winget sees ("--winget-list cli" forces the command line)
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json r;
        std::shared_ptr<orbit::wg::Backend> b;
        try {
            const std::wstring which = argc >= 3 ? argv[2] : L"";
            b = which == L"cli" ? orbit::wg::make_cli_backend() : orbit::wg::backend();
            const auto l = b->list(nullptr);
            auto pk = [](const std::vector<orbit::wg::Pkg>& v) {
                orbit::Json a = orbit::Json::array();
                for (const auto& p : v)
                    a.push_back({{"id", p.id}, {"name", p.name}, {"installed", p.installed}, {"available", p.available},
                                 {"source", p.source}, {"unknown", p.unknown_version}, {"truncated", p.truncated}});
                return a;
            };
            r = {{"backend", b->kind()}, {"upgrades", pk(l.upgrades)}, {"current", pk(l.current)},
                 {"untracked", pk(l.untracked)}, {"note", l.note}};
        } catch (const std::exception& e) {
            r = {{"backend", b ? b->kind() : "none"}, {"error", e.what()}};
        }
        r["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = r.dump(1);
    } else if (mode == L"--startup") {   // read-only: every startup entry, verified, with impact and delays, timed
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json e = orbit::startup::read_entries();
        const auto t1 = std::chrono::steady_clock::now();
        orbit::startup::verify(e);
        const auto t2 = std::chrono::steady_clock::now();
        orbit::startup::add_impact(e);
        orbit::startup::add_delays(e);
        const auto t3 = std::chrono::steady_clock::now();
        auto ms = [](auto a, auto b) { return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count(); };
        out = orbit::Json({{"entries", e}, {"read_ms", ms(t0, t1)}, {"verify_ms", ms(t1, t2)}, {"impact_ms", ms(t2, t3)}}).dump(1);
    } else if (mode == L"--uninstall-list") {   // read-only: every program, sized, with where its icon is
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json p;
        try { p = orbit::uninstall::read_programs(); } catch (const std::exception& ex) { fprintf(stderr, "read: %s\n", ex.what()); throw; }
        const auto t1 = std::chrono::steady_clock::now();
        try { orbit::uninstall::measure_sizes(p, nullptr); } catch (const std::exception& ex) { fprintf(stderr, "size: %s\n", ex.what()); throw; }
        const auto t2 = std::chrono::steady_clock::now();
        for (auto& e : p) {
            try { e["icon_source"] = orbit::uninstall::icon_source(e); } catch (const std::exception& ex) { fprintf(stderr, "icon %s: %s\n", e["name"].get<std::string>().c_str(), ex.what()); throw; }
        }
        const auto t3 = std::chrono::steady_clock::now();
        auto ms = [](auto a, auto b) { return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count(); };
        out = orbit::Json({{"programs", p}, {"read_ms", ms(t0, t1)}, {"size_ms", ms(t1, t2)}, {"icon_ms", ms(t2, t3)}}).dump(1);
    } else if (mode == L"--leftovers") {   // <file>: {"removed": [...], "installed": [...]} -> find_leftovers (parity)
        std::ifstream f(argv[2], std::ios::binary);
        const orbit::Json in = orbit::Json::parse(std::string((std::istreambuf_iterator<char>(f)), {}));
        orbit::uninstall::Options o;
        o.store = false;
        o.services_tasks = false;
        o.app_dir = L"C:\\nonexistent-orbit-dir";
        orbit::uninstall::set_options(o);
        out = orbit::uninstall::find_leftovers(in["removed"], in["installed"]).dump();
    } else if (mode == L"--norm-names") {   // <file>: JSON list of names -> [norm_name, never_offered] (parity)
        std::ifstream f(argv[2], std::ios::binary);
        const orbit::Json in = orbit::Json::parse(std::string((std::istreambuf_iterator<char>(f)), {}));
        orbit::Json r = orbit::Json::array();
        for (auto& n : in) {
            const std::wstring wn = orbit::fs::wide(n.get<std::string>());
            r.push_back({orbit::uninstall::norm_name(wn), orbit::uninstall::never_offered(wn)});
        }
        out = r.dump();
    } else if (mode == L"--startup-info") {   // <xml file> -> parse_startup_info (parity)
        std::ifstream f(argv[2], std::ios::binary);
        const auto m = orbit::startup::parse_startup_info(std::string((std::istreambuf_iterator<char>(f)), {}));
        orbit::Json r = orbit::Json::object();
        for (const auto& [k, v] : m) r[k] = {v.cpu, v.disk};
        out = r.dump();
    } else if (mode == L"--updates") {   // read-only: python | node | dotnet | vc | programs
        const std::wstring which = argv[2];
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json r;
        try {
            r = which == L"python" ? orbit::updates::check_python()
                : which == L"node" ? orbit::updates::check_node()
                : which == L"dotnet" ? orbit::updates::check_dotnet()
                : which == L"vc" ? orbit::updates::check_vcredist()
                : orbit::updates::check_programs();
        } catch (const std::exception& e) {
            r = {{"error", e.what()}};
        }
        r["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = r.dump();
    } else if (mode == L"--drivers-installed") {   // read-only: every device and its driver (SetupAPI), timed
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json d = orbit::drivers::installed();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = orbit::Json({{"devices", d}, {"ms", ms}}).dump(1);
    } else if (mode == L"--drivers-scan") {   // read-only: the whole scan (Windows Update search, the makers' sites), timed
        const auto t0 = std::chrono::steady_clock::now();
        std::atomic<bool> cancel{false};
        orbit::Json r = orbit::drivers::scan(
            [&](const std::string& k, const std::string& t, const std::string& kind) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
                fprintf(stderr, "[%6lld ms] step %s: %s (%s)\n", static_cast<long long>(ms), k.c_str(), t.c_str(), kind.c_str());
            },
            &cancel, [](const std::string& line) { fprintf(stderr, "  %s\n", line.c_str()); });
        r["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        r.erase("installed");
        out = r.dump(1);
    } else if (mode == L"--drivers-parity") {   // <file>: fake devices, catalog, versions -> the pure functions (parity)
        std::ifstream f(argv[2], std::ios::binary);
        const orbit::Json in = orbit::Json::parse(std::string((std::istreambuf_iterator<char>(f)), {}));
        namespace dr = orbit::drivers;
        orbit::Json r;
        r["intel"] = dr::intel_catalog_updates(in["installed"], in["catalog"], in["win11"].get<bool>());
        for (auto& x : r["intel"]) x.erase("device_id");
        try { r["wifi"] = dr::intel_latest_wifi(in["catalog"]); } catch (const std::exception& e) { r["wifi"] = std::string("error: ") + e.what(); }
        auto names = [](const orbit::Json& list) { orbit::Json n = orbit::Json::array(); for (auto& d : list) n.push_back(d["DeviceName"]); return n; };
        r["intel_wifi"] = names(dr::find_intel_wifi(in["installed"]));
        r["nvidia_gpus"] = names(dr::find_nvidia_gpus(in["installed"]));
        r["amd_gpus"] = names(dr::find_amd_gpus(in["installed"]));
        r["nvidia_versions"] = orbit::Json::array();
        r["full"] = orbit::Json::array();
        r["v3"] = orbit::Json::array();
        for (auto& v : in["versions"]) {
            r["nvidia_versions"].push_back(dr::nvidia_version(v.get<std::string>()));
            r["full"].push_back(dr::full_version(v.get<std::string>()));
            r["v3"].push_back(dr::version3(v.get<std::string>()));
        }
        r["kinds"] = orbit::Json::array();
        for (auto& k : in["klasses"]) r["kinds"].push_back(dr::driver_kind(k.get<std::string>()));
        out = r.dump();
    } else if (mode == L"--unzip" && argc >= 4) {   // <zip> <entry>: "<sha1 of its bytes> <size>" (parity with zipfile)
        std::ifstream f(argv[2], std::ios::binary);
        const std::string raw((std::istreambuf_iterator<char>(f)), {});
        const auto t0 = std::chrono::steady_clock::now();
        const std::string bytes = orbit::zip::read(raw, orbit::fs::utf8(argv[3]));
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = orbit::win::sha1_hex(bytes) + " " + std::to_string(bytes.size()) + " " + std::to_string(ms) + "ms";
    } else if (mode == L"--analyze" && argc >= 4) {   // <root> walk|mft|auto: read-only, totals and timing
        const std::wstring how = argv[3];
        std::atomic<bool> cancel{false};
        std::shared_ptr<orbit::analyze::Tree> t;
        if (how == L"walk") t = orbit::analyze::walk(argv[2], &cancel, nullptr);
        else if (how == L"mft") t = orbit::analyze::read_mft(argv[2], &cancel, nullptr);
        else t = orbit::analyze::scan(argv[2], &cancel, nullptr);
        orbit::Json r = {{"method", t->method}, {"seconds", t->seconds}, {"files", t->files}, {"folders", t->nodes.size()},
                         {"size", t->size}, {"alloc", t->alloc}, {"hardlinks", t->hardlinks}, {"hardlink_bytes", t->hardlink_bytes}};
        orbit::Json top = orbit::Json::array();
        for (auto k : t->nodes[0].kids) {
            if (top.size() >= 12) break;
            top.push_back({orbit::fs::utf8(t->nodes[k].name), t->nodes[k].size, t->nodes[k].alloc, t->nodes[k].all_files});
        }
        r["top"] = top;
        orbit::Json types = orbit::Json::object();
        for (auto& [k, v] : t->types) types[k] = {v.files, v.size};
        r["types"] = types;
        orbit::Json big = orbit::Json::array();
        for (size_t i = 0; i < t->largest.size() && i < 5; ++i)
            big.push_back({orbit::fs::utf8(orbit::analyze::path_of(*t, t->largest[i].node) + L"\\" + t->largest[i].name), t->largest[i].size});
        r["largest"] = big;
        out = r.dump(1);
    } else if (mode == L"--registry-scan") {   // read-only: every finding of the registry cleaner (parity)
        std::atomic<bool> cancel{false};
        orbit::Json r = orbit::regclean::scan(&cancel, nullptr);
        out = r.dump();
    } else if (mode == L"--insights" && argc >= 3) {   // crashes | boot | privacy | health: read-only (parity), timed
        const std::wstring which = argv[2];
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json r;
        try {
            r = which == L"crashes" ? orbit::insights::scan_crashes()
                : which == L"boot" ? orbit::insights::scan_boot()
                : which == L"privacy" ? orbit::Json{{"uses", orbit::insights::scan_privacy()}}
                : which == L"stability" ? orbit::Json{{"index", orbit::insights::stability_index()}}
                : which == L"dumps" ? orbit::dumps::read_all()
                : orbit::insights::scan_health();
        } catch (const orbit::insights::NeedsAdmin& e) {
            r = {{"needs_admin", e.what()}};
        }
        r["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = r.dump();
    } else if (mode == L"--status" && argc >= 3) {   // specs | sensors | sample | power | battery | net: read-only, timed
        namespace mon = orbit::monitor;
        const std::wstring which = argv[2];
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json r;
        if (which == L"specs") r = mon::system_specs();
        else if (which == L"sensors") r = {{"gpus", mon::gpu_sensors()}};
        else if (which == L"power") r = mon::power_plans();
        else if (which == L"battery") r = {{"battery", mon::battery_status()}};
        else if (which == L"net") r = mon::network();
        else if (which == L"stress") {   // the Status sampler's readings, over and over on a worker thread (read-only)
            const int rounds = argc >= 4 ? _wtoi(argv[3]) : 10;
            std::thread([&] {
                orbit::win::com_thread();
                mon::Counters c;
                mon::Tracker tr;
                std::map<std::wstring, int> seen;
                for (int i = 0; i < rounds; ++i) {
                    mon::cpu_times();
                    mon::memory_status();
                    c.collect();
                    mon::gpu_sensors();
                    orbit::cleaner::list_drives();
                    mon::core_times();
                    mon::battery_status();
                    mon::uptime_seconds();
                    if (i == 0) mon::system_specs();
                    mon::power_plans();
                    mon::network();
                    tr.update(mon::process_snapshot(), i * 1.0);
                    for (const auto& row : tr.rows()) {
                        const std::wstring path = mon::process_path(row.pid);
                        if (path.empty() || seen.count(path)) continue;
                        seen[path] = 1;
                        orbit::insights::file_description(path);
                        orbit::win::icon_bgra(path, 0, 24);
                    }
                    std::fwprintf(stderr, L"round %d: %zu programs, %zu paths\n", i, tr.rows().size(), seen.size());
                }
            }).join();
            r = {{"ok", true}};
        }
        else {   // sample: two collects a second apart, like the page's first tick
            mon::Counters c;
            mon::Tracker tr;
            const auto cpu0 = mon::cpu_times();
            const auto cores0 = mon::core_times();
            c.collect();
            tr.update(mon::process_snapshot(), 0.0);
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const auto s = c.collect();
            tr.update(mon::process_snapshot(), 1.0);
            r["cpu"] = mon::usage_from(cpu0, mon::cpu_times());
            const auto cores1 = mon::core_times();
            orbit::Json cores = orbit::Json::array();
            for (size_t i = 0; i < cores0.size() && i < cores1.size(); ++i) cores.push_back(mon::usage_from(cores0[i], cores1[i]));
            r["cores"] = cores;
            r["memory"] = mon::memory_status();
            orbit::Json rates = orbit::Json::object();
            for (const auto& [k, v] : s.rates) rates[k] = v;
            r["rates"] = rates;
            r["gpu_pids"] = s.gpu_by_pid.size();
            r["uptime"] = mon::uptime_seconds();
            r["processes"] = tr.processes();
            auto rows = tr.rows();
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.mem > b.mem; });
            orbit::Json top = orbit::Json::array();
            for (size_t i = 0; i < rows.size() && i < 8; ++i)
                top.push_back({orbit::fs::utf8(rows[i].exe), rows[i].pid, rows[i].mem, rows[i].cpu, rows[i].threads, rows[i].io_rate});
            r["top_by_mem"] = top;
        }
        r["ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        out = r.dump();
    } else if (mode == L"--status-parity" && argc >= 3) {   // <file>: made-up cases -> the health and alert rules (parity)
        namespace st = orbit::status;
        std::ifstream f(argv[2], std::ios::binary);
        const orbit::Json cases = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(f), {}));
        orbit::Json r = orbit::Json::array();
        auto opt = [](const orbit::Json& v) { return v.is_number() ? std::optional<double>(v.get<double>()) : std::nullopt; };
        for (const orbit::Json& c : cases) {
            const std::string fn = c["fn"];
            if (fn == "health") {
                const auto h = st::health_score(c["res"], c["drives"], c["alerts"].get<int>(), c["now"].get<double>());
                orbit::Json lost = orbit::Json::array();
                for (const auto& l : h.lost) lost.push_back({l.points, l.why, l.page});
                r.push_back({h.score ? orbit::Json(*h.score) : orbit::Json(nullptr), lost, st::health_word(h.score)});
            } else if (fn == "live") {
                st::LiveReadings lr;
                lr.cpu_avg = c["cpu_avg"].get<double>();
                lr.mem_pct = opt(c["mem"]);
                lr.drive_pct = opt(c["drive"]);
                lr.cpu_temp = opt(c["cpu_temp"]);
                lr.gpu_temp = opt(c["gpu_temp"]);
                const auto [sc, word] = st::live_health(lr);
                r.push_back({sc, word});
            } else if (fn == "section") {
                const orbit::Json drives = c.contains("drives") ? c["drives"] : orbit::cleaner::list_drives();
                r.push_back(st::section_health(c["res"], drives, c["sys"].get<std::string>(), c["now"].get<double>()));
            } else if (fn == "dash") {   // a run of dash_record calls on one settings object
                orbit::Json settings = c["settings"];
                for (const orbit::Json& step : c["steps"])
                    st::dash_record(settings, step[0].get<std::string>(), step[1], step[2].get<double>(), step[3].get<bool>());
                r.push_back(settings["dash"]);
            } else if (fn == "alerts") {   // a run of looks: [now, cpu, mem, drives, sensors]
                st::Alerts a;
                const orbit::Json cfg = st::alert_config(c["settings"]);
                orbit::Json looks = orbit::Json::array();
                for (const orbit::Json& step : c["steps"]) {
                    std::vector<st::Alerts::Popup> pops;
                    const bool changed = a.check(step[0].get<double>(), cfg, opt(step[1]), opt(step[2]), step[3], step[4], pops);
                    orbit::Json act = orbit::Json::object();
                    for (const auto& [k, v] : a.active()) act[k] = v;
                    orbit::Json pp = orbit::Json::array();
                    for (const auto& p : pops) pp.push_back({p.title, p.text});
                    looks.push_back({changed, act, pp});
                }
                r.push_back(looks);
            }
        }
        out = r.dump();
    } else if (mode == L"--symbolize" && argc >= 4) {   // <module file> <offset hex>...: function and line from its .pdb
        HANDLE proc = GetCurrentProcess();
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitializeW(proc, nullptr, FALSE);
        const DWORD64 base = 0x10000000;
        const DWORD64 got = SymLoadModuleExW(proc, nullptr, argv[2], nullptr, base, 0, nullptr, 0);
        orbit::Json r = orbit::Json::array();
        for (int i = 3; i < argc; ++i) {
            const DWORD64 addr = base + std::wcstoull(argv[i], nullptr, 16);
            alignas(SYMBOL_INFOW) char buf[sizeof(SYMBOL_INFOW) + 512 * sizeof(wchar_t)]{};
            auto* sym = reinterpret_cast<SYMBOL_INFOW*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
            sym->MaxNameLen = 511;
            DWORD64 disp = 0;
            std::string where = got ? "?" : "module not loaded";
            if (got && SymFromAddrW(proc, addr, &disp, sym)) where = orbit::fs::utf8(sym->Name);
            IMAGEHLP_LINEW64 line{};
            line.SizeOfStruct = sizeof line;
            DWORD ld = 0;
            if (got && SymGetLineFromAddrW64(proc, addr, &ld, &line))
                where += " (" + orbit::fs::utf8(orbit::fs::basename(line.FileName)) + ":" + std::to_string(line.LineNumber) + ")";
            r.push_back(orbit::fs::utf8(argv[i]) + " " + where);
        }
        SymCleanup(proc);
        out = r.dump(1);
    } else if (mode == L"--autopilot-dry") {   // read-only: what Autopilot would do here (dry run: nothing cleaned, nothing saved)
        const auto t0 = std::chrono::steady_clock::now();
        orbit::Json r = orbit::background::run_autopilot(false, true, [](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); });
        orbit::Json lines = orbit::Json::array();
        for (const auto& [k, v] : orbit::background::summary_lines(r)) lines.push_back({k, v});
        out = orbit::Json{{"report", r}, {"lines", lines},
                          {"ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()}}.dump();
    } else if (mode == L"--release-latest") {   // read-only: what GitHub says is the newest release
        try {
            const auto r = orbit::update::latest();
            out = orbit::Json{{"version", r.version}, {"url", r.url}, {"sha_url", r.sha_url}, {"size", r.size}, {"notes", r.notes},
                              {"newer", orbit::update::is_newer(r.version, orbit::fs::utf8(std::wstring(orbit::kAppVersion)))}}.dump();
        } catch (const orbit::update::Error& e) {
            out = orbit::Json{{"kind", e.kind}, {"error", e.what()}}.dump();
        }
    } else if (mode == L"--update-unpack" && argc >= 3) {   // <zip>: unpack a release zip beside itself
        try {
            out = orbit::Json{{"folder", orbit::fs::utf8(orbit::update::unpack(argv[2]))}}.dump();
        } catch (const orbit::update::Error& e) {
            out = orbit::Json{{"kind", e.kind}, {"error", e.what()}}.dump();
        }
    } else if (mode == L"--update-parity" && argc >= 3) {   // <file>: {"notes": [bodies], "vkey": [versions]} (parity)
        std::ifstream f(argv[2], std::ios::binary);
        const orbit::Json in = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(f), {}));
        orbit::Json notes = orbit::Json::array(), keys = orbit::Json::array();
        for (const auto& b : in["notes"]) notes.push_back(orbit::update::notes_lines(b.get<std::string>()));
        for (const auto& v : in["vkey"]) keys.push_back(orbit::update::vkey(v.get<std::string>()));
        out = orbit::Json{{"notes", notes}, {"vkey", keys}}.dump();
    } else if (mode == L"--temp-roots") {
        orbit::Json r = orbit::Json::array();
        for (const auto& p : orbit::cleaner::temp_roots()) r.push_back(orbit::fs::utf8(p));
        out = orbit::dump_json_like_python(r);
    } else if (mode == L"--programs") {
        out = orbit::dump_json_like_python(orbit::programs::read_installed_programs());
    } else if (mode == L"--junk" && argc >= 4) {
        // --junk <programs.json> <now>
        std::ifstream in(argv[2], std::ios::binary);
        const auto progs = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        std::atomic<bool> cancel{false};
        const auto r = orbit::junk::scan(orbit::junk::context(), progs, cancel, [](const std::string&, std::optional<double>) {},
                                         std::stod(argv[3]));
        orbit::Json j = orbit::Json::array({r.items, orbit::Json{{"files", r.files}, {"cancelled", r.cancelled}}});
        out = orbit::dump_json_like_python(j);
    } else if (mode == L"--purge") {
        std::vector<std::wstring> roots;
        for (int i = 2; i < argc; ++i) roots.push_back(argv[i]);
        out = orbit::dump_json_like_python(orbit::purge::find_project_artifacts(roots));
    } else if (mode == L"--purge-roots") {
        orbit::Json r = orbit::Json::array();
        for (const auto& p : orbit::purge::purge_roots()) r.push_back(orbit::fs::utf8(p));
        out = orbit::dump_json_like_python(r);
    } else if (mode == L"--installers") {
        out = orbit::dump_json_like_python(orbit::purge::find_installers());
    } else if (mode == L"--remove-tree") {
        try {
            orbit::purge::remove_tree(argv[2]);
            out = "\"ok\"";
        } catch (const std::exception& e) {
            out = orbit::dump_json_like_python(orbit::Json(std::string("error: ") + e.what()));
        }
    } else if (mode == L"--recycle") {
        try {
            orbit::cleaner::recycle(argv[2]);
            out = "\"ok\"";
        } catch (const std::exception& e) {
            out = orbit::dump_json_like_python(orbit::Json(std::string("error: ") + e.what()));
        }
    } else if (mode == L"--recycle-list") {
        out = orbit::dump_json_like_python(orbit::cleaner::recycle_bin_entries(argv[2]));
    } else if (mode == L"--restore") {
        const auto [ok, msg] = orbit::cleaner::restore_from_recycle(argv[2]);
        out = orbit::dump_json_like_python(orbit::Json::array({ok, msg}));
    } else {
        return 0;
    }
    handled = true;
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
