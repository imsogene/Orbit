// The Apps engines on a fake PC: the settings and backups in a scratch folder, the registry at
// HKCU\Software\OrbitTest\<random>, winget and the web replaced by fakes, Store apps and scheduled
// tasks not read. Nothing is installed, uninstalled or switched on the real PC. Two tests use
// Windows itself read-only (a signed Windows file) or briefly (a Task Scheduler task in \OrbitTest\
// that starts a program which doesn't exist, removed again at once).
#include "test.h"

#include <windows.h>
#include <objbase.h>
#include <taskschd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/http.h"
#include "orbit/move.h"
#include "orbit/startup.h"
#include "orbit/undo.h"
#include "orbit/uninstall.h"
#include "orbit/updates.h"
#include "orbit/winget_backend.h"
#include "orbit/winutil.h"

namespace stdfs = std::filesystem;
using orbit::Json;

namespace {

struct Sandbox {
    stdfs::path dir;
    std::wstring key;
    std::wstring old_settings;

    Sandbox() {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        GUID g;
        CoCreateGuid(&g);
        wchar_t gs[64];
        StringFromGUID2(g, gs, 64);
        dir = stdfs::path(tmp) / (std::wstring(L"orbit-apps-test-") + std::wstring(gs).substr(1, 8));
        stdfs::create_directories(dir);
        key = std::wstring(L"Software\\OrbitTest\\") + std::wstring(gs).substr(1, 8);
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v) old_settings = v;
        free(v);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
        CHECK(orbit::settings_path() && orbit::settings_path()->parent_path() == dir);

        orbit::startup::Places sp;
        sp.reg_prefix = key;
        sp.user_folder = (dir / L"StartupU").wstring();
        sp.common_folder = (dir / L"StartupC").wstring();
        sp.startup_info = (dir / L"StartupInfo").wstring();
        sp.task_folder = L"\\OrbitTest\\";
        sp.store = false;
        sp.tasks = false;
        stdfs::create_directories(sp.user_folder);
        stdfs::create_directories(sp.common_folder);
        orbit::startup::set_places(sp);

        orbit::uninstall::Options uo;
        uo.reg_prefix = key;
        uo.store = false;
        uo.services_tasks = false;
        uo.app_dir = (dir / L"OrbitItself").wstring();
        orbit::uninstall::set_options(uo);
    }
    ~Sandbox() {
        orbit::startup::reset_places();
        orbit::uninstall::reset_options();
        orbit::wg::set_backend(nullptr);
        orbit::http::set_fetcher(nullptr);
        RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", old_settings.c_str());
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
    std::wstring reg(const std::wstring& hive, const std::wstring& sub) const {
        return key + (hive == L"HKLM" ? L"\\HKLM\\" : L"\\") + sub;
    }
    void set_string(const std::wstring& hive, const std::wstring& sub, const std::wstring& name, const std::wstring& value,
                    DWORD type = REG_SZ) const {
        HKEY k = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, reg(hive, sub).c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr);
        RegSetValueExW(k, name.c_str(), 0, type, reinterpret_cast<const BYTE*>(value.c_str()),
                       static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
    std::vector<BYTE> get(const std::wstring& hive, const std::wstring& sub, const std::wstring& name) const {
        DWORD type = 0, len = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, reg(hive, sub).c_str(), name.c_str(), RRF_RT_ANY, &type, nullptr, &len) != ERROR_SUCCESS)
            return {};
        std::vector<BYTE> b(len);
        RegGetValueW(HKEY_CURRENT_USER, reg(hive, sub).c_str(), name.c_str(), RRF_RT_ANY, &type, b.data(), &len);
        b.resize(len);
        return b;
    }
};

