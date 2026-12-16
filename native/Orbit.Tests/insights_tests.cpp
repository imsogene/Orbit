// Insights on fakes: events from a fake source (no real log is read), privacy records under
// HKCU\Software\OrbitTest\<random>, and small dump files built by hand.
#include "test.h"

#include <windows.h>
#include <objbase.h>

#include <chrono>
#include <cstring>
#include <ctime>
#include <format>
#include <mutex>
#include <string>
#include <thread>

#include "orbit/dumps.h"
#include "orbit/fs.h"
#include "orbit/insights.h"
#include "orbit/winutil.h"
#include <map>

using orbit::Json;
namespace in = orbit::insights;

namespace {

double now_s() { return static_cast<double>(std::time(nullptr)); }

std::wstring iso(double t) {   // unix -> "2026-12-08T01:02:24.0000000Z"
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm g{};
    gmtime_s(&g, &tt);
    return std::format(L"{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.0000000Z", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec);
}

Json ev(int id, const std::wstring& provider, double t, const std::wstring& data, const std::string& message = "") {
    const std::wstring xml = L"<Event xmlns='http://schemas.microsoft.com/win/2004/08/events/event'><System><Provider Name='" + provider +
                             L"'/><EventID>" + std::to_wstring(id) + L"</EventID><TimeCreated SystemTime='" + iso(t) + L"'/></System>" + data +
                             L"</Event>";
    Json e = in::parse_event_xml(xml);
    if (!message.empty()) e["m"] = message;
    return e;
}

std::wstring named(std::initializer_list<std::pair<const wchar_t*, const wchar_t*>> kv) {
    std::wstring s = L"<EventData>";
    for (auto& [k, v] : kv) s += std::wstring(L"<Data Name='") + k + L"'>" + v + L"</Data>";
    return s + L"</EventData>";
}

std::string rand8() {
    GUID g;
    CoCreateGuid(&g);
    return std::format("{:08X}", g.Data1);
}

void set_qword(HKEY root, const std::wstring& path, const wchar_t* name, unsigned long long v) {
    HKEY k = nullptr;
    RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, nullptr);
    RegSetValueExW(k, name, 0, REG_QWORD, reinterpret_cast<const BYTE*>(&v), 8);
    RegCloseKey(k);
}

unsigned long long filetime(double unix) { return static_cast<unsigned long long>(unix * 1e7) + 116444736000000000ull; }

// A small (triage) kernel dump: three drivers, a stack, a stop code and its parameters.
std::string small_dump(std::uint32_t code, std::uint64_t p2, std::vector<std::uint64_t> stack) {
    std::string b(0x5100, '\0');
    auto put32 = [&](size_t at, std::uint32_t v) { std::memcpy(&b[at], &v, 4); };
    auto put64 = [&](size_t at, std::uint64_t v) { std::memcpy(&b[at], &v, 8); };
    std::memcpy(&b[0], "PAGEDU64", 8);
    put32(0x38, code);
    put64(0x40, 0xC0000005);
    put64(0x48, p2);
    put32(0xF98, 4);
    put64(0xFA8, filetime(1765000000.0));
    put32(0x2000 + 0x28, 0x5000);   // the stack
    put32(0x2000 + 0x2C, static_cast<std::uint32_t>(stack.size() * 8));
    put32(0x2000 + 0x30, 0x3000);   // the drivers
    put32(0x2000 + 0x34, 3);
    put32(0x2000 + 0x38, 0x4000);   // the names
    put32(0x2000 + 0x3C, 0x200);
    put64(0x2000 + 0x48, 0xFFFFF90000001000ull);
    const std::pair<const wchar_t*, std::uint64_t> ds[] = {
        {L"ntoskrnl.exe", 0xFFFFF80000000000ull}, {L"nvlddmkm.sys", 0xFFFFF80010000000ull}, {L"storport.sys", 0xFFFFF80020000000ull}};
    size_t pool = 0x4000;
    for (size_t i = 0; i < 3; ++i) {
        const size_t e = 0x3000 + i * 0xA0;   // (an entry size the reader has to find)
        put32(e, static_cast<std::uint32_t>(pool));
        put64(e + 8 + 0x30, ds[i].second);
        put32(e + 8 + 0x40, 0x1000000);
        const std::wstring n = ds[i].first;
        put32(pool, static_cast<std::uint32_t>(n.size()));
        std::memcpy(&b[pool + 4], n.data(), n.size() * 2);
        pool += 4 + n.size() * 2 + 2;
    }
    for (size_t i = 0; i < stack.size(); ++i) put64(0x5000 + i * 8, stack[i]);
    return b;
}

}  // namespace

