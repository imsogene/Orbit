// Orbit.Core on the real system, in a scratch folder: running programs (only harmless built-in
// commands), the crash log, history writes and the safe settings write. Nothing outside the scratch
// folder is touched.
#include "test.h"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "orbit/app_info.h"
#include "orbit/crash_log.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/process.h"
#include "orbit/settings.h"
#include "orbit/json.h"

#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// A fresh folder, with DRIVER_UPDATER_SETTINGS pointing into it for the test's length.
struct Scratch {
    fs::path dir;
    std::wstring old;
    bool had = false;
    Scratch() {
        wchar_t tmp[MAX_PATH + 1]{};
        ::GetTempPathW(MAX_PATH + 1, tmp);
        dir = fs::path(tmp) / (L"orbit-test-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                               std::to_wstring(::GetTickCount64()));
        fs::create_directories(dir);
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v) {
            had = true;
            old = v;
            std::free(v);
        }
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
    }
    ~Scratch() {
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", had ? old.c_str() : L"");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::string read_all(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

TEST(run_cmd_output_and_exit_code) {
    const auto r = orbit::run_cmd({"cmd", "/c", "echo hello& echo oops 1>&2& exit /b 3"});
    CHECK_EQ(r.exit_code, 3u);
    CHECK_EQ(r.out, std::string("hello\n"));          // \r\n became \n, as Python's text mode
    CHECK_EQ(r.err, std::string("oops \n"));
}

TEST(run_cmd_unicode_output) {
    // PowerShell writing UTF-8 bytes: decoded as UTF-8, like the Python app.
    const auto r = orbit::run_cmd({"powershell", "-NoProfile", "-Command",
                                   "[Console]::OutputEncoding=[Text.Encoding]::UTF8; [Console]::Out.Write('caf' + [char]0xE9 + ' ' + [char]0x65E5)"},
                                  60s);
    CHECK_EQ(r.exit_code, 0u);
    CHECK_EQ(r.out, std::string("caf\xC3\xA9 \xE6\x97\xA5"));
}

TEST(run_cmd_arguments_with_spaces_and_quotes) {
    // Python reads its arguments with the usual Windows rules (the ones list2cmdline writes for).
    const std::vector<std::string> args = {"a b", "say \"hi\"", "", "back\\slash\\", "tab\there", "\xC3\xA9"};
    std::vector<std::string> cmd = {"py", "-3.14", "-c", "import sys, json; print(json.dumps(sys.argv[1:]))"};
    cmd.insert(cmd.end(), args.begin(), args.end());
    const auto r = orbit::run_cmd(cmd, 60s);
    CHECK_EQ(r.exit_code, 0u);
    CHECK(orbit::Json::parse(r.out) == orbit::Json(args));
}

TEST(run_cmd_missing_program) {
    bool threw = false;
    try {
        orbit::run_cmd({"orbit-no-such-program-xyz"});
    } catch (const orbit::CommandNotFound&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(run_cmd_timeout_stops_it) {
    const auto start = std::chrono::steady_clock::now();
    bool threw = false;
    try {
        orbit::run_cmd({"powershell", "-NoProfile", "-Command", "Start-Sleep -Seconds 30"}, 1500ms);
    } catch (const orbit::CommandTimeout&) {
        threw = true;
    }
    const auto took = std::chrono::steady_clock::now() - start;
    CHECK(threw);
    CHECK(took < 10s);
}

TEST(crash_log_format_and_trim) {
    Scratch s;
    orbit::write_crash_log("a test", "first line\nsecond line");
    const auto path = orbit::crash_log_path();
    CHECK_EQ(path.parent_path(), s.dir);
    const auto text = read_all(path);
    CHECK(text.rfind("---- ", 0) == 0);
    const std::wstring_view v = orbit::kAppVersion;   // (whatever the version is now)
    CHECK(text.find("  version " + orbit::fs::utf8(std::wstring(v)) + "  during a test\r\nfirst line\r\nsecond line\r\n") != std::string::npos);
    // Past 512 KB, the newest half is kept.
    {
        std::ofstream big(path, std::ios::binary | std::ios::app);
        const std::string chunk(1024, 'x');
        for (int i = 0; i < 600; ++i) big.write(chunk.data(), chunk.size());
    }
    orbit::write_crash_log("after trim", "end");
    const auto size = fs::file_size(path);
    CHECK(size < 300 * 1024);
    CHECK(read_all(path).find("during after trim\r\nend\r\n") != std::string::npos);
}

TEST(history_add_and_undo) {
    Scratch s;
    CHECK(orbit::load_history().empty());
    orbit::add_history("Cleaned 3 files", "1.2 MB", "clean", orbit::Json{{"type", "recycle"}, {"paths", {"C:\\x"}}});
    orbit::add_history("Second", "", "other");
    auto h = orbit::load_history();
    CHECK_EQ(h.size(), 2u);
    CHECK_EQ(h[0]["title"].get<std::string>(), std::string("Cleaned 3 files"));
    CHECK(h[0]["undo"].is_object());
    CHECK(h[1]["undo"].is_null());
    CHECK(!h[0]["undone"].get<bool>());
    orbit::mark_history_undone(h[0]["t"].get<double>());
    h = orbit::load_history();
    CHECK(h[0]["undone"].get<bool>());
    CHECK(!h[1]["undone"].get<bool>());
    // At most 300 kept, newest last.
    for (int i = 0; i < 305; ++i) orbit::add_history("n" + std::to_string(i));
    h = orbit::load_history();
    CHECK_EQ(h.size(), 300u);
    CHECK_EQ(h[299]["title"].get<std::string>(), std::string("n304"));
}

TEST(settings_save_and_load_back) {
    Scratch s;
    auto data = orbit::load_settings();
    CHECK_EQ(data["theme"].get<std::string>(), std::string("dark"));   // no file: the defaults
    data["theme"] = "light";
    data["skip"] = orbit::Json{{"Programs", {{"Git.Git", "2.41.0"}}}};   // (keys in the loader's order)
    data["appearance"] = "system";
    CHECK(orbit::save_settings(data));
    CHECK(!fs::exists(s.dir / L"settings.json.tmp"));
    const auto back = orbit::load_settings();
    CHECK(orbit::json_identical(back, data));
    CHECK_EQ(read_all(s.dir / L"settings.json"), orbit::dump_json_like_python(data));
}