void write(const stdfs::path& p, const std::string& data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

const wchar_t* kRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kApprovedRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

Json by_name(const Json& entries, const std::string& name) {
    for (auto& e : entries)
        if (e["name"] == name) return e;
    return nullptr;
}

// winget, faked: a fixed list, name lookups from a table, installs recorded.
class FakeWinget final : public orbit::wg::Backend {
public:
    std::map<std::string, orbit::wg::Found> names;
    std::vector<std::string> installs;
    int lookups = 0;
    std::string kind() const override { return "fake"; }
    orbit::wg::ListResult list(const std::atomic<bool>*) override {
        orbit::wg::ListResult r;
        r.upgrades = {{"Pub.Alpha", "Alpha", "1.0", "2.0", "winget"}, {"", "Beta Long Na…", "3.0", "3.1", "winget", false, true}};
        r.current = {{"Pub.Gamma", "gamma", "5.0", "", "winget"}, {"Pub.Delta", "Delta", "1.0", "", "msstore"}};
        r.untracked = {{"ARP\\Machine\\X64\\Eps", "Epsilon", "1.0", "", ""}};
        return r;
    }
    std::optional<orbit::wg::Found> find_by_name(const std::string& name) override {
        ++lookups;
        auto it = names.find(name);
        return it == names.end() ? std::nullopt : std::optional<orbit::wg::Found>(it->second);
    }
    std::optional<std::string> latest_version(const std::string&) override { return std::nullopt; }
    orbit::wg::Outcome install(const std::string& id, const std::string& version, const std::string& source, bool upgrade,
                               const orbit::wg::Progress& progress, const std::atomic<bool>*) override {
        installs.push_back((upgrade ? "upgrade " : "install ") + id + (version.empty() ? "" : " " + version) +
                           (source.empty() ? "" : " " + source));
        if (progress) progress("download", 0.5);
        orbit::wg::Outcome o;
        o.ok = id != "Pub.Fails";
        if (!o.ok) o.reason = "The download failed. Check your connection and try again.";
        return o;
    }
};

}  // namespace

