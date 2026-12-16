// The Optimize engines on a fake PC: a temp folder tree (with a hard link and a junction), a synthetic
// MFT record, registry fixes under HKCU\Software\OrbitTest\<random> only, a temp thumbnail folder, and a
// fake power layer. Nothing is shut down, put to sleep, or changed outside those places.
#include "test.h"

#include <windows.h>
#include <objbase.h>
#include <sddl.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "orbit/analyze.h"
#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/maintenance.h"
#include "orbit/power.h"
#include "orbit/process.h"
#include "orbit/registry_clean.h"
#include "orbit/undo.h"

namespace stdfs = std::filesystem;
using orbit::Json;

namespace {

std::wstring rand8() {
    GUID g;
    CoCreateGuid(&g);
    wchar_t gs[64];
    StringFromGUID2(g, gs, 64);
    return std::wstring(gs).substr(1, 8);
}

struct Scratch {
    stdfs::path dir;
    std::wstring old_settings;
    Scratch() {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        dir = stdfs::path(tmp) / (L"orbit-optimize-test-" + rand8());
        stdfs::create_directories(dir);
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v) old_settings = v;
        free(v);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
    }
    ~Scratch() {
        orbit::power::set_sys(nullptr);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", old_settings.c_str());
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
};

void write(const stdfs::path& p, size_t bytes) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << std::string(bytes, 'x');
}

std::uint32_t kid_named(const orbit::analyze::Tree& t, std::uint32_t node, const std::wstring& name) {
    for (auto k : t.nodes[node].kids)
        if (t.nodes[k].name == name) return k;
    return UINT32_MAX;
}

// A 1024-byte FILE record built by hand: a Win32 name, a DOS name, and non-resident data.
std::vector<std::uint8_t> mft_record(bool dir, const std::wstring& name, std::uint64_t parent, std::uint64_t size, std::uint64_t alloc) {
    std::vector<std::uint8_t> r(1024, 0);
    auto put16 = [&](size_t at, std::uint16_t v) { std::memcpy(&r[at], &v, 2); };
    auto put32 = [&](size_t at, std::uint32_t v) { std::memcpy(&r[at], &v, 4); };
    auto put64 = [&](size_t at, std::uint64_t v) { std::memcpy(&r[at], &v, 8); };
    std::memcpy(r.data(), "FILE", 4);
    put16(4, 48);   // update sequence array at 48, 3 entries (1024 / 512 + 1)
    put16(6, 3);
    put16(20, 56);   // first attribute
    put16(22, static_cast<std::uint16_t>(1 | (dir ? 2 : 0)));
    size_t at = 56;
    auto name_attr = [&](const std::wstring& n, std::uint8_t ns) {
        const std::uint32_t vlen = 66 + static_cast<std::uint32_t>(n.size()) * 2, len = (24 + vlen + 7) & ~7u;
        put32(at, 0x30);
        put32(at + 4, len);
        put32(at + 16, vlen);
        put16(at + 20, 24);
        put64(at + 24, parent | (std::uint64_t(3) << 48));
        r[at + 24 + 64] = static_cast<std::uint8_t>(n.size());
        r[at + 24 + 65] = ns;
        std::memcpy(&r[at + 24 + 66], n.data(), n.size() * 2);
        at += len;
    };
    name_attr(L"SHORT~1.TXT", 2);   // the DOS name: not a name of its own
    name_attr(name, 1);
    put32(at, 0x80);   // non-resident $DATA
    put32(at + 4, 72);
    r[at + 8] = 1;
    put16(at + 32, 64);
    put64(at + 40, alloc);
    put64(at + 48, size);
    at += 72;
    put32(at, 0xFFFFFFFF);
    put32(24, static_cast<std::uint32_t>(at + 8));
    put32(28, 1024);
    put16(48, 0x0007);   // the sequence number; each 512-byte stride ends with it, the real bytes kept in the array
    for (int i = 1; i <= 2; ++i) {
        const size_t end = static_cast<size_t>(i) * 512 - 2;
        r[48 + i * 2] = r[end];
        r[48 + i * 2 + 1] = r[end + 1];
        put16(end, 0x0007);
    }
    return r;
}

