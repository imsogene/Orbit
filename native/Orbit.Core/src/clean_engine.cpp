// Cleanup engine 2: places, options, and the actions a listed item runs (see clean_engine.h).
// The categories and their scans are in clean_catalogue.cpp.
#include "clean_internal.h"

#include <knownfolders.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winevt.h>
#include <winsqlite/winsqlite3.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#include "orbit/app_info.h"
#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/process.h"
#include "orbit/settings.h"

#pragma comment(lib, "winsqlite3.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "advapi32.lib")

namespace orbit::clean {

using namespace detail;

// ---- small helpers ---------------------------------------------------------------------------------

namespace detail {

thread_local const std::atomic<bool>* t_cancel = nullptr;

std::wstring u16(const std::string& s) { return fs::wide(s); }
std::string u8(const std::wstring& s) { return fs::utf8(s); }
std::wstring lower(const std::wstring& s) { return fs::py_lower(s); }

std::int64_t file_size(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return -1;
    return (static_cast<std::int64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

bool real_dir(const std::wstring& path) {
    const DWORD a = ::GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

std::vector<std::wstring> subdirs(const std::wstring& dir) {
    std::vector<std::wstring> out;
    try {
        for (const auto& e : fs::scandir(dir))
            if (e.is_dir() && !e.is_reparse()) out.push_back(e.path);
    } catch (const fs::OsError&) {
    }
    std::sort(out.begin(), out.end(), fs::py_less);
    return out;
}

std::vector<std::wstring> match_files(const std::wstring& dir, const std::wstring& pattern, bool subfolders,
                                      const std::atomic<bool>* cancel) {
    std::vector<std::wstring> out;
    if (!real_dir(dir)) return out;
    std::vector<std::wstring> todo{dir};
    while (!todo.empty()) {
        if ((cancel && *cancel) || cancelled()) break;
        const std::wstring d = todo.back();
        todo.pop_back();
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(d);
        } catch (const fs::OsError&) {
            continue;
        }
        for (const auto& e : entries) {
            if (e.is_reparse() || e.is_symlink()) continue;   // never follow or remove links
            if (e.is_dir()) {
                if (subfolders) todo.push_back(e.path);
            } else if (::PathMatchSpecW(e.name.c_str(), pattern.c_str())) {
                out.push_back(e.path);
            }
        }
    }
    std::sort(out.begin(), out.end(), fs::py_less);
    return out;
}

Json files_item(const std::string& label, const std::vector<std::wstring>& paths, const std::wstring& root,
                double min_age, bool rmdir, const Options& o) {
    if (paths.empty()) return Json();
    Json stats = cleaner::empty_stats();
    std::vector<std::wstring> kept;
    for (const auto& p : paths) {
        if (excluded(o, p)) continue;
        Json s = cleaner::empty_stats();
        if (cancelled()) return Json();
        cleaner::walk_clean(p, false, min_age, s, [&o](const std::wstring& x) { return cancelled() || excluded(o, x); });
        if (s["files"].get<std::int64_t>() == 0) continue;
        kept.push_back(p);
        stats["bytes"] = stats["bytes"].get<std::int64_t>() + s["bytes"].get<std::int64_t>();
        stats["files"] = stats["files"].get<std::int64_t>() + s["files"].get<std::int64_t>();
    }
    if (kept.empty()) return Json();
    Json it = Json::object();
    it["label"] = label;
    it["kind"] = "files";
    Json ps = Json::array();
    for (const auto& p : kept) ps.push_back(u8(p));
    it["paths"] = std::move(ps);
    it["root"] = u8(root);
    it["min_age"] = min_age;
    it["rmdir"] = rmdir;
    it["bytes"] = stats["bytes"];
    it["files"] = stats["files"];
    return it;
}

std::vector<std::string> running() {
    if (places().fake) return {};
    try {
        return cleaner::running_processes();
    } catch (...) {
        return {};
    }
}

// ---- SQLite -----------------------------------------------------------------------------------------

Db::~Db() {
    if (h) sqlite3_close_v2(static_cast<sqlite3*>(h));
}

bool Db::open(const std::wstring& path, bool write) {
    if (file_size(path) < 0) {
        error = "missing";
        return false;
    }
    sqlite3* db = nullptr;
    const int flags = write ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    const int rc = sqlite3_open_v2(u8(path).c_str(), &db, flags, nullptr);
    if (rc != SQLITE_OK) {
        error = db ? sqlite3_errmsg(db) : "can't open";
        if (db) sqlite3_close_v2(db);
        return false;
    }
    sqlite3_busy_timeout(db, 1500);
    h = db;
    return true;
}

bool Db::has_table(const std::string& name) {
    const auto n = count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=" + sql_quote(name));
    return n && *n > 0;
}

std::optional<std::int64_t> Db::count(const std::string& sql) {
    if (!h) return std::nullopt;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(h), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        error = sqlite3_errmsg(static_cast<sqlite3*>(h));
        return std::nullopt;
    }
    std::optional<std::int64_t> out;
    if (sqlite3_step(st) == SQLITE_ROW) out = sqlite3_column_int64(st, 0);
    else error = sqlite3_errmsg(static_cast<sqlite3*>(h));
    sqlite3_finalize(st);
    return out;
}

std::vector<std::pair<std::string, std::int64_t>> Db::group_count(const std::string& sql) {
    std::vector<std::pair<std::string, std::int64_t>> out;
    if (!h) return out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(static_cast<sqlite3*>(h), sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* t = sqlite3_column_text(st, 0);
        out.emplace_back(t ? reinterpret_cast<const char*>(t) : "", sqlite3_column_int64(st, 1));
    }
    sqlite3_finalize(st);
    return out;
}

bool Db::exec(const std::string& sql) {
    if (!h) return false;
    char* err = nullptr;
    if (sqlite3_exec(static_cast<sqlite3*>(h), sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        error = err ? err : "failed";
        sqlite3_free(err);
        return false;
    }
    return true;
}

std::int64_t Db::changes() {
    return h ? sqlite3_total_changes(static_cast<sqlite3*>(h)) : 0;
}

std::string sql_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += '\'';
        out += c;
    }
    return out + "'";
}

// ---- registry ---------------------------------------------------------------------------------------

HKEY open_key(const std::wstring& key, REGSAM access) {
    HKEY root = nullptr;
    std::wstring sub;
    if (key.rfind(L"HKCU\\", 0) == 0) root = HKEY_CURRENT_USER, sub = key.substr(5);
    else if (key.rfind(L"HKLM\\", 0) == 0) root = HKEY_LOCAL_MACHINE, sub = key.substr(5);
    else return nullptr;
    HKEY h = nullptr;
    if (::RegOpenKeyExW(root, sub.c_str(), 0, access | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) return nullptr;
    return h;
}

std::int64_t value_count(const std::wstring& key) {
    HKEY h = open_key(key, KEY_READ);
    if (!h) return 0;
    DWORD n = 0;
    ::RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr);
    ::RegCloseKey(h);
    return n;
}

std::int64_t subkey_count(const std::wstring& key) {
    HKEY h = open_key(key, KEY_READ);
    if (!h) return 0;
    DWORD n = 0;
    ::RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ::RegCloseKey(h);
    return n;
}

bool value_exists(const std::wstring& key, const std::wstring& name) {
    HKEY h = open_key(key, KEY_READ);
    if (!h) return false;
    const bool ok = ::RegQueryValueExW(h, name.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    ::RegCloseKey(h);
    return ok;
}

}  // namespace detail

// ---- places -----------------------------------------------------------------------------------------

namespace {

std::mutex g_places_lock;
std::optional<Places> g_places;

std::wstring known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &p)) && p) out = p;
    ::CoTaskMemFree(p);
    return out;
}

}  // namespace