TEST(apps_sha1_matches_the_python_ids) {
    CHECK_EQ(orbit::win::sha1_hex("abc"), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
}

TEST(startup_reads_switches_removes_and_undoes) {
    Sandbox sb;
    sb.set_string(L"HKCU", kRun, L"OrbitTestApp", L"\"C:\\Windows\\System32\\notepad.exe\" /x");
    sb.set_string(L"HKLM", kRun, L"AllUsersThing", L"%SystemRoot%\\System32\\cmd.exe /c exit", REG_EXPAND_SZ);
    write(sb.dir / L"StartupU" / L"test.bat", "@echo off\r\n");
    write(sb.dir / L"StartupU" / L"desktop.ini", "[.ShellClassInfo]\r\n");
    Json all = orbit::startup::read_entries();
    CHECK_EQ(all.size(), size_t(3));
    Json run = by_name(all, "OrbitTestApp");
    CHECK(!run.is_null());
    CHECK_EQ(run["source"], "Registry (you)");
    CHECK_EQ(run["target"], "C:\\Windows\\System32\\notepad.exe");
    CHECK_EQ(run["enabled"], true);
    CHECK_EQ(run["id"], orbit::win::sha1_hex("Registry (you)|OrbitTestApp").substr(0, 16));
    Json lm = by_name(all, "AllUsersThing");
    CHECK_EQ(lm["source"], "Registry (all users)");
    CHECK_EQ(orbit::fs::py_lower(orbit::fs::wide(lm["target"].get<std::string>())),
             orbit::fs::py_lower(orbit::fs::expandvars(L"%SystemRoot%\\System32\\cmd.exe")));
    Json bat = by_name(all, "test");
    CHECK_EQ(bat["kind"], "folder");
    CHECK_EQ(bat["source"], "Folder (you)");

    // off and on, exactly Task Manager's bytes
    orbit::startup::set_enabled(run, false);
    auto off = sb.get(L"HKCU", kApprovedRun, L"OrbitTestApp");
    CHECK_EQ(off.size(), size_t(12));
    CHECK(!off.empty() && off[0] == 3);
    CHECK_EQ(by_name(orbit::startup::read_entries(), "OrbitTestApp")["enabled"], false);
    // undo through the shared history format
    auto [ok, msg] = orbit::undo_history_worker({{"undo", {{"type", "startup"}, {"id", run["id"]}, {"enabled", true}}}});
    CHECK(ok);
    auto on = sb.get(L"HKCU", kApprovedRun, L"OrbitTestApp");
    CHECK(on.size() == 12 && on[0] == 2 && on[1] == 0 && on[11] == 0);
    CHECK_EQ(by_name(orbit::startup::read_entries(), "OrbitTestApp")["enabled"], true);

    // removed: backed up first, then put back
    Json undo = orbit::startup::remove(run);
    CHECK_EQ(undo["type"], "reg");
    const stdfs::path backup = orbit::fs::wide(undo["file"].get<std::string>());
    CHECK(stdfs::exists(backup) && backup.parent_path() == sb.dir / L"Backups");
    CHECK(sb.get(L"HKCU", kRun, L"OrbitTestApp").empty());
    auto [ok2, msg2] = orbit::undo_history_worker({{"undo", undo}});
    CHECK(ok2);
    auto back = sb.get(L"HKCU", kRun, L"OrbitTestApp");
    std::wstring restored(reinterpret_cast<const wchar_t*>(back.data()), back.size() / 2);
    CHECK(restored.find(L"notepad.exe\" /x") != std::wstring::npos);
}

TEST(startup_signatures) {
    auto signed_file = orbit::startup::verify_file(orbit::fs::expandvars(L"%SystemRoot%\\explorer.exe"));
    CHECK_EQ(signed_file["status"], "Signed");
    CHECK(signed_file["signer"].get<std::string>().find("Microsoft") != std::string::npos);
    Sandbox sb;
    write(sb.dir / L"fake.exe", "MZ this is not really a program");
    CHECK_EQ(orbit::startup::verify_file((sb.dir / L"fake.exe").wstring())["status"], "Not signed");
    CHECK_EQ(orbit::startup::verify_file((sb.dir / L"missing.exe").wstring())["status"], "File missing");
}

TEST(startup_impact_rules) {
    auto m = orbit::startup::parse_startup_info(
        "<?xml version=\"1.0\"?><S><P Name=\"C:\\A\\app.exe\"><CpuUsage Units=\"ms\">1500</CpuUsage>"
        "<DiskUsage Units=\"KB\">10</DiskUsage></P><P Name=\"C:\\B\\b.EXE\"><CpuUsage>100000</CpuUsage></P></S>");
    CHECK_EQ(m.size(), size_t(2));
    CHECK(m.count("c:\\a\\app.exe") && m["c:\\a\\app.exe"].cpu == 1.5 && m["c:\\a\\app.exe"].disk == 10240.0);
    CHECK(m.count("c:\\b\\b.exe") && m["c:\\b\\b.exe"].cpu == 0.1);
    orbit::startup::Usage hi{1.5, 0}, mid{0.3, 0}, lo{0.1, 1000};
    CHECK_EQ(orbit::startup::impact_level(&hi), "High");
    CHECK_EQ(orbit::startup::impact_level(&mid), "Medium");
    CHECK_EQ(orbit::startup::impact_level(&lo), "Low");
    CHECK_EQ(orbit::startup::impact_level(nullptr), "");
}

TEST(startup_delay_round_trip) {
    Sandbox sb;
    sb.set_string(L"HKCU", kRun, L"OrbitDelayTest", L"\"C:\\OrbitTest-missing\\nothing.exe\" --tray");
    Json e = by_name(orbit::startup::read_entries(), "OrbitDelayTest");
    CHECK(!e.is_null());
    try {
        orbit::startup::set_delay(e, 90);
    } catch (const std::exception& ex) {
        std::cerr << "  (skipped: Task Scheduler refused a test folder here: " << ex.what() << ")\n";
        return;
    }
    auto d = orbit::startup::delays();
    CHECK(d.count(e["id"].get<std::string>()) && d[e["id"].get<std::string>()] == 90);
    CHECK_EQ(by_name(orbit::startup::read_entries(), "OrbitDelayTest")["enabled"], false);   // its normal start is off
    orbit::startup::set_delay(e, 0);
    CHECK(orbit::startup::delays().empty());
    // tidy the test folder away
    orbit::win::com_thread();
    ITaskService* svc = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&svc)))) {
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(svc->Connect(v, v, v, v))) {
            ITaskFolder* root = nullptr;
            BSTR slash = SysAllocString(L"\\"), name = SysAllocString(L"OrbitTest");
            if (SUCCEEDED(svc->GetFolder(slash, &root))) {
                root->DeleteFolder(name, 0);
                root->Release();
            }
            SysFreeString(slash);
            SysFreeString(name);
        }
        svc->Release();
    }
}

TEST(uninstall_waits_for_the_uninstaller_and_its_helpers) {
    Sandbox sb;
    const std::wstring uk = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\OrbitDummy";
    sb.set_string(L"HKLM", uk, L"DisplayName", L"Orbit Dummy");
    const std::wstring full = L"HKCU\\" + sb.reg(L"HKLM", uk);
    // the "uninstaller" starts a helper and exits at once; the helper removes the entry 2 s later
    Json e = {{"id", "HKLM|256|OrbitDummy"}, {"subkey", "OrbitDummy"}, {"view", 256}, {"kind", "win32"}, {"guid", nullptr},
              {"quiet", ""},
              {"uninstall", orbit::fs::utf8(L"cmd.exe /c start \"\" /b cmd.exe /c \"ping -n 3 127.0.0.1 >nul & reg delete \"" + full +
                                            L"\" /f >nul\"")}};
    const auto t0 = std::chrono::steady_clock::now();
    Json r = orbit::uninstall::run_uninstall(e);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK_EQ(r["status"], "removed");
    CHECK(secs >= 1.5);
    // a restart-needed exit code is reported
    sb.set_string(L"HKLM", uk, L"DisplayName", L"Orbit Dummy");
    e["uninstall"] = orbit::fs::utf8(L"cmd.exe /c \"reg delete \"" + full + L"\" /f >nul & exit 3010\"");
    r = orbit::uninstall::run_uninstall(e);
    CHECK_EQ(r["status"], "removed");
    CHECK_EQ(r["detail"], "restart needed");
    CHECK_EQ(orbit::fs::utf8(orbit::uninstall::uninstall_command({{"guid", "{12345678-1234-1234-1234-123456789012}"}})),
             std::string("msiexec.exe /x {12345678-1234-1234-1234-123456789012} /qb /norestart"));
}