// The test registry key and helpers
struct TestKey {
    std::wstring key = L"Software\\OrbitTest\\" + rand8();
    ~TestKey() { RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()); }
    HKEY make(const std::wstring& sub) const {
        HKEY k = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, (key + sub).c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, nullptr);
        return k;
    }
    void set_sz(const std::wstring& sub, const std::wstring& name, const std::wstring& v, DWORD type = REG_SZ) const {
        HKEY k = make(sub);
        RegSetValueExW(k, name.c_str(), 0, type, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * 2));
        RegCloseKey(k);
    }
    bool has_value(const std::wstring& sub, const std::wstring& name) const {
        return RegGetValueW(HKEY_CURRENT_USER, (key + sub).c_str(), name.c_str(), RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    }
    bool has_key(const std::wstring& sub) const {
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, (key + sub).c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
        RegCloseKey(k);
        return true;
    }
    Json issue(const std::wstring& sub, const Json& value, const std::string& group, const std::string& title) const {
        const std::string path = orbit::fs::utf8(key + sub);
        return {{"cat", "mui"}, {"hive", "HKCU"}, {"path", path}, {"value", value}, {"title", title}, {"why", "test"}, {"target", nullptr},
                {"recheck", nullptr}, {"kind", "Obsolete cache"}, {"group", group}, {"service", nullptr},
                {"id", "hkey_current_user\\" + path + "|" + (value.is_null() ? "" : "=" + value.get<std::string>())}};
    }
};

class FakePower final : public orbit::power::System {
public:
    std::vector<std::string> calls;
    std::wstring xml;
    bool hibernate = true;
    std::pair<bool, std::string> start_timer(bool restart, long long seconds, const std::wstring&) override {
        calls.push_back(std::string(restart ? "restart " : "shutdown ") + std::to_string(seconds));
        return {true, ""};
    }
    std::pair<bool, std::string> abort_timer() override {
        calls.push_back("abort");
        return {true, "no shutdown was pending"};
    }
    std::pair<bool, std::string> add_task(const std::wstring& x) override {
        calls.push_back("task");
        xml = x;
        return {true, ""};
    }
    void remove_task() override { calls.push_back("untask"); }
    bool can_hibernate() override { return hibernate; }
    std::wstring self_exe() override { return L"C:\\Apps\\Orbit & Co\\Orbit.exe"; }
};

}  // namespace

TEST(analyze_walk_counts_links_once_and_skips_junctions) {
    Scratch s;
    const stdfs::path root = s.dir / L"tree";
    write(root / L"a.bin", 1000);
    write(root / L"sub" / L"b.bin", 5000);
    write(root / L"sub" / L"c.mp4", 3000);
    write(root / L"sub" / L"deep" / L"d.zip", 200);
    CHECK(CreateHardLinkW((root / L"sub" / L"b-link.bin").c_str(), (root / L"sub" / L"b.bin").c_str(), nullptr));
    auto r = orbit::run_cmd({"cmd", "/c", "mklink", "/J", orbit::fs::utf8((root / L"J").wstring()), orbit::fs::utf8((root / L"sub").wstring())});
    CHECK_EQ(r.exit_code, 0u);
    std::atomic<bool> cancel{false};
    for (unsigned threads : {1u, 4u}) {
        auto t = orbit::analyze::walk(root.wstring(), &cancel, nullptr, threads);
        CHECK_EQ(t->method, "walk");
        CHECK_EQ(t->size, 9200u);              // b.bin once, nothing through the junction
        CHECK_EQ(t->files, 4u);
        CHECK_EQ(t->hardlinks, 1u);
        CHECK_EQ(t->hardlink_bytes, 5000u);
        CHECK(t->alloc >= t->size);
        const auto sub = kid_named(*t, 0, L"sub");
        CHECK(sub != UINT32_MAX);
        CHECK(kid_named(*t, 0, L"J") == UINT32_MAX);
        CHECK_EQ(t->nodes[0].kids[0], sub);    // biggest first
        CHECK_EQ(t->nodes[sub].size, 8200u);
        CHECK_EQ(t->nodes[sub].all_files, 3u);
        CHECK(t->nodes[sub].files[0].size == 5000u);
        CHECK_EQ(orbit::analyze::path_of(*t, kid_named(*t, sub, L"deep")), (root / L"sub" / L"deep").wstring());
        CHECK_EQ(t->types["Videos"].size, 3000u);
        CHECK_EQ(t->types["Archives"].files, 1u);
        CHECK(!t->largest.empty() && t->largest[0].size == 5000u);
        orbit::analyze::remove_file(*t, sub, L"c.mp4");
        CHECK_EQ(t->size, 6200u);
        orbit::analyze::remove_node(*t, sub);
        CHECK_EQ(t->size, 1000u);
        CHECK_EQ(t->files, 1u);
        CHECK(t->largest.size() == 1);
    }
    cancel = true;
    bool stopped = false;
    try {
        orbit::analyze::walk(root.wstring(), &cancel, nullptr);
    } catch (const orbit::analyze::Cancelled&) {
        stopped = true;
    }
    CHECK(stopped);
    CHECK_EQ(orbit::analyze::file_type(L"PAGEFILE.SYS"), "System");
    CHECK_EQ(orbit::analyze::file_type(L"movie.MKV"), "Videos");
    CHECK_EQ(orbit::analyze::file_type(L"noext"), "Other");
}

