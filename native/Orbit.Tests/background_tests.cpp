// Background tasks and self-update on fakes: the tasks' XML is checked by Task Scheduler without
// registering anything; the schedules go to an in-memory scheduler; releases come from canned
// answers; the unpacked update is a zip built here.
#include "test.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "orbit/background.h"
#include "orbit/fs.h"
#include "orbit/http.h"
#include "orbit/tasks.h"
#include "orbit/update.h"
#include "orbit/zip.h"

using orbit::Json;
namespace bg = orbit::background;
namespace up = orbit::update;

namespace {

struct FakeScheduler : bg::Scheduler {
    std::map<std::wstring, std::wstring> tasks;
    std::wstring exe = L"C:\\Orbit\\Orbit.exe";
    std::wstring read(const std::wstring& p) override { return tasks.count(p) ? tasks[p] : L""; }
    void write(const std::wstring& p, const std::wstring& x) override { tasks[p] = x; }
    void remove(const std::wstring& p) override { tasks.erase(p); }
    std::wstring self_exe() override { return exe; }
};

// A zip of stored entries (name -> bytes), as release.ps1's Compress-Archive would hold them.
std::string make_zip(const std::map<std::string, std::string>& files) {
    std::string out, central;
    auto u16 = [](std::string& s, unsigned v) { s += char(v & 0xff); s += char(v >> 8 & 0xff); };
    auto u32 = [](std::string& s, unsigned v) { for (int i = 0; i < 4; ++i) s += char(v >> (8 * i) & 0xff); };
    for (const auto& [name, data] : files) {
        const unsigned crc = orbit::zip::crc32(data), off = static_cast<unsigned>(out.size());
        u32(out, 0x04034b50); u16(out, 20); u16(out, 0); u16(out, 0); u16(out, 0); u16(out, 0);
        u32(out, crc); u32(out, static_cast<unsigned>(data.size())); u32(out, static_cast<unsigned>(data.size()));
        u16(out, static_cast<unsigned>(name.size())); u16(out, 0); out += name; out += data;
        u32(central, 0x02014b50); u16(central, 20); u16(central, 20); u16(central, 0); u16(central, 0); u16(central, 0); u16(central, 0);
        u32(central, crc); u32(central, static_cast<unsigned>(data.size())); u32(central, static_cast<unsigned>(data.size()));
        u16(central, static_cast<unsigned>(name.size())); u16(central, 0); u16(central, 0); u16(central, 0); u16(central, 0);
        u32(central, 0); u32(central, off); central += name;
    }
    const unsigned at = static_cast<unsigned>(out.size());
    out += central;
    u32(out, 0x06054b50); u16(out, 0); u16(out, 0); u16(out, static_cast<unsigned>(files.size())); u16(out, static_cast<unsigned>(files.size()));
    u32(out, static_cast<unsigned>(central.size())); u32(out, at); u16(out, 0);
    return out;
}

}  // namespace

TEST(background_task_xml_is_accepted) {
    for (bg::Job job : {bg::Job::Check, bg::Job::Autopilot})
        for (const auto& p : bg::plans(job)) {
            const std::wstring x = bg::task_xml(job, p.key, L"C:\\Program Files\\Orbit & Co\\Orbit.exe", L"2026-12-16");
            const std::string err = orbit::tasks::check_xml(x);
            if (!err.empty()) std::printf("    %s: %s\n", p.key.c_str(), err.c_str());
            CHECK(err.empty());
            CHECK_EQ(bg::plan_in(x), p.key);
            CHECK_EQ(bg::command_in(x), std::wstring(L"C:\\Program Files\\Orbit & Co\\Orbit.exe"));
            CHECK(x.find(L"HighestAvailable") != std::wstring::npos);
            CHECK(x.find(job == bg::Job::Check ? L"--scheduled-check" : L"--autopilot") != std::wstring::npos);
        }
    CHECK(bg::task_xml(bg::Job::Autopilot, "sun", L"x", L"2026-12-16").find(L"<RunOnlyIfIdle>true") != std::wstring::npos);
    CHECK(bg::task_xml(bg::Job::Check, "weekly", L"x", L"2026-12-16").find(L"<Monday />") != std::wstring::npos);
}

TEST(background_schedules_and_adopting_python_tasks) {
    auto fake = std::make_shared<FakeScheduler>();
    bg::set_scheduler(fake);
    CHECK_EQ(bg::schedule(bg::Job::Check), std::string());
    CHECK(bg::set_schedule(bg::Job::Check, "daily13").first);
    CHECK_EQ(bg::schedule(bg::Job::Check), std::string("daily13"));
    CHECK(!bg::set_schedule(bg::Job::Check, "hourly").first);
    CHECK(bg::set_schedule(bg::Job::Check, "").first);
    CHECK_EQ(bg::schedule(bg::Job::Check), std::string());
    // tasks the Python app made start pythonw.exe: taken over, plans kept
    fake->tasks[std::wstring(bg::kFolder) + bg::kAutopilotTask] =
        L"<Task><RegistrationInfo><Description>Autopilot, set in Orbit. plan:wed</Description></RegistrationInfo>"
        L"<Actions><Exec><Command>\"C:\\Python314\\pythonw.exe\"</Command><Arguments>x --autopilot</Arguments></Exec></Actions></Task>";
    CHECK_EQ(bg::adopt_tasks(), 1);
    const std::wstring now = fake->tasks[std::wstring(bg::kFolder) + bg::kAutopilotTask];
    CHECK_EQ(bg::command_in(now), fake->exe);
    CHECK_EQ(bg::plan_in(now), std::string("wed"));
    CHECK_EQ(bg::adopt_tasks(), 0);   // (already ours)
    // another copy of this Orbit that still exists: left alone
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    fake->tasks[std::wstring(bg::kFolder) + bg::kCheckTask] = bg::task_xml(bg::Job::Check, "weekly", self, L"2026-12-16");
    CHECK_EQ(bg::adopt_tasks(), 0);
    bg::set_scheduler(nullptr);
}