TEST(insights_events_and_crash_rules) {
    const double now = now_s();
    std::mutex mu;
    in::set_event_source([&](const std::string& log, int, const std::vector<int>& ids, const std::string& provider, int, bool) {
        std::lock_guard g(mu);
        Json out = Json::array();
        if (log == "System" && provider.empty()) {
            out.push_back(ev(1001, L"Microsoft-Windows-WER-SystemErrorReporting", now - 7200,
                             named({{L"param1", L"0x0000003b (0x00000000c0000005, 0xfffff80012345678, 0x0, 0x0)"},
                                    {L"param2", L"C:\\WINDOWS\\Minidump\\121626-1-01.dmp"}})));
            out.push_back(ev(41, L"Microsoft-Windows-Kernel-Power", now - 7200 + 30, named({{L"BugcheckCode", L"59"}})));   // the same one
            out.push_back(ev(41, L"Microsoft-Windows-Kernel-Power", now - 5 * 86400,
                             named({{L"BugcheckCode", L"0"}, {L"PowerButtonTimestamp", L"133800000000000000"}})));
        } else if (provider == "Microsoft-Windows-WHEA-Logger") {
            for (int i = 0; i < 3; ++i)
                out.push_back(ev(19, L"Microsoft-Windows-WHEA-Logger", now - 86400.0 * (i + 1), named({{L"ErrorSource", L"1"}}),
                                 "A corrected hardware error has occurred.\r\nComponent: Processor Core\r\nAPIC ID: 8\r\n"));
        } else if (log == "Application") {
            CHECK((ids == std::vector<int>{1000, 1002}));
            for (int i = 0; i < 5; ++i)
                out.push_back(ev(1000, L"Application Error", now - 3600.0 * (i + 1),
                                 named({{L"AppName", L"Game.exe"}, {L"ModuleName", L"nvwgf2umx.dll"}, {L"ExceptionCode", L"c0000005"}})));
            for (const wchar_t* app : {L"A.exe", L"B.exe", L"C.exe"})
                out.push_back(ev(1000, L"Application Error", now - 40000, named({{L"AppName", app}, {L"ModuleName", L"ntdll.dll"}})));
            out.push_back(ev(1002, L"Application Hang", now - 50000, L"<EventData><Data>Slow.exe</Data><Data>1.0</Data></EventData>"));
            out.push_back(ev(1000, L"Some Other Provider", now - 100, named({{L"AppName", L"Ignored.exe"}})));
        }
        return out;
    });
    Json r = in::scan_crashes(90, nullptr, now);
    in::set_event_source(nullptr);
    const Json& f = r["found"];
    std::map<std::string, Json> by;
    for (auto& x : f) by[x["key"].get<std::string>()] = x;
    CHECK_EQ(f[0]["kind"], "pattern");   // the hardware errors and many programs: the verdict comes first
    CHECK(by.count("bsod:3B"));
    CHECK_EQ(by["bsod:3B"]["count"], 1);   // Kernel-Power's copy of it isn't listed again
    CHECK_EQ(by["bsod:3B"]["dump"], "C:\\WINDOWS\\Minidump\\121626-1-01.dmp");
    CHECK_EQ(by["bsod:3B"]["title"], "Blue screen: SYSTEM_SERVICE_EXCEPTION");
    CHECK_EQ(by["restart"]["why"], "The power button was held down to turn the PC off.");
    CHECK_EQ(by["whea:Processor Core:8:False"]["title"], "CPU core (APIC ID 8) reported corrected hardware errors");
    CHECK_EQ(by["whea:Processor Core:8:False"]["count"], 3);
    CHECK_EQ(by["app:game.exe:False"]["severity"], "medium");
    CHECK_EQ(by["app:game.exe:False"]["why"], "It crashed inside the graphics driver (nvwgf2umx.dll).");
    CHECK_EQ(by["app:game.exe:False"]["advice"], "Update the graphics driver on the Drivers page.");
    CHECK_EQ(by["app:slow.exe:True"]["title"], "Slow.exe stopped responding");   // (named from its first value)
    CHECK(!by.count("app:ignored.exe:False"));
    const Json& s = r["summary"];
    CHECK_EQ(s["score"], 100 - 15 - 6 - 9 - 9);
    CHECK_EQ(s["verdict"], "Your PC looks unstable, not just one program");
    CHECK(r["daily"].size() >= 3);
    for (size_t i = 2; i < f.size(); ++i) CHECK(f[i - 1]["when"].get<double>() >= f[i]["when"].get<double>());   // newest first
    // bugcheck words
    CHECK_EQ(in::bugcheck_text(0x0A).second, "A driver touched memory it shouldn't have.");   // (Python's table has 0xA twice: the last wins)
    CHECK_EQ(in::bugcheck_text(0x999).first, "Stop code 0x999");
    CHECK_EQ(in::parse_int(" 0x1F ", 0), 31);
    CHECK_EQ(in::parse_int("12abc", -1), -1);
}