TEST(analyze_reads_an_mft_record) {
    auto rec = mft_record(false, L"report.docx", 5, 5000, 8192);
    orbit::analyze::MftRecord m;
    CHECK(orbit::analyze::parse_mft_record(rec.data(), 1024, 512, m));
    CHECK(m.in_use && m.base && !m.directory);
    CHECK_EQ(m.names.size(), size_t(1));   // the DOS name isn't counted
    CHECK(m.names[0].name == L"report.docx");
    CHECK_EQ(m.names[0].parent, 5u);       // (the sequence number is dropped)
    CHECK(m.has_data && m.size == 5000 && m.alloc == 8192);
    auto bad = mft_record(true, L"Folder", 5, 0, 0);
    bad[510] ^= 0xFF;                      // a torn write: the stride no longer ends with the sequence number
    CHECK(!orbit::analyze::parse_mft_record(bad.data(), 1024, 512, m));
    std::vector<std::uint8_t> junk(1024, 0);
    CHECK(!orbit::analyze::parse_mft_record(junk.data(), 1024, 512, m));
}

TEST(registry_rules_helpers) {
    namespace rc = orbit::regclean;
    Scratch s;
    write(s.dir / L"here.exe", 10);
    const std::wstring here = (s.dir / L"here.exe").wstring(), gone = (s.dir / L"gone.exe").wstring();
    const auto fixed = GetDriveTypeW((s.dir.root_path()).c_str()) == DRIVE_FIXED;
    CHECK_EQ(rc::path_state(here), "ok");
    CHECK_EQ(rc::path_state(gone), fixed ? "missing" : "unknown");
    CHECK_EQ(rc::path_state(L"\"" + gone + L"\""), fixed ? "missing" : "unknown");
    CHECK_EQ(rc::path_state(L"%NOPE_ORBIT%\\x.exe"), "unknown");
    CHECK_EQ(rc::path_state(L"relative\\x.exe"), "unknown");
    CHECK_EQ(rc::path_state(L"C:\\Windows\\orbit-gone.exe"), "unknown");   // Windows' own: never judged
    CHECK(rc::command_target(L"\"C:\\Program Files\\A B\\app.exe\" --x") == std::wstring(L"C:\\Program Files\\A B\\app.exe"));
    CHECK(rc::command_target(L"C:\\Tools\\run.bat arg") == std::wstring(L"C:\\Tools\\run.bat"));
    CHECK(rc::command_target(L"rundll32.exe C:\\X\\lib.dll,Entry") == std::nullopt);   // (no folder: through PATH)
    CHECK(rc::command_target(L"C:\\Windows\\System32\\rundll32.exe C:\\X\\lib.dll,Entry") == std::wstring(L"C:\\X\\lib.dll"));
    CHECK(rc::command_target(L"C:\\Windows\\System32\\cmd.exe /c x") == std::nullopt);
    CHECK(rc::command_target(L"notepad.exe %1") == std::nullopt);
    CHECK(rc::norm_guid(L"{0a1b2c3d-1111-2222-3333-444455556666}") == std::wstring(L"{0A1B2C3D-1111-2222-3333-444455556666}"));
    CHECK(!rc::norm_guid(L"not-a-guid"));
    CHECK(rc::windows_type(L"txtfile") && rc::windows_type(L"Microsoft.Photos.X") && !rc::windows_type(L"VLC.mp4"));
    CHECK_EQ(rc::rules().size(), size_t(15));
}