TEST(uninstall_sizes_icons_and_registry_leftovers) {
    Sandbox sb;
    write(sb.dir / L"App" / L"a.bin", std::string(3000, 'x'));
    write(sb.dir / L"App" / L"sub" / L"b.bin", std::string(5000, 'x'));
    Json progs = Json::array({{{"name", "App"}, {"location", orbit::fs::utf8((sb.dir / L"App").wstring())}, {"size_kb", 1}}});
    orbit::uninstall::measure_sizes(progs, nullptr);
    CHECK_EQ(progs[0]["size_kb"], 7);   // 8000 bytes
    const std::string explorer = orbit::fs::utf8(orbit::fs::expandvars(L"%SystemRoot%\\explorer.exe"));
    Json ic = orbit::uninstall::icon_source({{"icon", "\"" + explorer + "\",-100"}, {"name", "x"}, {"uninstall", ""}});
    CHECK(!ic.is_null() && ic["index"] == -100 && ic["kind"] == "own");
    CHECK(orbit::uninstall::icon_source({{"icon", "C:\\nope\\missing.exe"}, {"name", "x"}, {"uninstall", ""}}).is_null());

    sb.set_string(L"HKCU", L"Software\\OrbitTestPub\\App", L"Setting", L"1");
    Json undo = orbit::uninstall::remove_leftover({{"kind", "registry"}, {"path", "HKCU\\Software\\OrbitTestPub\\App"}});
    CHECK_EQ(undo["type"], "reg");
    CHECK(stdfs::path(orbit::fs::wide(undo["file"].get<std::string>())).parent_path() == sb.dir / L"Backups");
    CHECK(sb.get(L"HKCU", L"Software\\OrbitTestPub\\App", L"Setting").empty());
    CHECK(orbit::undo_history_worker({{"undo", undo}}).first);
    CHECK(!sb.get(L"HKCU", L"Software\\OrbitTestPub\\App", L"Setting").empty());
}

