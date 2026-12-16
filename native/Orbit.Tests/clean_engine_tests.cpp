// Cleanup engine 2 on a fake user: every location points into a scratch folder, the registry rules
// at HKCU\Software\OrbitTest\<random>, and API calls (clipboard, DNS...) are only listed, never run.
// Nothing outside the scratch folder and the test key is touched.
#include "test.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winsqlite/winsqlite3.h>
#include <wrl/client.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include "orbit/app_info.h"
#include "orbit/clean_engine.h"
#include "orbit/fs.h"
#include "orbit/process.h"
#include "orbit/undo.h"

namespace stdfs = std::filesystem;
using orbit::Json;
using namespace orbit::clean;

namespace {

struct Sandbox {
    stdfs::path dir;
    std::wstring key;   // under HKCU
    std::wstring old_settings;
    Places p;

    Sandbox() {
        wchar_t tmp[MAX_PATH];
        ::GetTempPathW(MAX_PATH, tmp);
        GUID g;
        ::CoCreateGuid(&g);
        wchar_t gs[64];
        ::StringFromGUID2(g, gs, 64);
        dir = stdfs::path(tmp) / (std::wstring(L"orbit-clean-test-") + std::wstring(gs).substr(1, 8));
        stdfs::create_directories(dir);
        key = std::wstring(L"Software\\OrbitTest\\") + std::wstring(gs).substr(1, 8);
        // (the C runtime's environment: what orbit::settings_path() reads)
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v) old_settings = v;
        free(v);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
        // Everything the engine writes beside the settings must land in here.
        CHECK(orbit::settings_path() && orbit::settings_path()->parent_path() == dir);
        auto d = [&](const wchar_t* n) {
            stdfs::create_directories(dir / n);
            return (dir / n).wstring();
        };
        p.local = d(L"Local");
        p.roaming = d(L"Roaming");
        p.locallow = d(L"LocalLow");
        p.home = d(L"Home");
        p.programdata = d(L"ProgramData");
        p.windir = d(L"Windows");
        p.systemdrive = d(L"Drive");
        p.desktop = d(L"Desktop");
        p.public_desktop = d(L"PublicDesktop");
        p.start_menu = d(L"StartMenu");
        p.common_start_menu = d(L"CommonStartMenu");
        p.program_files_x86 = d(L"PF86");
        p.temp_roots = {d(L"Temp")};
        p.drives = {(dir / L"Drive").wstring() + L"\\"};
        p.reg_prefix = key;
        p.fake = true;
        set_places(p);
    }
    ~Sandbox() {
        reset_places();
        ::RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", old_settings.c_str());
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
    stdfs::path at(const std::wstring& rel) const { return dir / rel; }
};

void write(const stdfs::path& p, const std::string& data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

std::string read(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void make_old(const stdfs::path& p, int days) {
    HANDLE h = ::CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    FILETIME now;
    ::GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t{now.dwLowDateTime, now.dwHighDateTime};
    t.QuadPart -= static_cast<ULONGLONG>(days) * 864000000000ULL;
    FILETIME old{t.LowPart, t.HighPart};
    ::SetFileTime(h, nullptr, &old, &old);
    ::CloseHandle(h);
}

void sql(const stdfs::path& db, const std::string& statements) {
    stdfs::create_directories(db.parent_path());
    sqlite3* h = nullptr;
    const auto name = db.u8string();
    sqlite3_open_v2(reinterpret_cast<const char*>(name.c_str()), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    char* err = nullptr;
    sqlite3_exec(h, statements.c_str(), nullptr, nullptr, &err);
    if (err) {
        std::cerr << "sql setup failed: " << err << "\n";
        sqlite3_free(err);
    }
    sqlite3_close_v2(h);
}

long long count(const stdfs::path& db, const std::string& q) {
    sqlite3* h = nullptr;
    const auto name = db.u8string();
    sqlite3_open_v2(reinterpret_cast<const char*>(name.c_str()), &h, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt* st = nullptr;
    long long n = -1;
    if (sqlite3_prepare_v2(h, q.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    sqlite3_close_v2(h);
    return n;
}

std::set<std::string> column(const stdfs::path& db, const std::string& q) {
    sqlite3* h = nullptr;
    const auto name = db.u8string();
    sqlite3_open_v2(reinterpret_cast<const char*>(name.c_str()), &h, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt* st = nullptr;
    std::set<std::string> out;
    if (sqlite3_prepare_v2(h, q.c_str(), -1, &st, nullptr) == SQLITE_OK)
        while (sqlite3_step(st) == SQLITE_ROW) out.insert(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)));
    sqlite3_finalize(st);
    sqlite3_close_v2(h);
    return out;
}

Json clean_all(const std::string& id, const Options& o = {}) {
    Json total = Json::object();
    total["rows"] = 0;
    total["files"] = 0;
    total["entries"] = 0;
    total["skipped"] = 0;
    total["backups"] = Json::array();
    for (const auto& it : scan(id, o)) {
        const Json s = clean(it, o);
        for (const char* k : {"rows", "files", "entries", "skipped"}) total[k] = total[k].get<long long>() + s.value(k, 0LL);
        if (!s.value("backup", std::string()).empty()) total["backups"].push_back(s["backup"]);
    }
    return total;
}

HKEY test_key(const std::wstring& sandbox_key, const std::wstring& rel) {
    HKEY h = nullptr;
    ::RegCreateKeyExW(HKEY_CURRENT_USER, (sandbox_key + L"\\" + rel).c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &h, nullptr);
    return h;
}

void set_sz(HKEY h, const wchar_t* name, const std::wstring& v, DWORD type = REG_SZ) {
    ::RegSetValueExW(h, name, 0, type, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * 2));
}

DWORD value_total(const std::wstring& full) {
    HKEY h = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, full.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS) return 0;
    DWORD n = 0;
    ::RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr);
    ::RegCloseKey(h);
    return n;
}

void make_chrome(const Sandbox& sb) {
    const auto ud = sb.at(L"Local\\Google\\Chrome\\User Data");
    write(ud / L"Local State", R"({"profile":{"info_cache":{"Default":{"name":"Gene"}}}})");
    const auto prof = ud / L"Default";
    write(prof / L"Cache" / L"Cache_Data" / L"data_0", std::string(5000, 'x'));
    write(prof / L"Code Cache" / L"js" / L"a", std::string(100, 'x'));
    write(prof / L"Visited Links", "v");
    write(prof / L"Sessions" / L"Session_1", "s");
    write(prof / L"Preferences",
          R"({"savefile":{"default_directory":"C:\\x"},"selectfile":{"last_directory":"C:\\y"},"download":{"default_directory":"D:\\keep"},"zoom":1.5})");
    sql(prof / L"History",
        "CREATE TABLE urls(id INTEGER PRIMARY KEY, url TEXT);"
        "CREATE TABLE visits(id INTEGER PRIMARY KEY, url INTEGER);"
        "CREATE TABLE keyword_search_terms(url_id INTEGER, term TEXT);"
        "CREATE TABLE downloads(id INTEGER PRIMARY KEY, target_path TEXT);"
        "CREATE TABLE downloads_url_chains(id INTEGER, url TEXT);"
        "INSERT INTO urls(url) VALUES('a'),('b'),('c');"
        "INSERT INTO visits(url) VALUES(1),(2);"
        "INSERT INTO keyword_search_terms VALUES(1,'x');"
        "INSERT INTO downloads(target_path) VALUES('C:\\f.zip'),('C:\\g.zip');"
        "INSERT INTO downloads_url_chains VALUES(1,'u');");
    sql(prof / L"Network" / L"Cookies",
        "CREATE TABLE cookies(host_key TEXT, name TEXT);"
        "INSERT INTO cookies VALUES('.google.com','a'),('.keep.com','b'),('a.keep.com','c'),('other.org','d'),('notkeep.com','e');");
    sql(prof / L"Web Data",
        "CREATE TABLE autofill(name TEXT, value TEXT); CREATE TABLE addresses(id TEXT);"
        "INSERT INTO autofill VALUES('q','1'),('q','2'); INSERT INTO addresses VALUES('home');");
}

}  // namespace

TEST(clean_catalogue_is_complete) {
    Sandbox sb;
    const auto cats = catalogue({});
    std::set<std::string> ids;
    for (const auto& c : cats) {
        CHECK(ids.insert(c.id).second);
        CHECK(c.group == "Browsers" || c.group == "Windows" || c.group == "System" || c.group == "Apps" || c.group == "Advanced");
        CHECK(!c.label.empty() && !c.desc.empty());
        CHECK(!(c.group == "Advanced" && c.on));   // (Advanced is never ticked by default)
    }
    CHECK(cats.size() >= 75);
    for (const char* id : {"chrome.history", "edge.cookies", "firefox.history", "explorer.thumbs", "system.chkdsk", "adv.path", "vlc.recent"})
        CHECK(find_category(cats, id) != nullptr);
}

TEST(clean_chromium_history_downloads_cookies_forms) {
    Sandbox sb;
    make_chrome(sb);
    const auto prof = sb.at(L"Local\\Google\\Chrome\\User Data\\Default");

    // history: urls and visits go, downloads stay
    Json h = scan("chrome.history", {});
    CHECK_EQ(h.size(), size_t(2));
    bool saw_sql = false;
    for (const auto& it : h)
        if (it["kind"] == "sql") {
            saw_sql = true;
            CHECK_EQ(it["rows"].get<long long>(), 3LL);
            CHECK(it["label"].get<std::string>().rfind("Gene", 0) == 0);   // (the name from Local State)
            CHECK_EQ(it["processes"][0].get<std::string>(), std::string("chrome.exe"));
        }
    CHECK(saw_sql);
    Json r = clean_all("chrome.history");
    CHECK_EQ(count(prof / L"History", "SELECT COUNT(*) FROM urls"), 0LL);
    CHECK_EQ(count(prof / L"History", "SELECT COUNT(*) FROM visits"), 0LL);
    CHECK_EQ(count(prof / L"History", "SELECT COUNT(*) FROM downloads"), 2LL);
    CHECK(!stdfs::exists(prof / L"Visited Links"));
    CHECK(scan("chrome.history", {}).empty());

    // downloads
    CHECK_EQ(scan("chrome.downloads", {})[0]["rows"].get<long long>(), 2LL);
    clean_all("chrome.downloads");
    CHECK_EQ(count(prof / L"History", "SELECT COUNT(*) FROM downloads"), 0LL);
    CHECK_EQ(count(prof / L"History", "SELECT COUNT(*) FROM downloads_url_chains"), 0LL);

    // cookies, keeping keep.com and its subdomains (but not notkeep.com)
    Options o;
    o.keep_cookies = {"keep.com"};
    CHECK_EQ(scan("chrome.cookies", o)[0]["rows"].get<long long>(), 3LL);
    clean_all("chrome.cookies", o);
    CHECK(column(prof / L"Network" / L"Cookies", "SELECT host_key FROM cookies") == (std::set<std::string>{".keep.com", "a.keep.com"}));

    // form entries go, saved addresses stay
    CHECK_EQ(scan("chrome.forms", {})[0]["rows"].get<long long>(), 2LL);
    clean_all("chrome.forms");
    CHECK_EQ(count(prof / L"Web Data", "SELECT COUNT(*) FROM autofill"), 0LL);
    CHECK_EQ(count(prof / L"Web Data", "SELECT COUNT(*) FROM addresses"), 1LL);
}

TEST(clean_chromium_cache_session_lastdir_exclude) {
    Sandbox sb;
    make_chrome(sb);
    const auto prof = sb.at(L"Local\\Google\\Chrome\\User Data\\Default");

    // Exclude the cache: it's not listed and not touched
    Options ex;
    ex.exclude = {(prof / L"Cache").wstring()};
    for (const auto& it : scan("chrome.cache", ex)) CHECK(it["label"].get<std::string>().find("\xC2\xB7 Cache") == std::string::npos);
    clean_all("chrome.cache", ex);
    CHECK(stdfs::exists(prof / L"Cache" / L"Cache_Data" / L"data_0"));
    CHECK(!stdfs::exists(prof / L"Code Cache" / L"js" / L"a"));
    CHECK(stdfs::exists(prof / L"Code Cache"));   // (the folder itself stays)

    clean_all("chrome.cache");
    CHECK(!stdfs::exists(prof / L"Cache" / L"Cache_Data" / L"data_0"));

    clean_all("chrome.session");
    CHECK(!stdfs::exists(prof / L"Sessions" / L"Session_1"));

    // last folders go; the chosen download folder and everything else stay
    CHECK_EQ(scan("chrome.lastdir", {})[0]["entries"].get<long long>(), 2LL);
    clean_all("chrome.lastdir");
    const Json prefs = Json::parse(read(prof / L"Preferences"));
    CHECK(!prefs["savefile"].contains("default_directory"));
    CHECK(!prefs["selectfile"].contains("last_directory"));
    CHECK_EQ(prefs["download"]["default_directory"].get<std::string>(), std::string("D:\\keep"));
    CHECK(prefs["zoom"].get<double>() == 1.5);

    // compact: VACUUM runs and the data stays
    CHECK(!scan("chrome.compact", {}).empty());
    clean_all("chrome.compact");
    CHECK_EQ(count(prof / L"Web Data", "SELECT COUNT(*) FROM addresses"), 1LL);
}

TEST(clean_firefox_keeps_bookmarks) {
    Sandbox sb;
    const auto ff = sb.at(L"Roaming\\Mozilla\\Firefox");
    write(ff / L"profiles.ini", "[General]\r\nStartWithLastProfile=1\r\n\r\n[Profile0]\r\nName=default-release\r\nIsRelative=1\r\nPath=Profiles/abc.default\r\n");
    const auto prof = ff / L"Profiles" / L"abc.default";
    sql(prof / L"places.sqlite",
        "CREATE TABLE moz_places(id INTEGER PRIMARY KEY, url TEXT, visit_count INTEGER, last_visit_date INTEGER);"
        "CREATE TABLE moz_historyvisits(id INTEGER PRIMARY KEY, place_id INTEGER);"
        "CREATE TABLE moz_bookmarks(id INTEGER PRIMARY KEY, fk INTEGER);"
        "CREATE TABLE moz_anno_attributes(id INTEGER PRIMARY KEY, name TEXT);"
        "CREATE TABLE moz_annos(id INTEGER PRIMARY KEY, place_id INTEGER, anno_attribute_id INTEGER);"
        "CREATE TABLE moz_inputhistory(place_id INTEGER, input TEXT);"
        "INSERT INTO moz_places VALUES(1,'bookmarked',5,1),(2,'visited',3,1),(3,'download',1,1);"
        "INSERT INTO moz_historyvisits(place_id) VALUES(1),(2),(2),(3);"
        "INSERT INTO moz_bookmarks(fk) VALUES(1),(NULL);"
        "INSERT INTO moz_anno_attributes VALUES(1,'downloads/destinationFileURI'),(2,'other/thing');"
        "INSERT INTO moz_annos(place_id, anno_attribute_id) VALUES(3,1);"
        "INSERT INTO moz_inputhistory VALUES(2,'vis');");
    sql(prof / L"cookies.sqlite", "CREATE TABLE moz_cookies(host TEXT); INSERT INTO moz_cookies VALUES('.a.com'),('keep.org');");
    write(prof / L"prefs.js", "user_pref(\"browser.download.lastDir\", \"C:\\\\x\");\nuser_pref(\"browser.startup.page\", 3);\n");
    write(sb.at(L"Local\\Mozilla\\Firefox\\Profiles\\abc.default\\cache2\\entries\\E1"), std::string(300, 'x'));

    CHECK_EQ(scan("firefox.history", {})[0]["rows"].get<long long>(), 4LL);
    clean_all("firefox.history");
    const auto places_db = prof / L"places.sqlite";
    CHECK_EQ(count(places_db, "SELECT COUNT(*) FROM moz_historyvisits"), 0LL);
    CHECK(column(places_db, "SELECT url FROM moz_places") == (std::set<std::string>{"bookmarked", "download"}));
    CHECK_EQ(count(places_db, "SELECT COUNT(*) FROM moz_bookmarks"), 2LL);
    CHECK_EQ(count(places_db, "SELECT SUM(visit_count) FROM moz_places"), 0LL);

    clean_all("firefox.downloads");
    CHECK_EQ(count(places_db, "SELECT COUNT(*) FROM moz_annos"), 0LL);

    Options o;
    o.keep_cookies = {"keep.org"};
    clean_all("firefox.cookies", o);
    CHECK(column(prof / L"cookies.sqlite", "SELECT host FROM moz_cookies") == (std::set<std::string>{"keep.org"}));

    clean_all("firefox.lastdir");
    CHECK_EQ(read(prof / L"prefs.js"), std::string("user_pref(\"browser.startup.page\", 3);\n"));

    clean_all("firefox.cache");
    CHECK(!stdfs::exists(sb.at(L"Local\\Mozilla\\Firefox\\Profiles\\abc.default\\cache2\\entries\\E1")));
}

TEST(clean_registry_is_backed_up_and_undone) {
    Sandbox sb;
    const std::wstring ex = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer";
    HKEY run = test_key(sb.key, ex + L"\\RunMRU");
    set_sz(run, L"a", L"notepad\\1");
    set_sz(run, L"b", L"cmd\\1");
    set_sz(run, L"MRUList", L"ab");
    ::RegCloseKey(run);
    HKEY rd = test_key(sb.key, ex + L"\\RecentDocs\\.txt");
    set_sz(rd, L"0", L"x");
    ::RegCloseKey(rd);

    const Json items = scan("explorer.run", {});
    CHECK_EQ(items.size(), size_t(1));
    CHECK_EQ(items[0]["entries"].get<long long>(), 3LL);
    const Json r = clean_all("explorer.run");
    CHECK_EQ(r["entries"].get<long long>(), 3LL);
    CHECK_EQ(value_total(sb.key + L"\\" + ex + L"\\RunMRU"), DWORD(0));
    CHECK_EQ(r["backups"].size(), size_t(1));
    CHECK(r["backups"][0].get<std::string>().rfind(orbit::fs::utf8(sb.dir.wstring()), 0) == 0);

    // Undo puts the values back from the .reg backup
    Json h = Json::object();
    h["undo"] = Json::object();
    h["undo"]["type"] = "reg";
    h["undo"]["file"] = r["backups"][0];
    const auto [ok, msg] = orbit::undo_history_worker(h);
    CHECK(ok);
    CHECK_EQ(value_total(sb.key + L"\\" + ex + L"\\RunMRU"), DWORD(3));

    // a whole tree (RecentDocs and its subkeys), plus the Recent folder's shortcuts
    write(sb.at(L"Roaming\\Microsoft\\Windows\\Recent\\a.txt.lnk"), "L");
    write(sb.at(L"Roaming\\Microsoft\\Windows\\Recent\\AutomaticDestinations\\x.automaticDestinations-ms"), "j");
    clean_all("explorer.recent");
    HKEY gone = nullptr;
    CHECK(::RegOpenKeyExW(HKEY_CURRENT_USER, (sb.key + L"\\" + ex + L"\\RecentDocs\\.txt").c_str(), 0, KEY_READ, &gone) != ERROR_SUCCESS);
    CHECK(!stdfs::exists(sb.at(L"Roaming\\Microsoft\\Windows\\Recent\\a.txt.lnk")));
    CHECK(stdfs::exists(sb.at(L"Roaming\\Microsoft\\Windows\\Recent\\AutomaticDestinations\\x.automaticDestinations-ms")));   // (jump lists are their own)
}

TEST(clean_path_drops_only_missing_fixed_folders) {
    Sandbox sb;
    const std::wstring exists = sb.at(L"Home").wstring();
    const std::wstring missing = sb.at(L"no-such-folder").wstring();
    HKEY env = test_key(sb.key, L"Environment");
    set_sz(env, L"Path", exists + L";" + missing + L";%SystemRoot%;\\\\server\\share", REG_EXPAND_SZ);
    ::RegCloseKey(env);
    const Json items = scan("adv.path", {});
    CHECK_EQ(items.size(), size_t(1));
    CHECK_EQ(items[0]["remove"].size(), size_t(1));
    clean_all("adv.path");
    HKEY h = test_key(sb.key, L"Environment");
    wchar_t buf[2048];
    DWORD size = sizeof buf, type = 0;
    ::RegQueryValueExW(h, L"Path", nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
    ::RegCloseKey(h);
    CHECK(type == REG_EXPAND_SZ);
    CHECK(std::wstring(buf) == exists + L";%SystemRoot%;\\\\server\\share");
}

TEST(clean_temp_keeps_recent_locked_and_linked) {
    Sandbox sb;
    const auto temp = sb.at(L"Temp");
    write(temp / L"old" / L"a.bin", std::string(1000, 'x'));
    make_old(temp / L"old" / L"a.bin", 3);
    write(temp / L"new" / L"b.bin", "new");
    write(temp / L"loose.tmp", "l");
    make_old(temp / L"loose.tmp", 3);
    write(temp / L"locked" / L"c.bin", "c");
    make_old(temp / L"locked" / L"c.bin", 3);
    // a junction inside temp pointing at precious files outside it
    write(sb.at(L"Precious\\keep.txt"), "keep");
    make_old(sb.at(L"Precious\\keep.txt"), 3);
    {
        const auto r = orbit::run_cmd({"cmd", "/c", "mklink", "/J", (temp / L"link").string(), sb.at(L"Precious").string()});
        CHECK(r.exit_code == 0);
    }
    HANDLE lock = ::CreateFileW((temp / L"locked" / L"c.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const Json r = clean_all("system.temp");
    ::CloseHandle(lock);
    CHECK(!stdfs::exists(temp / L"old"));                    // emptied, then removed
    CHECK(stdfs::exists(temp / L"new" / L"b.bin"));          // from today
    CHECK(!stdfs::exists(temp / L"loose.tmp"));
    CHECK(stdfs::exists(temp / L"locked" / L"c.bin"));       // in use: skipped
    CHECK(r["skipped"].get<long long>() >= 1);
    CHECK(stdfs::exists(sb.at(L"Precious\\keep.txt")));     // never followed
}

TEST(clean_chkdsk_logs_and_include) {
    Sandbox sb;
    write(sb.at(L"Drive\\FOUND.000\\FILE0000.CHK"), std::string(64, 'c'));
    write(sb.at(L"Drive\\FOUNDATION\\keep.txt"), "k");
    CHECK_EQ(scan("system.chkdsk", {}).size(), size_t(1));
    clean_all("system.chkdsk");
    CHECK(!stdfs::exists(sb.at(L"Drive\\FOUND.000")));
    CHECK(stdfs::exists(sb.at(L"Drive\\FOUNDATION\\keep.txt")));

    write(sb.at(L"Windows\\Logs\\CBS\\old.log"), "o");
    make_old(sb.at(L"Windows\\Logs\\CBS\\old.log"), 2);
    write(sb.at(L"Windows\\Logs\\CBS\\today.log"), "t");
    write(sb.at(L"Windows\\Logs\\CBS\\keep.txt"), "k");
    make_old(sb.at(L"Windows\\Logs\\CBS\\keep.txt"), 2);
    clean_all("system.logs");
    CHECK(!stdfs::exists(sb.at(L"Windows\\Logs\\CBS\\old.log")));
    CHECK(stdfs::exists(sb.at(L"Windows\\Logs\\CBS\\today.log")));
    CHECK(stdfs::exists(sb.at(L"Windows\\Logs\\CBS\\keep.txt")));

    Options o;
    o.include.push_back({sb.at(L"Mine").wstring(), L"*.tmp", false});
    write(sb.at(L"Mine\\a.tmp"), "a");
    write(sb.at(L"Mine\\b.txt"), "b");
    write(sb.at(L"Mine\\sub\\c.tmp"), "c");
    const auto cats = catalogue(o);
    CHECK(find_category(cats, "include.0") != nullptr);
    clean_all("include.0", o);
    CHECK(!stdfs::exists(sb.at(L"Mine\\a.tmp")));
    CHECK(stdfs::exists(sb.at(L"Mine\\b.txt")));
    CHECK(stdfs::exists(sb.at(L"Mine\\sub\\c.tmp")));   // (subfolders off)
}

TEST(clean_broken_shortcuts_only) {
    Sandbox sb;
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto make_link = [](const stdfs::path& lnk, const std::wstring& target) {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        ::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
        link->SetPath(target.c_str());
        Microsoft::WRL::ComPtr<IPersistFile> file;
        link.As(&file);
        stdfs::create_directories(lnk.parent_path());
        file->Save(lnk.c_str(), TRUE);
    };
    write(sb.at(L"Home\\real.exe"), "x");
    make_link(sb.at(L"Desktop\\works.lnk"), sb.at(L"Home\\real.exe").wstring());
    make_link(sb.at(L"Desktop\\broken.lnk"), sb.at(L"Home\\gone.exe").wstring());
    make_link(sb.at(L"Desktop\\network.lnk"), L"\\\\nosuchserver\\share\\x.exe");
    ::DeleteFileW(sb.at(L"Home\\gone.exe").c_str());
    const Json items = scan("system.desktop", {});
    CHECK_EQ(items.size(), size_t(1));
    CHECK_EQ(items[0]["files"].get<long long>(), 1LL);
    clean_all("system.desktop");
    CHECK(!stdfs::exists(sb.at(L"Desktop\\broken.lnk")));
    CHECK(stdfs::exists(sb.at(L"Desktop\\works.lnk")));
    CHECK(stdfs::exists(sb.at(L"Desktop\\network.lnk")));
    ::CoUninitialize();
}

TEST(clean_ini_api_and_safety) {
    Sandbox sb;
    write(sb.at(L"Roaming\\vlc\\vlc-qt-interface.ini"),
          "[General]\r\nlist=keep\r\n[RecentsMRU]\r\nlist=file:///C:/a.mp4\r\ntimes=0\r\nother=1\r\n[Next]\r\ntimes=keep\r\n");
    clean_all("vlc.recent");
    CHECK_EQ(read(sb.at(L"Roaming\\vlc\\vlc-qt-interface.ini")),
             std::string("[General]\r\nlist=keep\r\n[RecentsMRU]\r\nother=1\r\n[Next]\r\ntimes=keep\r\n"));

    // API items are listed in the test places, and their clean never touches the PC
    const Json clip = scan("system.clipboard", {});
    CHECK_EQ(clip.size(), size_t(1));
    CHECK_EQ(clean(clip[0], {})["entries"].get<long long>(), 1LL);

    // an item whose path was changed to point outside its folder is refused
    write(sb.at(L"Local\\D3DSCache\\s.bin"), "s");
    write(sb.at(L"Outside\\precious.txt"), "p");
    Json it = scan("system.shaders", {})[0];
    it["paths"] = Json::array({orbit::fs::utf8(sb.at(L"Outside").wstring())});
    const Json s = clean(it, {});
    CHECK(s["skipped"].get<long long>() == 1);
    CHECK(stdfs::exists(sb.at(L"Outside\\precious.txt")));
}

TEST(clean_options_round_trip) {
    Sandbox sb;
    Options o;
    o.exclude = {L"C:\\Keep Me"};
    o.include = {{L"D:\\Scratch", L"*.log", true}};
    o.keep_cookies = {"example.com"};
    CHECK(save_options(o));
    const Options back = load_options();
    CHECK(back.exclude == o.exclude);
    CHECK(back.include.size() == 1 && back.include[0].pattern == L"*.log" && back.include[0].subfolders);
    CHECK(back.keep_cookies == o.keep_cookies);
    CHECK(excluded(o, L"C:\\keep me\\x\\y.txt"));
    CHECK(excluded(o, L"c:\\Keep Me"));
    CHECK(!excluded(o, L"C:\\Keep Mention.txt"));
    CHECK(cookie_kept(o, ".example.com"));
    CHECK(cookie_kept(o, "www.Example.com"));
    CHECK(!cookie_kept(o, "badexample.com"));
}