TEST(registry_backup_round_trip_and_fixes_in_transactions) {
    namespace rc = orbit::regclean;
    Scratch s;
    TestKey t;
    // every kind of value, saved and put back exactly
    t.set_sz(L"\\All", L"", L"default \"quoted\" C:\\path");
    t.set_sz(L"\\All", L"Expand", L"%TEMP%\\x", REG_EXPAND_SZ);
    {
        HKEY k = t.make(L"\\All\\Sub");
        DWORD d = 0xDEADBEEF;
        RegSetValueExW(k, L"D", 0, REG_DWORD, reinterpret_cast<BYTE*>(&d), 4);
        unsigned long long q = 0x0102030405060708ull;
        RegSetValueExW(k, L"Q", 0, REG_QWORD, reinterpret_cast<BYTE*>(&q), 8);
        const wchar_t multi[] = L"one\0two\0";
        RegSetValueExW(k, L"M", 0, REG_MULTI_SZ, reinterpret_cast<const BYTE*>(multi), sizeof multi);
        std::vector<BYTE> bin(100);
        for (size_t i = 0; i < bin.size(); ++i) bin[i] = static_cast<BYTE>(i * 7);
        RegSetValueExW(k, L"Bin", 0, REG_BINARY, bin.data(), static_cast<DWORD>(bin.size()));
        RegCloseKey(k);
    }
    const std::string text = rc::export_key(L"HKCU", t.key + L"\\All");
    const std::wstring file = (s.dir / L"all.reg").wstring();
    rc::write_reg(file, {text});
    RegDeleteTreeW(HKEY_CURRENT_USER, (t.key + L"\\All").c_str());
    CHECK(!t.has_key(L"\\All"));
    CHECK_EQ(orbit::run_cmd({"reg", "import", orbit::fs::utf8(file)}).exit_code, 0u);
    CHECK_EQ(rc::export_key(L"HKCU", t.key + L"\\All"), text);   // everything came back as it was

    // two groups: one fixes cleanly; in the other a key can't be deleted, so the value removed before it comes back
    t.set_sz(L"\\Fix", L"stale", L"x");
    t.set_sz(L"\\Fix\\Gone", L"v", L"x");
    t.set_sz(L"\\Grp", L"first", L"x");
    t.set_sz(L"\\Grp\\Locked", L"v", L"x");
    {
        HKEY k = nullptr;
        RegOpenKeyExW(HKEY_CURRENT_USER, (t.key + L"\\Grp\\Locked").c_str(), 0, WRITE_DAC, &k);
        PSECURITY_DESCRIPTOR sd = nullptr;   // nobody may delete it (its owner can still change that back)
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(D;;SD;;;WD)(A;;KA;;;WD)", SDDL_REVISION_1, &sd, nullptr);
        CHECK(RegSetKeySecurity(k, DACL_SECURITY_INFORMATION, sd) == ERROR_SUCCESS);
        LocalFree(sd);
        RegCloseKey(k);
    }
    Json chosen = Json::array({t.issue(L"\\Fix", "stale", "g1", "Stale value"), t.issue(L"\\Fix\\Gone", nullptr, "g1", "Gone key"),
                               t.issue(L"\\Grp", "first", "g2", "First value"), t.issue(L"\\Grp\\Locked", nullptr, "g2", "Locked key"),
                               t.issue(L"\\Nowhere", "x", "g3", "Already gone")});
    const std::wstring folder = rc::backups_folder();
    CHECK(stdfs::path(folder) == s.dir / L"Backups" / L"Registry");
    Json res = rc::fix(chosen, folder);
    {   // unlocked at once, so the test key can always go (even if a check below fails)
        HKEY k = nullptr;
        RegOpenKeyExW(HKEY_CURRENT_USER, (t.key + L"\\Grp\\Locked").c_str(), 0, WRITE_DAC, &k);
        PSECURITY_DESCRIPTOR sd = nullptr;
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;KA;;;WD)", SDDL_REVISION_1, &sd, nullptr);
        RegSetKeySecurity(k, DACL_SECURITY_INFORMATION, sd);
        LocalFree(sd);
        RegCloseKey(k);
    }
    CHECK_EQ(res["fixed"].size(), size_t(2));
    CHECK_EQ(res["skipped"].size(), size_t(1));
    CHECK_EQ(res["failed"].size(), size_t(1));
    CHECK_EQ(res["failed"][0][0]["title"], "Locked key");
    CHECK_EQ(res["rolled_back"].size(), size_t(1));          // the group's value, put back from the backup
    CHECK(res["unrecovered"].empty());
    CHECK(!t.has_value(L"\\Fix", L"stale"));
    CHECK(!t.has_key(L"\\Fix\\Gone"));
    CHECK(t.has_value(L"\\Grp", L"first"));                   // never removed for good
    CHECK(t.has_key(L"\\Grp\\Locked"));
    CHECK(stdfs::exists(res["backup"].get<std::string>()));
    CHECK(stdfs::exists(res["report"].get<std::string>()));
    {   // undo, as History does it: the backup imported again
        Json h = {{"t", 1.0}, {"title", "Fixed 2 registry leftovers"}, {"kind", "clean"}, {"undo", {{"type", "reg"}, {"file", res["backup"]}}}};
        auto [ok, msg] = orbit::undo_history_worker(h);
        CHECK(ok);
        CHECK(t.has_value(L"\\Fix", L"stale"));
        CHECK(t.has_key(L"\\Fix\\Gone"));
    }
}