Places Places::from_system() {
    Places p;
    p.local = fs::env_or(L"LOCALAPPDATA");
    p.roaming = fs::env_or(L"APPDATA");
    p.home = fs::expanduser(L"~");
    p.locallow = known_folder(FOLDERID_LocalAppDataLow);
    p.programdata = fs::env_or(L"ProgramData");
    p.windir = fs::env_or(L"SystemRoot");
    p.systemdrive = fs::env_or(L"SystemDrive", L"C:");
    p.desktop = known_folder(FOLDERID_Desktop);
    p.public_desktop = known_folder(FOLDERID_PublicDesktop);
    p.start_menu = known_folder(FOLDERID_StartMenu);
    p.common_start_menu = known_folder(FOLDERID_CommonStartMenu);
    p.program_files_x86 = fs::env_or(L"ProgramFiles(x86)");
    p.temp_roots = cleaner::temp_roots();
    try {
        for (const auto& d : cleaner::list_drives()) p.drives.push_back(u16(d["letter"].get<std::string>()) + L"\\");
    } catch (...) {
    }
    return p;
}

const Places& places() {
    std::lock_guard g(g_places_lock);
    if (!g_places) g_places = Places::from_system();
    return *g_places;
}

void set_places(const Places& p) {
    std::lock_guard g(g_places_lock);
    g_places = p;
}