TEST(insights_boot_story) {
    const double now = now_s();
    in::set_event_source([&](const std::string&, int, const std::vector<int>&, const std::string&, int, bool) {
        Json out = Json::array();
        out.push_back(ev(100, L"Microsoft-Windows-Diagnostics-Performance", now - 100,
                         named({{L"BootTime", L"30000"}, {L"MainPathBootTime", L"20000"}, {L"BootPostBootTime", L"10000"}, {L"IsDegradation", L"true"}})));
        out.push_back(ev(101, L"Microsoft-Windows-Diagnostics-Performance", now - 110, named({{L"FriendlyName", L"Slow App"}, {L"DegradationTime", L"5000"}})));
        out.push_back(ev(100, L"Microsoft-Windows-Diagnostics-Performance", now - 86400, named({{L"BootTime", L"20000"}})));
        out.push_back(ev(101, L"Microsoft-Windows-Diagnostics-Performance", now - 86410, named({{L"FriendlyName", L"slow app"}, {L"TotalTime", L"3000"}})));
        return out;
    });
    Json b = in::scan_boot();
    CHECK_EQ(b["boots"].size(), size_t(2));
    CHECK_EQ(b["boots"][0]["total_s"], 30.0);
    CHECK(b["boots"][0]["degraded"].get<bool>());
    CHECK_EQ(b["slow"].size(), size_t(1));   // the same name, any case
    CHECK_EQ(b["slow"][0]["boots"], 2);
    CHECK_EQ(b["slow"][0]["avg_s"], 4.0);
    Json sum = in::boot_summary(b["boots"]);
    CHECK_EQ(sum["last"], 30.0);
    CHECK_EQ(sum["best"], 20.0);
    CHECK_EQ(sum["trend"], 10.0);
    in::set_event_source([](const std::string&, int, const std::vector<int>&, const std::string&, int, bool) { return Json::array(); });
    bool needs = false;
    try {
        in::scan_boot();
    } catch (const in::NeedsAdmin&) {
        needs = true;
    }
    CHECK(needs || orbit::win::is_admin());   // (without administrator rights, nothing readable means that)
    in::set_event_source(nullptr);
}

TEST(insights_privacy_radar_and_live_watch) {
    const std::wstring prefix = L"Software\\OrbitTest\\" + orbit::fs::wide(rand8());
    const std::wstring cs = prefix + L"\\Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";
    const double now = now_s();
    set_qword(HKEY_CURRENT_USER, cs + L"\\webcam\\Microsoft.WindowsCamera_8wekyb3d8bbwe", L"LastUsedTimeStart", filetime(now - 7200));
    set_qword(HKEY_CURRENT_USER, cs + L"\\webcam\\Microsoft.WindowsCamera_8wekyb3d8bbwe", L"LastUsedTimeStop", filetime(now - 7000));
    set_qword(HKEY_CURRENT_USER, cs + L"\\microphone\\NonPackaged\\C:#Apps#zoom.exe", L"LastUsedTimeStart", filetime(now - 60));
    set_qword(HKEY_CURRENT_USER, cs + L"\\microphone\\NonPackaged\\C:#Apps#zoom.exe", L"LastUsedTimeStop", 0);
    Json uses = in::scan_privacy(nullptr, prefix);
    CHECK_EQ(uses.size(), size_t(2));
    CHECK_EQ(uses[0]["app"], "Zoom");   // newest first
    CHECK(uses[0]["live"].get<bool>());
    CHECK_EQ(uses[0]["path"], "C:\\Apps\\zoom.exe");
    CHECK_EQ(uses[1]["app"], "Camera");
    CHECK(!uses[1]["live"].get<bool>());
    CHECK_EQ(in::duration_text(uses[1]["start"].get<double>(), uses[1]["stop"].get<double>()), "3 min");
    CHECK_EQ(in::packaged_label("Contoso.SuperRecorderApp_abc"), "Super Recorder App");
    CHECK_EQ(in::exe_pretty(L"MyGameClient-Win64-Shipping.exe"), "MyGame");

    std::mutex mu;
    std::vector<std::string> seen;
    {
        in::PrivacyWatch watch([&](const Json& u) {
            std::lock_guard g(mu);
            seen.push_back(u["app"].get<std::string>());
        }, prefix);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        set_qword(HKEY_CURRENT_USER, cs + L"\\microphone\\NonPackaged\\C:#Apps#discord.exe", L"LastUsedTimeStart", filetime(now_s()));
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard g(mu);
            if (!seen.empty()) break;
        }
    }
    CHECK((seen == std::vector<std::string>{"Discord"}));   // Zoom was already live: not news
    RegDeleteTreeW(HKEY_CURRENT_USER, prefix.c_str());
}