TEST(updates_programs_deep_search_and_runs) {
    Sandbox sb;
    auto fake = std::make_shared<FakeWinget>();
    fake->names["Zyq Tool"] = {"Zyq.Tool", "1.5", "Zyq Tool"};
    orbit::wg::set_backend(fake);
    Json r = orbit::updates::check_programs();
    CHECK_EQ(r["outdated"].size(), size_t(2));
    CHECK(r["outdated"][0]["status"] == "update" && r["outdated"][0]["selectable"] == true && r["outdated"][0]["id"] == "Pub.Alpha");
    CHECK(r["outdated"][1]["status"] == "manual" && r["outdated"][1]["selectable"] == false);
    CHECK(r["current"][0]["name"] == "Delta" && r["current"][1]["name"] == "gamma");   // sorted, case ignored
    CHECK(r["note"].get<std::string>().find("1 entry was cut short") != std::string::npos);

    int choco_calls = 0;
    orbit::http::set_fetcher([&](const std::string& url) -> std::string {
        ++choco_calls;
        if (url.find("Other%20App") != std::string::npos)
            return "<feed><entry><d:Title>Other App</d:Title><d:Version>3.1</d:Version><d:ProjectUrl>https://other.example/"
                   "</d:ProjectUrl><d:Authors>Other Corp</d:Authors><d:IsLatestVersion m:type=\"Edm.Boolean\">true</d:IsLatestVersion>"
                   "</entry></feed>";
        return "<feed></feed>";
    });
    Json untracked = Json::array({{{"name", "Zyq Tool 1.2 (x64)"}, {"installed", "1.2"}},
                                  {{"name", "Other App"}, {"installed", "3.0"}},
                                  {{"name", "Lonely Thing"}, {"installed", "1.0"}},
                                  {{"name", "Microsoft Visual C++ 2015"}, {"installed", "14.0"}}});
    Json progs = Json::array({{{"name", "Zyq Tool 1.2 (x64)"}, {"publisher", "Zyq Software Inc."}},
                              {{"name", "Other App"}, {"publisher", "Other Corp"}}});
    Json d = orbit::updates::deep_search(untracked, progs);
    CHECK_EQ(d["outdated"].size(), size_t(2));
    CHECK(d["outdated"][0]["id"] == "Zyq.Tool" && d["outdated"][0]["found"] == "winget" && d["outdated"][0]["cmd"][0] == "winget");
    CHECK(d["outdated"][1]["status"] == "manual" && d["outdated"][1]["url"] == "https://other.example/");
    CHECK_EQ(d["unchecked"].size(), size_t(1));
    CHECK(stdfs::exists(sb.dir / L"deep-search.json"));
    const int before = fake->lookups, choco_before = choco_calls;
    orbit::updates::deep_search(untracked, progs);   // a second look comes from the cache
    CHECK_EQ(fake->lookups, before);
    CHECK_EQ(choco_calls, choco_before);

    Json done = orbit::updates::run_update(d["outdated"][0], nullptr, nullptr);
    CHECK(done["ok"] == true && fake->installs.back() == "install Zyq.Tool");
    done = orbit::updates::run_update(r["outdated"][0], nullptr, nullptr);
    CHECK(done["ok"] == true && fake->installs.back() == "upgrade Pub.Alpha");
    done = orbit::updates::run_update({{"id", "Pub.Fails"}, {"cmd", nullptr}}, nullptr, nullptr);
    CHECK(done["ok"] == false && !done["reason"].get<std::string>().empty());
}

TEST(updates_helpers) {
    CHECK_EQ(orbit::updates::python_version_from_file({3, 12, 4150, 1013}), "3.12.4");
    CHECK_EQ(orbit::updates::python_version_from_file({3, 13, 121, 0}), "3.13.0-candidate");
    CHECK(orbit::updates::node_range_ok("^20.17.0 || >=22.9.0", "22.11.0"));
    CHECK(!orbit::updates::node_range_ok("^20.17.0 || >=22.9.0", "21.0.0"));
    CHECK(orbit::updates::node_range_ok("", "1.0.0"));
    CHECK_EQ(orbit::updates::clean_app_name("Foo Bar 2.3.1 (x64)"), "Foo Bar");
    CHECK(orbit::updates::same_maker("Zyq Software Inc.", "Zyq"));
    CHECK(!orbit::updates::same_maker("Nexus", "Other"));
    CHECK(orbit::updates::same_maker("Other Corp", "OtherCorp"));
}

TEST(move_bundle_plan_and_settings) {
    Sandbox sb;
    auto fake = std::make_shared<FakeWinget>();
    orbit::wg::set_backend(fake);
    const stdfs::path file = sb.dir / L"pc.orbit";
    Json b;
    try {
        b = orbit::move::export_bundle(file);
    } catch (const std::exception& ex) {
        orbit_test::fail(__FILE__, __LINE__, ex.what());
        return;
    }
    Json back = orbit::move::read_bundle(file);
    CHECK_EQ(back["format"], "orbit-move");
    CHECK_EQ(back["version"], 1);
    CHECK_EQ(back["apps"], b["apps"]);
    write(sb.dir / L"not.orbit", "{\"format\": \"something else\"}");
    bool threw = false;
    try {
        orbit::move::read_bundle(sb.dir / L"not.orbit");
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    Json plan = orbit::move::plan(
        {{"apps", Json::array({{{"name", "Alpha"}, {"id", "Pub.Alpha"}}, {{"name", "Zzz Not Here"}, {"id", "Pub.Zzz"}},
                               {{"name", "Manual Thing Orbit Test"}, {"id", ""}}})}});
    if (orbit::wg::winget_available()) CHECK_EQ(plan[0]["state"], "here");
    CHECK_EQ(plan[1]["state"], "install");
    CHECK_EQ(plan[2]["state"], "manual");
    Json s = orbit::move::apply_settings({{"settings", {{"profile", "theirs"}, {"theme", "dark"}}}}, {{"profile", "mine"}});
    CHECK(s["profile"] == "mine" && s["theme"] == "dark");
    CHECK(orbit::move::install("Pub.Alpha", "winget")["ok"] == true && fake->installs.back() == "install Pub.Alpha winget");
}