void reset_places() {
    std::lock_guard g(g_places_lock);
    g_places.reset();
}

std::wstring map_key(const std::wstring& key) {
    const std::wstring& pre = places().reg_prefix;
    if (pre.empty()) return key;
    if (key.rfind(L"HKCU\\", 0) == 0) return L"HKCU\\" + pre + L"\\" + key.substr(5);
    if (key.rfind(L"HKLM\\", 0) == 0) return L"HKCU\\" + pre + L"\\HKLM\\" + key.substr(5);
    return key;
}

bool is_admin() {
    BOOL member = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (::AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
        ::CheckTokenMembership(nullptr, admins, &member);
        ::FreeSid(admins);
    }
    return member != FALSE;
}

// ---- options ----------------------------------------------------------------------------------------

std::filesystem::path options_path() {
    const auto base = settings_path();
    return base ? base->parent_path() / L"clean_options.json" : std::filesystem::path();
}

Options options_from_json(const Json& j) {
    Options o;
    if (!j.is_object()) return o;
    if (j.contains("exclude") && j["exclude"].is_array())
        for (const auto& x : j["exclude"])
            if (x.is_string() && !x.get<std::string>().empty()) o.exclude.push_back(u16(x.get<std::string>()));
    if (j.contains("include") && j["include"].is_array()) {
        for (const auto& x : j["include"]) {
            if (!x.is_object() || !x.contains("path") || !x["path"].is_string()) continue;
            Include in;
            in.path = u16(x["path"].get<std::string>());
            if (x.contains("pattern") && x["pattern"].is_string() && !x["pattern"].get<std::string>().empty())
                in.pattern = u16(x["pattern"].get<std::string>());
            if (x.contains("subfolders") && x["subfolders"].is_boolean()) in.subfolders = x["subfolders"].get<bool>();
            if (!in.path.empty()) o.include.push_back(in);
        }
    }
    if (j.contains("keep_cookies") && j["keep_cookies"].is_array())
        for (const auto& x : j["keep_cookies"])
            if (x.is_string() && !x.get<std::string>().empty()) o.keep_cookies.push_back(x.get<std::string>());
    return o;
}

Json options_to_json(const Options& o) {
    Json j = Json::object();
    j["exclude"] = Json::array();
    for (const auto& x : o.exclude) j["exclude"].push_back(u8(x));
    j["include"] = Json::array();
    for (const auto& x : o.include) {
        Json in = Json::object();
        in["path"] = u8(x.path);
        in["pattern"] = u8(x.pattern);
        in["subfolders"] = x.subfolders;
        j["include"].push_back(std::move(in));
    }
    j["keep_cookies"] = Json::array();
    for (const auto& x : o.keep_cookies) j["keep_cookies"].push_back(x);
    return j;
}

Options load_options() {
    const auto p = options_path();
    if (p.empty()) return {};
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    try {
        return options_from_json(Json::parse(ss.str()));
    } catch (...) {
        return {};
    }
}