TEST(maintenance_pieces) {
    namespace mt = orbit::maint;
    Scratch s;
    const stdfs::path f = s.dir / L"Explorer";
    write(f / L"thumbcache_256.db", 3 << 20);
    write(f / L"iconcache_32.db", 1 << 20);
    write(f / L"other.db", 10);
    HANDLE busy = CreateFileW((f / L"thumbcache_1024.db").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CHECK_EQ(mt::clear_thumbnails(f.wstring()), "2 cache files removed, 1 in use (4 MB)");
    CloseHandle(busy);
    CHECK(stdfs::exists(f / L"other.db"));
    static const char utf16ish[] = "W\0i\0n\0d\0o\0w\0s\0 Resource Protection did not find any integrity violations.";
    CHECK_EQ(mt::sfc_verdict(std::string(utf16ish, sizeof utf16ish - 1)), "No problems found");
    CHECK_EQ(mt::sfc_verdict("Windows Resource Protection found integrity violations."),
             "Problems found: run 'sfc /scannow' as administrator to repair");
    bool threw = false;
    try {
        mt::sfc_verdict("You must be an administrator running a console session in order to\nuse the sfc utility.\n");
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()) == "use the sfc utility.";
    }
    CHECK(threw);
    CHECK(mt::percent_in("Verification 23% complete.") == 0.23);
    CHECK(mt::percent_in("[==========                 20.0%                          ]") == 0.2);
    CHECK(!mt::percent_in("Beginning verification phase of system scan."));
    CHECK_EQ(mt::plural_s(1, "drive"), "1 drive");
    CHECK_EQ(mt::plural_s(2, "drive"), "2 drives");
    CHECK_EQ(mt::jobs().size(), size_t(10));
    CHECK_EQ(mt::jobs()[0].key, "dns");
}

TEST(power_schedules_through_the_fake) {
    namespace pw = orbit::power;
    Scratch s;
    auto fake = std::make_shared<FakePower>();
    pw::set_sys(fake);
    CHECK(pw::schedule("shutdown", 3600).first);
    CHECK((fake->calls == std::vector<std::string>{"abort", "untask", "shutdown 3600"}));
    fake->calls.clear();
    CHECK(pw::schedule("restart", 99999999999LL).first);
    CHECK_EQ(fake->calls.back(), "restart 315360000");   // Windows' limit
    fake->calls.clear();
    CHECK(pw::schedule("sleep", 600).first);
    CHECK_EQ(fake->calls.back(), "task");
    CHECK(fake->xml.find(L"<Arguments>--power sleep</Arguments>") != std::wstring::npos);
    CHECK(fake->xml.find(L"<Command>C:\\Apps\\Orbit &amp; Co\\Orbit.exe</Command>") != std::wstring::npos);
    CHECK(fake->xml.find(L"<StartBoundary>") != std::wstring::npos);
    fake->hibernate = false;
    auto [ok, why] = pw::schedule("hibernate", 600);
    CHECK(!ok);
    CHECK(why.rfind("Hibernation is turned off on this PC.", 0) == 0);
    fake->hibernate = true;
    CHECK(pw::schedule("hibernate", 600).first);
    CHECK(fake->xml.find(L"shutdown.exe</Command><Arguments>/h</Arguments>") != std::wstring::npos);
    CHECK(!pw::schedule("explode", 5).first);
    fake->calls.clear();
    auto [ok2, note] = pw::cancel();
    CHECK(ok2);
    CHECK_EQ(note, "no shutdown was pending");
    CHECK((fake->calls == std::vector<std::string>{"untask", "abort"}));
    Json entry = {{"t", 1.0}, {"title", "Shutdown scheduled"}, {"undo", {{"type", "power"}, {"at", 5.0}}}};
    Json list = Json::array();
    list.push_back(entry);
    CHECK(orbit::last_undoable(list).is_null());
}