TEST(background_autopilot_report_lines) {
    const Json rep = {{"freed", 3LL << 30},
                      {"updates", Json::array({{{"name", "7-Zip"}}, {{"name", "Git"}}})},
                      {"installed", Json::array({"Git"})},
                      {"crash", {{"score", 64}, {"verdict", "Unstable"}}},
                      {"disks", Json::array({{{"name", "WD"}, {"health", "Healthy"}}, {{"name", "Old HDD"}, {"health", "Warning"}}})},
                      {"failed", Json::array()}};
    const auto lines = bg::summary_lines(rep);
    CHECK(lines.size() == 5);
    CHECK(lines[0].second == "3.0 GB of temp files, error reports and browser caches");
    CHECK(lines[1] == std::make_pair(std::string("Updated"), std::string("Git")));
    CHECK(lines[2] == std::make_pair(std::string("Updates waiting"), std::string("1: 7-Zip")));
    CHECK(lines[3].second == "64/100 · Unstable");
    CHECK(lines[4].second == "Old HDD reports a problem");
}

TEST(update_versions_notes_and_release) {
    CHECK(up::is_newer("2.0.1", "2.0.0"));
    CHECK(!up::is_newer("2.0.0", "2.0.0"));
    CHECK(up::is_newer("10.0", "9.9.9"));
    CHECK(!up::is_newer("2.1.0-rc.1", "2.1.0"));
    const auto notes = up::notes_lines("## What's new\n- **Faster** scans\n* [Orbit view](https://x) in 3D\r\n\n1. Fixes\n- four\n- five");
    CHECK(notes.size() == 4 && notes[0] == "Faster scans" && notes[1] == "Orbit view in 3D" && notes[2] == "Fixes");
    const std::string zipurl = "https://github.com/imsogene/ProDriverUpdater/releases/download/v2.1.0/Orbit-win-x64.zip";
    orbit::http::set_fetcher([&](const std::string& url) -> std::string {
        if (url == up::kApi)
            return Json{{"tag_name", "v2.1.0"}, {"name", "Orbit 2.1"}, {"body", "- Better"}, {"html_url", "https://github.com/x"},
                        {"assets", Json::array({{{"name", "Orbit-win-x64.zip"}, {"browser_download_url", zipurl}, {"size", 1234}},
                                                {{"name", "Orbit-win-x64.zip.sha256"}, {"browser_download_url", zipurl + ".sha256"}},
                                                {{"name", "Orbit.zip"}, {"browser_download_url", "https://evil.example/Orbit.zip"}}})}}
                .dump();
        throw orbit::http::Error("unexpected", 404);
    });
    const auto r = up::latest();
    orbit::http::set_fetcher(nullptr);
    CHECK_EQ(r.version, std::string("2.1.0"));
    CHECK_EQ(r.url, zipurl);
    CHECK_EQ(r.sha_url, zipurl + ".sha256");
    CHECK(r.size == 1234);
    CHECK(up::trusted_url(zipurl));
    CHECK(up::trusted_url("https://github.com/imsogene/Orbit/releases/download/v2/a.zip"));
    CHECK(!up::trusted_url("https://github.com/someone/ProDriverUpdater/releases/download/v2/a.zip"));
    bool refused = false;
    try {
        up::Release bad = r;
        bad.url = "https://evil.example/Orbit-win-x64.zip";
        up::download(bad, nullptr, nullptr);
    } catch (const up::Error& e) {
        refused = e.kind == "bad";
    }
    CHECK(refused);
}

TEST(update_unpacks_a_release_zip) {
    const auto dir = std::filesystem::temp_directory_path() / (L"orbit-unpack-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const auto zip = dir / L"Orbit-2.1.0.zip";
    {
        std::ofstream f(zip, std::ios::binary);
        f << make_zip({{"Orbit.exe", "MZ fake"}, {"OrbitUpdate.exe", "MZ"}, {"Assets/Maps/a.txt", "map"}});
    }
    const std::wstring got = up::unpack(zip.wstring());
    CHECK(std::filesystem::exists(std::filesystem::path(got) / L"Orbit.exe"));
    CHECK(std::filesystem::exists(std::filesystem::path(got) / L"Assets" / L"Maps" / L"a.txt"));
    // a zip without Orbit.exe, and one climbing out of its folder, are refused
    for (const auto& files : {std::map<std::string, std::string>{{"readme.txt", "x"}}, std::map<std::string, std::string>{{"../evil.exe", "x"}, {"Orbit.exe", "y"}}}) {
        {
            std::ofstream f(zip, std::ios::binary | std::ios::trunc);
            f << make_zip(files);
        }
        bool refused = false;
        try {
            up::unpack(zip.wstring());
        } catch (const up::Error& e) {
            refused = e.kind == "bad";
        }
        CHECK(refused);
    }
    CHECK(!std::filesystem::exists(dir / L"evil.exe"));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