bool save_options(const Options& o) {
    const auto p = options_path();
    if (p.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const auto tmp = std::filesystem::path(p.wstring() + L".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << options_to_json(o).dump(2);
        if (!out) return false;
    }
    return ::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool excluded(const Options& o, const std::wstring& path) {
    if (o.exclude.empty() || path.empty()) return false;
    const std::wstring p = fs::normcase(fs::normpath(path));
    for (const auto& x : o.exclude) {
        std::wstring e = fs::normcase(fs::normpath(x));
        while (e.size() > 3 && e.back() == L'\\') e.pop_back();
        if (p == e) return true;
        const std::wstring prefix = e.back() == L'\\' ? e : e + L"\\";
        if (p.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

bool cookie_kept(const Options& o, const std::string& host_in) {
    std::string host = host_in;
    while (!host.empty() && host.front() == '.') host.erase(host.begin());
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (auto site : o.keep_cookies) {
        while (!site.empty() && site.front() == '.') site.erase(site.begin());
        std::transform(site.begin(), site.end(), site.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (site.empty()) continue;
        if (host == site) return true;
        if (host.size() > site.size() && host.compare(host.size() - site.size(), site.size(), site) == 0 &&
            host[host.size() - site.size() - 1] == '.')
            return true;
    }
    return false;
}

// ---- cleaning one item ------------------------------------------------------------------------------

namespace {

Json new_stats() {
    Json s = cleaner::empty_stats();
    s["rows"] = 0;
    s["entries"] = 0;
    s["excluded"] = 0;
    s["backup"] = "";
    return s;
}

void add(Json& s, const char* k, std::int64_t n) { s[k] = s.value(k, std::int64_t{0}) + n; }

void fail(Json& s, const std::string& why) {
    add(s, "skipped", 1);
    if (s["errors"].size() < 5) s["errors"].push_back(why);
}

std::string str(const Json& j, const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : ""; }

void clean_files(const Json& it, const Options& o, Json& s) {
    const std::wstring root = u16(str(it, "root"));
    if (root.empty() || fs::islink(root)) {
        fail(s, u8(root) + ": left alone");
        return;
    }
    const std::wstring root_real = fs::normcase(fs::realpath(root));
    std::wstring prefix = root_real;
    while (!prefix.empty() && prefix.back() == L'\\') prefix.pop_back();
    prefix += L'\\';
    const double min_age = it.value("min_age", 0.0);
    const cleaner::SkipFn skip = [&o](const std::wstring& x) { return excluded(o, x); };
    for (const auto& pj : it["paths"]) {
        const std::wstring p = u16(pj.get<std::string>());
        const std::wstring real = fs::normcase(fs::realpath(p));
        if (!(real == root_real || real.rfind(prefix, 0) == 0)) {
            fail(s, u8(p) + ": outside " + str(it, "root") + " - left alone");
            continue;
        }
        if (excluded(o, p)) {
            add(s, "excluded", 1);
            continue;
        }
        cleaner::walk_clean(p, true, min_age, s, skip);
        if (it.value("rmdir", false) && real != root_real && real_dir(p)) ::RemoveDirectoryW(p.c_str());   // (only when empty)
    }
}

void clean_sql(const Json& it, const Options& o, Json& s) {
    const std::wstring db_path = u16(str(it, "db"));
    if (excluded(o, db_path)) {
        add(s, "excluded", 1);
        return;
    }
    Db db;
    if (!db.open(db_path, true)) {
        fail(s, str(it, "db") + ": " + db.error);
        return;
    }
    if (it["statements"].empty()) {   // (listed while its app had it locked)
        fail(s, it.value("label", std::string()) + ": was in use when scanned; close " + it.value("app", std::string("the app")) +
                    " and scan again");
        return;
    }
    std::vector<std::string> in_tx, after;
    for (const auto& x : it["statements"]) {
        const std::string sql = x.get<std::string>();
        (sql.rfind("VACUUM", 0) == 0 ? after : in_tx).push_back(sql);
    }
    const std::int64_t before = db.changes();
    if (!in_tx.empty()) {
        if (!db.exec("BEGIN IMMEDIATE")) {
            fail(s, str(it, "db") + ": in use (close the app first)");
            return;
        }
        for (const auto& sql : in_tx) {
            if (!db.exec(sql)) {
                const std::string why = db.error;
                db.exec("ROLLBACK");
                fail(s, str(it, "db") + ": " + why);
                return;
            }
        }
        if (!db.exec("COMMIT")) {
            db.exec("ROLLBACK");
            fail(s, str(it, "db") + ": " + db.error);
            return;
        }
    }
    const std::int64_t size_before = file_size(db_path);
    for (const auto& sql : after) {
        if (!db.exec(sql)) {
            fail(s, str(it, "db") + ": " + db.error);
            return;
        }
    }
    add(s, "rows", db.changes() - before);
    if (!after.empty()) {
        sqlite3_close_v2(static_cast<sqlite3*>(db.h));   // (closed, so the file shows its new size)
        db.h = nullptr;
        const std::int64_t size_after = file_size(db_path);
        if (size_before > size_after && size_after >= 0) add(s, "bytes", size_before - size_after);
    }
    add(s, "files", 0);
}

bool read_file(const std::wstring& path, std::string& out) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool write_file(const std::wstring& path, const std::string& data) {
    const std::wstring tmp = path + L".orbit-tmp";
    {
        std::ofstream out(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << data;
        if (!out) return false;
    }
    if (!::MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void clean_json(const Json& it, const Options& o, Json& s) {
    const std::wstring file = u16(str(it, "file"));
    if (excluded(o, file)) {
        add(s, "excluded", 1);
        return;
    }
    std::string text;
    if (!read_file(file, text)) {
        fail(s, str(it, "file") + ": can't be read");
        return;
    }
    Json j;
    try {
        j = Json::parse(text);
    } catch (...) {
        fail(s, str(it, "file") + ": not valid JSON, left alone");
        return;
    }
    std::int64_t removed = 0;
    for (const auto& path : it["keys"]) {
        Json* node = &j;
        for (size_t i = 0; node && i + 1 < path.size(); ++i) {
            const std::string k = path[i].get<std::string>();
            node = node->is_object() && node->contains(k) ? &(*node)[k] : nullptr;
        }
        if (node && node->is_object() && !path.empty() && node->erase(path.back().get<std::string>())) ++removed;
    }
    if (!removed) return;
    if (!write_file(file, j.dump())) {
        fail(s, str(it, "file") + ": can't be written (in use?)");
        return;
    }
    add(s, "entries", removed);
}

// Lines of a text file, each with its own line ending.
std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        size_t end = nl == std::string::npos ? text.size() : nl + 1;
        out.push_back(text.substr(start, end - start));
        start = end;
    }
    return out;
}

std::string trim_left(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

void clean_lines(const Json& it, const Options& o, Json& s) {
    const std::wstring file = u16(str(it, "file"));
    if (excluded(o, file)) {
        add(s, "excluded", 1);
        return;
    }
    std::string text;
    if (!read_file(file, text)) {
        fail(s, str(it, "file") + ": can't be read");
        return;
    }
    std::string out;
    std::int64_t removed = 0;
    for (const auto& line : split_lines(text)) {
        const std::string t = trim_left(line);
        bool drop = false;
        for (const auto& p : it["prefixes"])
            if (t.rfind(p.get<std::string>(), 0) == 0) drop = true;
        if (drop) ++removed;
        else out += line;
    }
    if (!removed) return;
    if (!write_file(file, out)) {
        fail(s, str(it, "file") + ": can't be written (in use?)");
        return;
    }
    add(s, "entries", removed);
}

void clean_ini(const Json& it, const Options& o, Json& s) {
    const std::wstring file = u16(str(it, "file"));
    if (excluded(o, file)) {
        add(s, "excluded", 1);
        return;
    }
    std::string text;
    if (!read_file(file, text)) {
        fail(s, str(it, "file") + ": can't be read");
        return;
    }
    const std::string want = "[" + str(it, "section") + "]";
    std::string out;
    bool in_section = false;
    std::int64_t removed = 0;
    for (const auto& line : split_lines(text)) {
        std::string t = trim_left(line);
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
        if (!t.empty() && t.front() == '[') in_section = _stricmp(t.c_str(), want.c_str()) == 0;
        bool drop = false;
        if (in_section && t.find('=') != std::string::npos) {
            std::string key = t.substr(0, t.find('='));
            while (!key.empty() && key.back() == ' ') key.pop_back();
            for (const auto& k : it["keys"])
                if (_stricmp(key.c_str(), k.get<std::string>().c_str()) == 0) drop = true;
        }
        if (drop) ++removed;
        else out += line;
    }
    if (!removed) return;
    if (!write_file(file, out)) {
        fail(s, str(it, "file") + ": can't be written (in use?)");
        return;
    }
    add(s, "entries", removed);
}

// A .reg backup of a key (as the Python app's Registry page makes them), in the Backups folder.
std::wstring backup_key(const std::wstring& mapped, std::string& error) {
    const auto base = settings_path();
    std::filesystem::path dir = base ? base->parent_path() / L"Backups" : std::filesystem::temp_directory_path() / L"Backups";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::wstring safe;
    for (wchar_t c : mapped) safe += (std::iswalnum(c) || c == L'.' || c == L'-') ? c : L'_';
    if (safe.size() > 120) safe = safe.substr(safe.size() - 120);
    SYSTEMTIME t;
    ::GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u-%03u_", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    const std::wstring file = (dir / (std::wstring(stamp) + safe + L".reg")).wstring();
    try {
        const auto r = run_cmd({"reg", "export", u8(mapped), u8(file), "/y"}, std::chrono::seconds(60));
        if (r.exit_code != 0 || file_size(file) < 0) {
            error = "couldn't back the key up first, so it was left alone: " + (r.err.empty() ? r.out : r.err).substr(0, 200);
            return L"";
        }
    } catch (const std::exception& e) {
        error = std::string("couldn't back the key up first, so it was left alone: ") + e.what();
        return L"";
    }
    return file;
}

void clean_reg(const Json& it, Json& s) {
    const std::wstring key = map_key(u16(str(it, "key")));
    HKEY h = open_key(key, it.value("tree", false) ? KEY_ALL_ACCESS : (KEY_READ | KEY_WRITE));
    if (!h) return;   // (already gone)
    std::string err;
    const std::wstring backup = backup_key(key, err);
    if (backup.empty()) {
        ::RegCloseKey(h);
        fail(s, err);
        return;
    }
    s["backup"] = u8(backup);
    std::int64_t removed = 0;
    if (it.value("tree", false)) {
        removed = value_count(key) + subkey_count(key);
        if (::RegDeleteTreeW(h, nullptr) != ERROR_SUCCESS) fail(s, str(it, "key") + ": couldn't be cleared");
    } else {
        std::vector<std::wstring> names;
        const bool all = it.contains("values") && it["values"].is_string() && it["values"] == "*";
        if (all) {
            wchar_t name[16384];
            for (DWORD i = 0;; ++i) {
                DWORD n = 16384;
                if (::RegEnumValueW(h, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                names.emplace_back(name, n);
            }
        } else if (it.contains("values") && it["values"].is_array()) {
            for (const auto& v : it["values"]) names.push_back(u16(v.get<std::string>()));
        }
        for (const auto& n : names)
            if (::RegDeleteValueW(h, n.c_str()) == ERROR_SUCCESS) ++removed;
    }
    ::RegCloseKey(h);
    add(s, "entries", removed);
}

void clean_path(const Json& it, Json& s) {
    const std::wstring key = map_key(u16(str(it, "key")));
    const std::wstring value = u16(str(it, "value"));
    HKEY h = open_key(key, KEY_READ | KEY_WRITE);
    if (!h) {
        fail(s, str(it, "key") + ": can't be opened (needs administrator?)");
        return;
    }
    DWORD type = 0, size = 0;
    if (::RegQueryValueExW(h, value.c_str(), nullptr, &type, nullptr, &size) != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        ::RegCloseKey(h);
        return;
    }
    std::wstring data(size / sizeof(wchar_t) + 1, L'\0');
    ::RegQueryValueExW(h, value.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(data.data()), &size);
    data.resize(wcsnlen(data.c_str(), data.size()));
    std::set<std::wstring> drop;
    for (const auto& r : it["remove"]) drop.insert(lower(u16(r.get<std::string>())));
    std::wstring out;
    std::int64_t removed = 0;
    std::wstringstream in(data);
    for (std::wstring part; std::getline(in, part, L';');) {
        if (drop.count(lower(part))) {
            ++removed;
            continue;
        }
        if (!out.empty()) out += L';';
        out += part;
    }
    if (!removed) {
        ::RegCloseKey(h);
        return;
    }
    std::string err;
    const std::wstring backup = backup_key(key, err);
    if (backup.empty()) {
        ::RegCloseKey(h);
        fail(s, err);
        return;
    }
    s["backup"] = u8(backup);
    if (::RegSetValueExW(h, value.c_str(), 0, type, reinterpret_cast<const BYTE*>(out.c_str()),
                         static_cast<DWORD>((out.size() + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) {
        fail(s, str(it, "key") + ": couldn't be written");
    } else {
        add(s, "entries", removed);
        if (!places().fake) {
            DWORD_PTR r;
            ::SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"),
                                  SMTO_ABORTIFHUNG, 2000, &r);
        }
    }
    ::RegCloseKey(h);
}

bool control_service(const wchar_t* name, bool start) {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = ::OpenServiceW(scm, name, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    bool ok = false;
    if (svc) {
        SERVICE_STATUS st{};
        ok = start ? ::StartServiceW(svc, 0, nullptr) != 0 : ::ControlService(svc, SERVICE_CONTROL_STOP, &st) != 0;
        if (!start) {
            for (int i = 0; i < 40 && ::QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) ::Sleep(100);
        }
        ::CloseServiceHandle(svc);
    }
    ::CloseServiceHandle(scm);
    return ok;
}

void clean_api(const Json& it, const Options& o, Json& s) {
    const std::string api = str(it, "api");
    if (places().fake) {   // (tests: never change the real PC)
        add(s, "entries", 1);
        return;
    }
    if (api == "clipboard") {
        if (::OpenClipboard(nullptr)) {
            if (::EmptyClipboard()) add(s, "entries", 1);
            ::CloseClipboard();
        } else {
            fail(s, "The clipboard is in use by another program");
        }
    } else if (api == "dns") {
        if (HMODULE dns = ::LoadLibraryW(L"dnsapi.dll")) {
            using Flush = BOOL(WINAPI*)();
            auto flush = reinterpret_cast<Flush>(::GetProcAddress(dns, "DnsFlushResolverCache"));
            if (flush && flush()) add(s, "entries", 1);
            else fail(s, "The DNS cache couldn't be flushed");
            ::FreeLibrary(dns);
        }
    } else if (api == "fontcache") {
        control_service(L"FontCache", false);
        Json files = Json::object();
        files["root"] = it["root"];
        files["paths"] = it["paths"];
        files["min_age"] = 0;
        files["rmdir"] = false;
        clean_files(files, o, s);
        control_service(L"FontCache", true);
    } else if (api == "eventlogs") {
        EVT_HANDLE en = ::EvtOpenChannelEnum(nullptr, 0);
        if (!en) {
            fail(s, "Event logs can't be listed (needs administrator)");
            return;
        }
        wchar_t name[512];
        DWORD used = 0;
        while (::EvtNextChannelPath(en, 512, name, &used)) {
            if (::EvtClearLog(nullptr, name, nullptr, 0)) add(s, "entries", 1);
        }
        ::EvtClose(en);
        s["bytes"] = it.value("bytes", std::int64_t{0});
    }
}

}  // namespace

Json clean(const Json& it, const Options& o) {
    Json s = new_stats();
    // An app that's open keeps its files locked or rewrites them: never clean under it.
    if (it.contains("processes") && it["processes"].is_array() && !it["processes"].empty()) {
        const auto procs = running();
        for (const auto& p : it["processes"]) {
            if (std::find(procs.begin(), procs.end(), p.get<std::string>()) != procs.end()) {
                fail(s, it.value("label", std::string()) + ": close " + it.value("app", std::string("the app")) + " first");
                return s;
            }
        }
    }
    const std::string kind = str(it, "kind");
    if (kind == "files") clean_files(it, o, s);
    else if (kind == "sql") clean_sql(it, o, s);
    else if (kind == "json") clean_json(it, o, s);
    else if (kind == "lines") clean_lines(it, o, s);
    else if (kind == "ini") clean_ini(it, o, s);
    else if (kind == "reg") clean_reg(it, s);
    else if (kind == "path") clean_path(it, s);
    else if (kind == "api") clean_api(it, o, s);
    else if (kind == "bin") {
        if (places().fake) return s;
        cleaner::recycle_empty(u16(str(it, "drive")));
        s["bytes"] = it.value("bytes", std::int64_t{0});
        s["files"] = it.value("files", std::int64_t{0});
    } else {
        fail(s, "unknown kind of item: " + kind);
    }
    return s;
}

}  // namespace orbit::clean