TEST(insights_timeline_and_words) {
    const double now = now_s();
    std::tm lt{};
    const std::time_t tt = static_cast<std::time_t>(now);
    localtime_s(&lt, &tt);
    const std::string today = std::format("{:04}-{:02}-{:02}", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    Json t = in::timeline({{today, {{"bsod", 1}, {"app", 2}}}}, {{today, 3.5}}, 90, now);
    CHECK_EQ(t.size(), size_t(90));
    CHECK_EQ(t.back()["date"], today);
    CHECK_EQ(t.back()["index"], 3.5);
    CHECK_EQ(t.back()["bsod"], 1);
    CHECK(t.front()["index"].is_null());
    CHECK_EQ(in::ago(now - 30, now), "just now");
    CHECK_EQ(in::ago(now - 3700, now), "1 hour ago");
    CHECK_EQ(in::ago(now - 86400.0 * 10, now), "10 days ago");
    CHECK_EQ(in::duration_text(now - 3720, now - 1, now), "1 h 1 min");
    CHECK_EQ(in::privacy_settings_uri("webcam"), "ms-settings:privacy-webcam");
}

TEST(dumps_name_the_driver) {
    namespace dm = orbit::dumps;
    Json a = dm::parse(small_dump(0x3B, 0xFFFFF80010001234ull, {}));
    CHECK(a["ok"].get<bool>());
    CHECK_EQ(a["code"], 0x3B);
    CHECK_EQ(a["kind"], "small");
    CHECK_EQ(a["drivers"], 3);
    CHECK_EQ(a["driver"]["name"], "nvlddmkm.sys");
    CHECK_EQ(a["by"], "parameter");
    CHECK_EQ(a["time"], 1765000000.0);
    // a stop code with no address: the first non-kernel driver on the stack
    Json b = dm::parse(small_dump(0x133, 0, {0x1234, 0xFFFFF80000005000ull, 0xFFFFF80020000100ull, 0xFFFFF80010000100ull}));
    CHECK_EQ(b["driver"]["name"], "storport.sys");
    CHECK_EQ(b["by"], "stack");
    // an address in the kernel itself: look on the stack instead
    Json c = dm::parse(small_dump(0x3B, 0xFFFFF80000001234ull, {0xFFFFF80010000200ull}));
    CHECK_EQ(c["driver"]["name"], "nvlddmkm.sys");
    CHECK_EQ(c["by"], "stack");
    // damaged: the driver list doesn't add up, so no guess
    std::string broken = small_dump(0x3B, 0xFFFFF80010001234ull, {});
    std::memset(&broken[0x4000], 0xFF, 8);
    Json d = dm::parse(broken);
    CHECK(d["ok"].get<bool>());
    CHECK(d["driver"].is_null());
    CHECK(!dm::parse("MDMP not a kernel dump")["ok"].get<bool>());
    Json list = Json::array({a, b});
    list[0]["path"] = "C:\\WINDOWS\\Minidump\\x.dmp";
    CHECK_EQ(dm::match(list, 0x3B, 1765000000.0 + 300, "")["driver"]["name"], "nvlddmkm.sys");
    CHECK(dm::match(list, 0x3B, 1765000000.0 + 5000, "").is_null());
    CHECK_EQ(dm::match(list, 0x3B, 0, "c:\\windows\\minidump\\X.DMP")["code"], 0x3B);
}
