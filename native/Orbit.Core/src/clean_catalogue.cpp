// Cleanup engine 2: every category and its read-only scan (see native/CLEAN_ENGINE_PLAN.md).
// Rules are written from where Windows and each app keep their data, checked on a real PC.
#include "clean_internal.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winevt.h>
#include <wrl/client.h>

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

#include "orbit/cleaner.h"
#include "orbit/fs.h"

namespace orbit::clean {

using namespace detail;

namespace {

using Items = Json;   // an array of items
using ScanFn = std::function<void(Items&, const Options&, const std::atomic<bool>*)>;

struct Def {
    Category cat;
    ScanFn scan;
};

constexpr double kDay = 86400;

std::wstring J(std::initializer_list<std::wstring> parts) {
    std::wstring out;
    for (const auto& p : parts) {
        if (p.empty() && out.empty()) return L"";
        out = out.empty() ? p : fs::join(out, p);
    }
    return out;
}

void push(Items& items, Json it) {
    if (!it.is_null()) items.push_back(std::move(it));
}

// The contents of a folder as one item (the folder itself stays).
void dir_item(Items& items, const std::string& label, const std::wstring& dir, const Options& o, double min_age = 0) {
    if (dir.empty() || !real_dir(dir)) return;
    push(items, files_item(label, {dir}, dir, min_age, false, o));
}

// Files matching a pattern in a folder, as one item.
void pattern_item(Items& items, const std::string& label, const std::wstring& dir, const std::wstring& pattern, bool subfolders,
                  const Options& o, double min_age = 0, const std::atomic<bool>* cancel = nullptr) {
    if (dir.empty() || !real_dir(dir)) return;
    push(items, files_item(label, match_files(dir, pattern, subfolders, cancel), dir, min_age, false, o));
}

// Single files in a folder (those that exist), as one item.
void named_files_item(Items& items, const std::string& label, const std::wstring& dir, std::initializer_list<const wchar_t*> names,
                      const Options& o) {
    if (dir.empty() || !real_dir(dir)) return;
    std::vector<std::wstring> paths;
    for (const wchar_t* n : names) {
        const std::wstring p = fs::join(dir, n);
        if (file_size(p) >= 0 && !real_dir(p)) paths.push_back(p);
    }
    push(items, files_item(label, paths, dir, 0, false, o));
}

// A private copy of a database (and its -wal / -journal) to read while its app has it open; removed
// when it goes out of scope. Empty when even copying is blocked (the app holds it exclusively).
struct DbSnapshot {
    std::wstring path, dir;
    explicit DbSnapshot(const std::wstring& db) {
        wchar_t tmp[MAX_PATH];
        ::GetTempPathW(MAX_PATH, tmp);
        GUID g;
        ::CoCreateGuid(&g);
        wchar_t gs[64];
        ::StringFromGUID2(g, gs, 64);
        dir = std::wstring(tmp) + L"orbit-scan-" + std::wstring(gs).substr(1, 8);
        if (!::CreateDirectoryW(dir.c_str(), nullptr)) {
            dir.clear();
            return;
        }
        const std::wstring copy = dir + L"\\db";
        if (!::CopyFileW(db.c_str(), copy.c_str(), FALSE)) return;
        for (const wchar_t* side : {L"-wal", L"-journal"})
            if (file_size(db + side) >= 0) ::CopyFileW((db + side).c_str(), (copy + side).c_str(), FALSE);
        path = copy;
    }
    ~DbSnapshot() {
        if (dir.empty()) return;
        for (const wchar_t* side : {L"", L"-wal", L"-journal", L"-shm"}) ::DeleteFileW((dir + L"\\db" + side).c_str());
        ::RemoveDirectoryW(dir.c_str());
    }
};

// SQL on a database: one item when the statements would remove something (rows counted by
// count_sql on a copy, so an app that has it open doesn't hold the scan up). When even a copy can't
// be made, the item is listed as in use (rows -1) and can only be cleaned after a scan with the app
// closed.
void sql_item(Items& items, const std::string& label, const std::wstring& db_path, const Options& o,
              const std::function<std::vector<std::string>(Db&)>& statements, const std::function<std::string(Db&)>& count_sql) {
    if (db_path.empty() || file_size(db_path) <= 0 || excluded(o, db_path) || cancelled()) return;
    std::int64_t rows = -1;
    std::vector<std::string> sql;
    {
        DbSnapshot snap(db_path);
        if (!snap.path.empty()) {
            Db db;
            if (!db.open(snap.path, true)) return;   // (our own copy; not a database we can read)
            sql = statements(db);
            if (sql.empty()) return;
            const std::string c = count_sql(db);
            if (!c.empty()) {
                const auto n = db.count(c);
                if (n) rows = *n;
            }
            if (rows == 0) return;
        }
    }
    Json it = Json::object();
    it["label"] = label;
    it["kind"] = "sql";
    it["db"] = u8(db_path);
    it["statements"] = sql;
    it["rows"] = rows;
    it["bytes"] = 0;
    it["files"] = 0;
    it["reveal"] = u8(db_path);
    items.push_back(std::move(it));
}

// DELETE FROM each of these tables that exists (in this order).
std::vector<std::string> deletes(Db& db, std::initializer_list<const char*> tables, const std::string& where = "") {
    std::vector<std::string> out;
    for (const char* t : tables)
        if (db.has_table(t)) out.push_back(std::string("DELETE FROM ") + t + where);
    return out;
}

void reg_item(Items& items, const std::string& label, const std::wstring& key, bool tree, const Json& values = "*") {
    const std::wstring mapped = map_key(key);
    std::int64_t n = 0;
    if (tree) {
        n = value_count(mapped) + subkey_count(mapped);
    } else if (values.is_string()) {
        n = value_count(mapped);
    } else {
        for (const auto& v : values)
            if (value_exists(mapped, u16(v.get<std::string>()))) ++n;
    }
    if (!n) return;
    Json it = Json::object();
    it["label"] = label;
    it["kind"] = "reg";
    it["key"] = u8(key);
    it["tree"] = tree;
    it["values"] = values;
    it["entries"] = n;
    it["bytes"] = 0;
    it["files"] = 0;
    it["where"] = u8(key);
    items.push_back(std::move(it));
}

Json api_item(const std::string& label, const std::string& api, std::int64_t bytes = 0) {
    Json it = Json::object();
    it["label"] = label;
    it["kind"] = "api";
    it["api"] = api;
    it["bytes"] = bytes;
    it["files"] = 0;
    it["entries"] = 1;
    return it;
}

std::string read_text(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ---- browsers -----------------------------------------------------------------------------------------

struct Chromium {
    const char* id;
    const char* name;
    bool roaming;          // user data under %APPDATA% (Opera) rather than %LOCALAPPDATA%
    const wchar_t* path;   // the user data folder (Opera: the profile itself)
    bool single;           // one profile, which is the user data folder
    const char* exe;
};

const std::vector<Chromium>& chromiums() {
    static const std::vector<Chromium> b = {
        {"chrome", "Chrome", false, L"Google\\Chrome\\User Data", false, "chrome.exe"},
        {"edge", "Edge", false, L"Microsoft\\Edge\\User Data", false, "msedge.exe"},
        {"brave", "Brave", false, L"BraveSoftware\\Brave-Browser\\User Data", false, "brave.exe"},
        {"vivaldi", "Vivaldi", false, L"Vivaldi\\User Data", false, "vivaldi.exe"},
        {"opera", "Opera", true, L"Opera Software\\Opera Stable", true, "opera.exe"},
        {"operagx", "Opera GX", true, L"Opera Software\\Opera GX Stable", true, "opera.exe"},
    };
    return b;
}

struct Profile {
    std::wstring dir;     // where its databases are
    std::wstring cache;   // where its cache folders are
    std::string name;     // what to call it
};

std::vector<Profile> chromium_profiles(const Chromium& b) {
    const Places& pl = places();
    const std::wstring base = b.roaming ? pl.roaming : pl.local;
    const std::wstring ud = J({base, b.path});
    std::vector<Profile> out;
    if (ud.empty() || !real_dir(ud)) return out;
    if (b.single) {
        out.push_back({ud, J({pl.local, b.path}), b.name});
        return out;
    }
    // Profile names as the browser shows them (Local State's profile.info_cache).
    Json info;
    try {
        const Json ls = Json::parse(read_text(fs::join(ud, L"Local State")));
        if (ls.contains("profile") && ls["profile"].contains("info_cache")) info = ls["profile"]["info_cache"];
    } catch (...) {
    }
    for (const auto& dir : cleaner::chromium_profiles(ud)) {
        const std::string folder = u8(fs::basename(dir));
        std::string name = folder;
        if (info.is_object() && info.contains(folder) && info[folder].contains("name") && info[folder]["name"].is_string() &&
            !info[folder]["name"].get<std::string>().empty())
            name = info[folder]["name"].get<std::string>();
        out.push_back({dir, dir, name});
    }
    return out;
}

std::wstring chromium_cookies(const std::wstring& dir) {
    const std::wstring n = J({dir, L"Network", L"Cookies"});
    return file_size(n) >= 0 ? n : J({dir, L"Cookies"});
}

std::string kept_where(const Options& o, const std::string& column) {
    std::string keep;
    for (auto site : o.keep_cookies) {
        std::string clean;
        for (char c : site)
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-') clean += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        while (!clean.empty() && clean.front() == '.') clean.erase(clean.begin());
        if (clean.empty()) continue;
        if (!keep.empty()) keep += " OR ";
        keep += "lower(" + column + ") = " + sql_quote(clean) + " OR lower(" + column + ") = " + sql_quote("." + clean) +
                " OR lower(" + column + ") LIKE " + sql_quote("%." + clean);
    }
    return keep.empty() ? "" : " WHERE NOT (" + keep + ")";
}

void add_chromium(std::vector<Def>& defs, const Chromium& b) {
    const std::string id = b.id, name = b.name;
    auto cat = [&](const char* what, const char* label, const char* desc, bool on, const char* warn = "") {
        Category c;
        c.id = id + "." + what;
        c.group = "Browsers";
        c.app = name;
        c.label = label;
        c.desc = desc;
        c.on = on;
        c.processes = {b.exe};
        c.warn = warn;
        return c;
    };
    const Chromium bb = b;
    defs.push_back({cat("cache", "Internet cache", "Copies of pages and images. Sites load a little slower once.", true),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            for (const wchar_t* leaf : {L"Cache", L"Code Cache", L"GPUCache", L"DawnCache", L"DawnGraphiteCache",
                                                        L"DawnWebGPUCache"})
                                dir_item(items, p.name + " \xC2\xB7 " + u8(leaf), fs::join(p.cache, leaf), o);
                            dir_item(items, p.name + " \xC2\xB7 Service worker cache", J({p.dir, L"Service Worker", L"CacheStorage"}), o);
                            dir_item(items, p.name + " \xC2\xB7 Service worker scripts", J({p.dir, L"Service Worker", L"ScriptCache"}), o);
                        }
                        if (!bb.single) {
                            const std::wstring ud = J({bb.roaming ? places().roaming : places().local, bb.path});
                            for (const wchar_t* leaf : {L"ShaderCache", L"GrShaderCache", L"GraphiteDawnCache"})
                                dir_item(items, u8(leaf), fs::join(ud, leaf), o);
                        }
                    }});
    defs.push_back({cat("history", "Internet history", "Sites you visited and what you typed in the address bar. Bookmarks stay.", true),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            sql_item(items, p.name + " \xC2\xB7 History", fs::join(p.dir, L"History"), o,
                                     [](Db& db) {
                                         return deletes(db, {"visits", "visit_source", "keyword_search_terms", "segment_usage", "segments",
                                                             "content_annotations", "context_annotations", "clusters_and_visits",
                                                             "cluster_keywords", "cluster_visit_duplicates", "clusters", "visited_links",
                                                             "urls"});
                                     },
                                     [](Db& db) { return db.has_table("urls") ? "SELECT COUNT(*) FROM urls" : ""; });
                            named_files_item(items, p.name + " \xC2\xB7 History files", p.dir,
                                             {L"Visited Links", L"Top Sites", L"Top Sites-journal", L"Shortcuts", L"Shortcuts-journal",
                                              L"Network Action Predictor", L"Network Action Predictor-journal"},
                                             o);
                        }
                    }});
    defs.push_back({cat("downloads", "Download history", "The list of files you downloaded. The files themselves stay.", true),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb))
                            sql_item(items, p.name + " \xC2\xB7 Downloads", fs::join(p.dir, L"History"), o,
                                     [](Db& db) { return deletes(db, {"downloads_url_chains", "downloads_slices", "downloads_reroute_info", "downloads"}); },
                                     [](Db& db) { return db.has_table("downloads") ? "SELECT COUNT(*) FROM downloads" : ""; });
                    }});
    defs.push_back({cat("cookies", "Cookies", "Signs you out of websites, except the sites in Cookies to keep.", true),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            const std::string where = kept_where(o, "host_key");
                            sql_item(items, p.name + " \xC2\xB7 Cookies", chromium_cookies(p.dir), o,
                                     [where](Db& db) { return deletes(db, {"cookies"}, where); },
                                     [where](Db& db) { return db.has_table("cookies") ? "SELECT COUNT(*) FROM cookies" + where : ""; });
                        }
                    }});
    defs.push_back({cat("session", "Session", "The tabs that reopen when the browser starts.", false),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            dir_item(items, p.name + " \xC2\xB7 Sessions", fs::join(p.dir, L"Sessions"), o);
                            named_files_item(items, p.name + " \xC2\xB7 Session files", p.dir,
                                             {L"Current Session", L"Current Tabs", L"Last Session", L"Last Tabs"}, o);
                        }
                    }});
    defs.push_back({cat("forms", "Saved form information", "What you typed into forms on websites. Addresses and cards stay.", false),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb))
                            sql_item(items, p.name + " \xC2\xB7 Form entries", fs::join(p.dir, L"Web Data"), o,
                                     [](Db& db) { return deletes(db, {"autofill", "autocomplete"}); },
                                     [](Db& db) {
                                         std::string c;
                                         if (db.has_table("autofill")) c = "(SELECT COUNT(*) FROM autofill)";
                                         if (db.has_table("autocomplete")) c += std::string(c.empty() ? "" : " + ") + "(SELECT COUNT(*) FROM autocomplete)";
                                         return c.empty() ? std::string() : "SELECT " + c;
                                     });
                    }});
    defs.push_back({cat("lastdir", "Last download location", "The folder the Save as box opens in next.", false),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            const std::wstring file = fs::join(p.dir, L"Preferences");
                            if (excluded(o, file)) continue;
                            Json prefs;
                            try {
                                prefs = Json::parse(read_text(file));
                            } catch (...) {
                                continue;
                            }
                            Json keys = Json::array();
                            for (const auto& [a, k] : {std::pair{"savefile", "default_directory"}, std::pair{"selectfile", "last_directory"}})
                                if (prefs.is_object() && prefs.contains(a) && prefs[a].is_object() && prefs[a].contains(k))
                                    keys.push_back(Json::array({a, k}));
                            if (keys.empty()) continue;
                            Json it = Json::object();
                            it["label"] = p.name + " \xC2\xB7 Last folders";
                            it["kind"] = "json";
                            it["file"] = u8(file);
                            it["keys"] = keys;
                            it["entries"] = keys.size();
                            it["bytes"] = 0;
                            it["files"] = 0;
                            it["reveal"] = u8(file);
                            items.push_back(std::move(it));
                        }
                    }});
    defs.push_back({cat("compact", "Compact databases", "Shrinks the browser's databases. Nothing in them is removed.", false),
                    [bb](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : chromium_profiles(bb)) {
                            for (const auto& db : {fs::join(p.dir, L"History"), fs::join(p.dir, L"Favicons"), fs::join(p.dir, L"Web Data"),
                                                   fs::join(p.dir, L"Shortcuts"), fs::join(p.dir, L"Top Sites"), chromium_cookies(p.dir)}) {
                                const std::int64_t size = file_size(db);
                                if (size <= 0 || excluded(o, db)) continue;
                                Json it = Json::object();
                                it["label"] = p.name + " \xC2\xB7 " + u8(fs::basename(db));
                                it["kind"] = "sql";
                                it["db"] = u8(db);
                                it["statements"] = Json::array({"VACUUM"});
                                it["rows"] = 0;
                                it["bytes"] = 0;
                                it["size"] = size;
                                it["files"] = 0;
                                it["reveal"] = u8(db);
                                items.push_back(std::move(it));
                            }
                        }
                    }});
}

// Firefox: every profile in profiles.ini.
std::vector<Profile> firefox_profiles() {
    const Places& pl = places();
    const std::wstring root = J({pl.roaming, L"Mozilla", L"Firefox"});
    std::vector<Profile> out;
    const std::string ini = read_text(fs::join(root, L"profiles.ini"));
    if (ini.empty()) return out;
    std::istringstream in(ini);
    std::string line, name, path;
    bool relative = true, in_profile = false;
    auto flush = [&] {
        if (in_profile && !path.empty()) {
            std::wstring rel = u16(path);
            std::replace(rel.begin(), rel.end(), L'/', L'\\');
            const std::wstring dir = relative ? fs::join(root, rel) : rel;
            const std::wstring cache = relative ? J({pl.local, L"Mozilla", L"Firefox", rel}) : dir;
            if (real_dir(dir)) out.push_back({dir, cache, name.empty() ? u8(fs::basename(dir)) : name});
        }
        name.clear();
        path.clear();
        relative = true;
    };
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line.front() == '[') {
            flush();
            in_profile = line.rfind("[Profile", 0) == 0;
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "Name") name = v;
        else if (k == "Path") path = v;
        else if (k == "IsRelative") relative = v == "1";
    }
    flush();
    return out;
}

void add_firefox(std::vector<Def>& defs) {
    auto cat = [](const char* what, const char* label, const char* desc, bool on) {
        Category c;
        c.id = std::string("firefox.") + what;
        c.group = "Browsers";
        c.app = "Firefox";
        c.label = label;
        c.desc = desc;
        c.on = on;
        c.processes = {"firefox.exe"};
        return c;
    };
    defs.push_back({cat("cache", "Internet cache", "Copies of pages and images. Sites load a little slower once.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles()) {
                            dir_item(items, p.name + " \xC2\xB7 cache2", fs::join(p.cache, L"cache2"), o);
                            dir_item(items, p.name + " \xC2\xB7 startupCache", fs::join(p.cache, L"startupCache"), o);
                            dir_item(items, p.name + " \xC2\xB7 thumbnails", fs::join(p.cache, L"thumbnails"), o);
                        }
                    }});
    defs.push_back({cat("history", "Internet history", "Sites you visited and what you typed in the address bar. Bookmarks stay.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles())
                            sql_item(items, p.name + " \xC2\xB7 History", fs::join(p.dir, L"places.sqlite"), o,
                                     [](Db& db) {
                                         std::vector<std::string> s;
                                         if (!db.has_table("moz_historyvisits") || !db.has_table("moz_places")) return s;
                                         s = deletes(db, {"moz_historyvisits", "moz_inputhistory", "moz_places_metadata_search_queries",
                                                          "moz_places_metadata"});
                                         // pages that are bookmarked or carry a download stay, without their visits
                                         std::string keep = "SELECT fk FROM moz_bookmarks WHERE fk IS NOT NULL";
                                         if (db.has_table("moz_annos")) keep += " UNION SELECT place_id FROM moz_annos";
                                         s.push_back("DELETE FROM moz_places WHERE id NOT IN (" + keep + ")");
                                         s.push_back("UPDATE moz_places SET visit_count = 0, last_visit_date = NULL");
                                         return s;
                                     },
                                     [](Db& db) { return db.has_table("moz_historyvisits") ? "SELECT COUNT(*) FROM moz_historyvisits" : ""; });
                    }});
    defs.push_back({cat("downloads", "Download history", "The list of files you downloaded. The files themselves stay.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const std::string where =
                            " WHERE anno_attribute_id IN (SELECT id FROM moz_anno_attributes WHERE name LIKE 'downloads/%')";
                        for (const auto& p : firefox_profiles())
                            sql_item(items, p.name + " \xC2\xB7 Downloads", fs::join(p.dir, L"places.sqlite"), o,
                                     [where](Db& db) {
                                         return db.has_table("moz_anno_attributes") ? deletes(db, {"moz_annos"}, where) : std::vector<std::string>{};
                                     },
                                     [where](Db& db) { return db.has_table("moz_anno_attributes") ? "SELECT COUNT(*) FROM moz_annos" + where : ""; });
                    }});
    defs.push_back({cat("cookies", "Cookies", "Signs you out of websites, except the sites in Cookies to keep.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const std::string where = kept_where(o, "host");
                        for (const auto& p : firefox_profiles())
                            sql_item(items, p.name + " \xC2\xB7 Cookies", fs::join(p.dir, L"cookies.sqlite"), o,
                                     [where](Db& db) { return deletes(db, {"moz_cookies"}, where); },
                                     [where](Db& db) { return db.has_table("moz_cookies") ? "SELECT COUNT(*) FROM moz_cookies" + where : ""; });
                    }});
    defs.push_back({cat("session", "Session", "The tabs that reopen when Firefox starts.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles()) {
                            named_files_item(items, p.name + " \xC2\xB7 Session", p.dir, {L"sessionstore.jsonlz4"}, o);
                            dir_item(items, p.name + " \xC2\xB7 Session backups", fs::join(p.dir, L"sessionstore-backups"), o);
                        }
                    }});
    defs.push_back({cat("forms", "Saved form information", "What you typed into forms on websites.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles())
                            sql_item(items, p.name + " \xC2\xB7 Form entries", fs::join(p.dir, L"formhistory.sqlite"), o,
                                     [](Db& db) { return deletes(db, {"moz_history_to_sources", "moz_sources", "moz_formhistory"}); },
                                     [](Db& db) { return db.has_table("moz_formhistory") ? "SELECT COUNT(*) FROM moz_formhistory" : ""; });
                    }});
    defs.push_back({cat("lastdir", "Last download location", "The folder the Save as box opens in next.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles()) {
                            const std::wstring file = fs::join(p.dir, L"prefs.js");
                            if (excluded(o, file)) continue;
                            const std::string text = read_text(file);
                            if (text.find("user_pref(\"browser.download.lastDir\"") == std::string::npos) continue;
                            Json it = Json::object();
                            it["label"] = p.name + " \xC2\xB7 Last folder";
                            it["kind"] = "lines";
                            it["file"] = u8(file);
                            it["prefixes"] = Json::array({"user_pref(\"browser.download.lastDir\""});
                            it["entries"] = 1;
                            it["bytes"] = 0;
                            it["files"] = 0;
                            it["reveal"] = u8(file);
                            items.push_back(std::move(it));
                        }
                    }});
    defs.push_back({cat("compact", "Compact databases", "Shrinks Firefox's databases. Nothing in them is removed.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& p : firefox_profiles()) {
                            for (const wchar_t* n : {L"places.sqlite", L"cookies.sqlite", L"formhistory.sqlite", L"favicons.sqlite"}) {
                                const std::wstring db = fs::join(p.dir, n);
                                const std::int64_t size = file_size(db);
                                if (size <= 0 || excluded(o, db)) continue;
                                Json it = Json::object();
                                it["label"] = p.name + " \xC2\xB7 " + u8(n);
                                it["kind"] = "sql";
                                it["db"] = u8(db);
                                it["statements"] = Json::array({"VACUUM"});
                                it["rows"] = 0;
                                it["bytes"] = 0;
                                it["size"] = size;
                                it["files"] = 0;
                                it["reveal"] = u8(db);
                                items.push_back(std::move(it));
                            }
                        }
                    }});
}

// ---- Windows Explorer and System ------------------------------------------------------------------

const wchar_t* kExplorer = L"HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer";

// A shortcut whose target is a missing file or folder on a fixed drive (network, removable, shell
// and app shortcuts are never judged broken).
bool broken_shortcut(const std::wstring& lnk) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(link.As(&file)) || FAILED(file->Load(lnk.c_str(), STGM_READ))) return false;
    wchar_t raw[MAX_PATH * 2] = {};
    if (link->GetPath(raw, MAX_PATH * 2, nullptr, SLGP_RAWPATH) != S_OK || !raw[0]) return false;
    wchar_t target[MAX_PATH * 2] = {};
    if (!::ExpandEnvironmentStringsW(raw, target, MAX_PATH * 2)) return false;
    const std::wstring t = target;
    if (t.size() < 3 || t[1] != L':' || t[2] != L'\\') return false;   // (UNC, relative, odd)
    if (t.find(L'%') != std::wstring::npos) return false;              // (a variable that isn't set)
    const std::wstring root = t.substr(0, 3);
    if (::GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return false;
    return ::GetFileAttributesW(t.c_str()) == INVALID_FILE_ATTRIBUTES && ::GetLastError() != ERROR_ACCESS_DENIED;
}

void shortcuts_item(Items& items, const std::string& label, const std::wstring& dir, bool subfolders, const Options& o,
                    const std::atomic<bool>* cancel) {
    if (dir.empty() || !real_dir(dir)) return;
    const HRESULT co = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::vector<std::wstring> broken;
    for (const auto& f : match_files(dir, L"*.lnk", subfolders, cancel)) {
        if (cancelled()) break;
        if (broken_shortcut(f)) broken.push_back(f);
    }
    if (SUCCEEDED(co)) ::CoUninitialize();
    push(items, files_item(label, broken, dir, 0, false, o));
}

void add_windows(std::vector<Def>& defs) {
    auto cat = [](const char* id, const char* group, const char* app, const char* label, const char* desc, bool on, bool admin = false,
                  const char* warn = "") {
        Category c;
        c.id = id;
        c.group = group;
        c.app = app;
        c.label = label;
        c.desc = desc;
        c.on = on;
        c.admin = admin;
        c.warn = warn;
        return c;
    };
    const std::wstring ex = kExplorer;

    // Windows Explorer
    defs.push_back({cat("explorer.recent", "Windows", "Windows Explorer", "Recent documents", "The Recent list in File Explorer and Start.", true),
                    [ex](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        pattern_item(items, "Recent items", J({places().roaming, L"Microsoft", L"Windows", L"Recent"}), L"*.lnk", false, o, 0, cancel);
                        reg_item(items, "Recent documents list", ex + L"\\RecentDocs", true);
                    }});
    defs.push_back({cat("explorer.run", "Windows", "Windows Explorer", "Run box history", "What you typed in the Run box (Win+R).", true),
                    [ex](Items& items, const Options&, const std::atomic<bool>*) { reg_item(items, "Run history", ex + L"\\RunMRU", false); }});
    defs.push_back({cat("explorer.mru", "Windows", "Windows Explorer", "Other Explorer history",
                        "Typed folder paths, File Explorer searches, Open and Save as boxes, mapped drive names.", false),
                    [ex](Items& items, const Options&, const std::atomic<bool>*) {
                        reg_item(items, "Typed folder paths", ex + L"\\TypedPaths", false);
                        reg_item(items, "File Explorer searches", ex + L"\\WordWheelQuery", true);
                        reg_item(items, "Files opened or saved", ex + L"\\ComDlg32\\OpenSavePidlMRU", true);
                        reg_item(items, "Folders opened or saved in", ex + L"\\ComDlg32\\LastVisitedPidlMRU", false);
                        reg_item(items, "Mapped drive names", ex + L"\\Map Network Drive MRU", false);
                    }});
    defs.push_back({cat("explorer.thumbs", "Windows", "Windows Explorer", "Thumbnail cache",
                        "Picture previews File Explorer made. It makes them again when needed.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        pattern_item(items, "Thumbnails", J({places().local, L"Microsoft", L"Windows", L"Explorer"}), L"thumbcache_*.db", false, o, 0, cancel);
                    }});
    defs.push_back({cat("explorer.jumplists", "Windows", "Windows Explorer", "Taskbar jump lists",
                        "Recent files in the taskbar's right-click menus.", false, false,
                        "Jump lists hold pinned items too: those go as well."),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        const std::wstring recent = J({places().roaming, L"Microsoft", L"Windows", L"Recent"});
                        pattern_item(items, "Automatic jump lists", fs::join(recent, L"AutomaticDestinations"), L"*.automaticDestinations-ms", false, o, 0, cancel);
                        pattern_item(items, "Custom jump lists", fs::join(recent, L"CustomDestinations"), L"*.customDestinations-ms", false, o, 0, cancel);
                    }});

    // System
    defs.push_back({cat("system.recycle", "System", "", "Recycle Bin", "Empties the Recycle Bin on every drive, for good.", true),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        if (places().fake) return;
                        for (const auto& root : places().drives) {
                            try {
                                const auto [size, n] = cleaner::recycle_info(root);
                                if (!n) continue;
                                Json it = Json::object();
                                it["label"] = "Recycle Bin on " + u8(root.substr(0, 2));
                                it["kind"] = "bin";
                                it["drive"] = u8(root);
                                it["bytes"] = size;
                                it["files"] = n;
                                it["where"] = u8(fs::join(root, L"$Recycle.Bin"));
                                items.push_back(std::move(it));
                            } catch (...) {
                            }
                        }
                    }});
    defs.push_back({cat("system.temp", "System", "", "Temporary files", "Left behind by Windows and apps. Anything from the last day stays.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        for (const auto& root : places().temp_roots) {
                            std::vector<fs::Entry> entries;
                            try {
                                entries = fs::scandir(root);
                            } catch (const fs::OsError&) {
                                continue;
                            }
                            std::vector<std::wstring> loose;
                            for (const auto& e : entries) {
                                if (cancel && *cancel) return;
                                if (e.is_symlink() || e.is_reparse()) continue;
                                if (e.is_dir()) push(items, files_item(u8(e.name), {e.path}, root, cleaner::kTempMinAge, true, o));
                                else loose.push_back(e.path);
                            }
                            const std::wstring where = fs::join(fs::basename(fs::dirname(root)), fs::basename(root));
                            push(items, files_item("Loose files in " + u8(where), loose, root, cleaner::kTempMinAge, false, o));
                        }
                    }});
    defs.push_back({cat("system.clipboard", "System", "", "Clipboard", "Whatever you last copied.", true),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        if (places().fake) {
                            items.push_back(api_item("Clipboard contents", "clipboard"));
                            return;
                        }
                        if (::CountClipboardFormats() > 0) items.push_back(api_item("Clipboard contents", "clipboard"));
                    }});
    defs.push_back({cat("system.dumps", "System", "", "Memory dumps", "Snapshots saved when something crashed.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const Places& pl = places();
                        dir_item(items, "App crash dumps", fs::join(pl.local, L"CrashDumps"), o);
                        dir_item(items, "Windows minidumps", fs::join(pl.windir, L"Minidump"), o);
                        if (!pl.windir.empty()) named_files_item(items, "Full crash dump (MEMORY.DMP)", pl.windir, {L"MEMORY.DMP"}, o);
                        pattern_item(items, "Live kernel reports", fs::join(pl.windir, L"LiveKernelReports"), L"*.dmp", true, o);
                    }});
    defs.push_back({cat("system.chkdsk", "System", "", "Chkdsk file fragments", "Pieces of damaged files Check Disk saved (FOUND.000).", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        for (const auto& root : places().drives) {
                            for (const auto& d : subdirs(root)) {
                                const std::wstring n = fs::basename(d);
                                if (n.size() == 9 && _wcsnicmp(n.c_str(), L"FOUND.", 6) == 0 && iswdigit(n[6]) && iswdigit(n[7]) && iswdigit(n[8]))
                                    push(items, files_item(u8(d), {d}, root, 0, true, o));
                            }
                        }
                    }});
    defs.push_back({cat("system.logs", "System", "", "Windows log files", "Logs Windows wrote while installing and repairing. Anything from the last day stays.",
                        true, true),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        const Places& pl = places();
                        if (pl.windir.empty()) return;
                        pattern_item(items, "Windows\\Logs (.log)", fs::join(pl.windir, L"Logs"), L"*.log", true, o, kDay, cancel);
                        pattern_item(items, "Windows\\Logs (.etl)", fs::join(pl.windir, L"Logs"), L"*.etl", true, o, kDay, cancel);
                        pattern_item(items, "Windows (.log)", pl.windir, L"*.log", false, o, kDay, cancel);
                        pattern_item(items, "Windows\\Debug", fs::join(pl.windir, L"Debug"), L"*.log", true, o, kDay, cancel);
                    }});
    defs.push_back({cat("system.wer", "System", "", "Windows error reporting", "Problem reports already sent or waiting to be sent.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const Places& pl = places();
                        for (const auto& [base, who] : {std::pair{pl.programdata, "all users"}, std::pair{pl.local, "you"}})
                            for (const wchar_t* leaf : {L"ReportArchive", L"ReportQueue", L"Temp"})
                                dir_item(items, std::string("Reports (") + who + ") \xC2\xB7 " + u8(leaf), J({base, L"Microsoft", L"Windows", L"WER", leaf}), o);
                    }});
    defs.push_back({cat("system.dns", "System", "", "DNS cache", "Remembered website addresses. Windows looks them up again.", true),
                    [](Items& items, const Options&, const std::atomic<bool>*) { items.push_back(api_item("DNS resolver cache", "dns")); }});
    defs.push_back({cat("system.fontcache", "System", "", "Font cache", "Windows rebuilds it; text may draw slowly for a moment.", false, true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const Places& pl = places();
                        const std::wstring dir = J({pl.windir, L"ServiceProfiles", L"LocalService", L"AppData", L"Local", L"FontCache"});
                        Json files = files_item("Font cache", match_files(dir, L"*.dat", false), dir, 0, false, o);
                        if (files.is_null()) return;
                        Json it = api_item("Font cache", "fontcache", files["bytes"].get<std::int64_t>());
                        it["files"] = files["files"];
                        it["paths"] = files["paths"];
                        it["root"] = files["root"];
                        items.push_back(std::move(it));
                    }});
    defs.push_back({cat("system.startmenu", "System", "", "Broken Start menu shortcuts", "Shortcuts to programs or files that are gone.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        shortcuts_item(items, "Your Start menu", places().start_menu, true, o, cancel);
                        shortcuts_item(items, "Everyone's Start menu", places().common_start_menu, true, o, cancel);
                    }});
    defs.push_back({cat("system.desktop", "System", "", "Broken desktop shortcuts", "Shortcuts to programs or files that are gone.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        shortcuts_item(items, "Your desktop", places().desktop, false, o, cancel);
                        shortcuts_item(items, "Public desktop", places().public_desktop, false, o, cancel);
                    }});
    defs.push_back({cat("system.inetcache", "System", "", "Windows web cache", "Downloads cached for Windows, Office and apps (INetCache).", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        dir_item(items, "INetCache", J({places().local, L"Microsoft", L"Windows", L"INetCache"}), o);
                    }});
    defs.push_back({cat("system.shaders", "System", "", "DirectX shader cache",
                        "Graphics shaders games rebuild when needed; their first launches may stutter.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) { dir_item(items, "D3DSCache", fs::join(places().local, L"D3DSCache"), o); }});
    defs.push_back({cat("system.delivery", "System", "", "Delivery Optimization files", "Update pieces Windows shares between PCs.", true, true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        dir_item(items, "Delivery Optimization cache",
                                 J({places().windir, L"ServiceProfiles", L"NetworkService", L"AppData", L"Local", L"Microsoft", L"Windows",
                                    L"DeliveryOptimization", L"Cache"}),
                                 o);
                    }});
    defs.push_back({cat("system.wudownload", "System", "", "Windows Update downloads",
                        "Update files already installed. Anything from the last week stays, so updates in progress aren't touched.", false, true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        dir_item(items, "SoftwareDistribution\\Download", J({places().windir, L"SoftwareDistribution", L"Download"}), o, 7 * kDay);
                    }});
}

// ---- apps -------------------------------------------------------------------------------------------

enum class Base { Local, Roaming, LocalLow, ProgramData };

std::wstring base_dir(Base b) {
    const Places& pl = places();
    switch (b) {
        case Base::Local: return pl.local;
        case Base::Roaming: return pl.roaming;
        case Base::LocalLow: return pl.locallow;
        case Base::ProgramData: return pl.programdata;
    }
    return L"";
}

struct AppCache {
    const char* id;
    const char* app;
    const char* label;
    const char* desc;
    bool on;
    std::vector<std::string> processes;
    std::vector<std::pair<Base, std::wstring>> dirs;   // folders whose contents go
};

const wchar_t* const kElectronCaches[] = {L"Cache", L"Code Cache", L"GPUCache", L"DawnCache", L"DawnGraphiteCache",
                                          L"DawnWebGPUCache", L"GrShaderCache", L"ShaderCache", L"GPUPersistentCache"};

std::vector<std::pair<Base, std::wstring>> electron(Base b, const std::wstring& folder) {
    std::vector<std::pair<Base, std::wstring>> out;
    for (const wchar_t* c : kElectronCaches) out.push_back({b, folder + L"\\" + c});
    return out;
}

template <typename... V>
std::vector<std::pair<Base, std::wstring>> cat_dirs(V... lists) {
    std::vector<std::pair<Base, std::wstring>> out;
    (out.insert(out.end(), lists.begin(), lists.end()), ...);
    return out;
}

void add_apps(std::vector<Def>& defs) {
    using L = std::vector<std::pair<Base, std::wstring>>;
    const std::vector<AppCache> caches = {
        {"office.wef", "Office", "Add-in cache", "Office add-ins downloaded for Word, Excel and Outlook.", true, {},
         L{{Base::Local, L"Microsoft\\Office\\16.0\\Wef"}}},
        {"acrobat.cache", "Adobe Acrobat", "Cache", "Pages and fonts Acrobat cached.", true, {"acrobat.exe", "acrord32.exe"},
         L{{Base::Local, L"Adobe\\Acrobat\\DC\\Cache"}, {Base::Roaming, L"Adobe\\Acrobat\\DC\\Cache"}}},
        {"adobe.media", "Adobe", "Media cache", "Premiere and After Effects preview files. They're remade when needed.", true,
         {"adobe premiere pro.exe", "afterfx.exe"},
         L{{Base::Roaming, L"Adobe\\Common\\Media Cache Files"}, {Base::Roaming, L"Adobe\\Common\\Media Cache"}}},
        {"spotify.cache", "Spotify", "Cache", "Songs and pictures Spotify cached (not your downloads).", true, {"spotify.exe"},
         L{{Base::Local, L"Spotify\\Data"}, {Base::Local, L"Spotify\\Browser\\Cache"}}},
        {"discord.cache", "Discord", "Cache", "Images and files Discord cached.", true, {"discord.exe"}, electron(Base::Roaming, L"discord")},
        {"teams.cache", "Microsoft Teams", "Cache", "Pictures and files Teams cached.", true, {"teams.exe", "ms-teams.exe"},
         cat_dirs(electron(Base::Roaming, L"Microsoft\\Teams"),
                  electron(Base::Local, L"Packages\\MSTeams_8wekyb3d8bbwe\\LocalCache\\Microsoft\\MSTeams\\EBWebView\\Default"))},
        {"zoom.logs", "Zoom", "Logs", "Zoom's log files.", true, {"zoom.exe"}, L{{Base::Roaming, L"Zoom\\logs"}}},
        {"java.cache", "Java", "Cache", "Applets and apps Java downloaded.", true, {}, L{{Base::LocalLow, L"Sun\\Java\\Deployment\\cache"}}},
        {"nvidia.installers", "NVIDIA", "Used driver installers", "Driver packages NVIDIA's app downloaded and already installed.", true, {},
         L{{Base::ProgramData, L"NVIDIA Corporation\\Downloader"}}},
        {"nvidia.cache", "NVIDIA", "Shader cache", "Shaders the driver rebuilds; games' first launches may stutter.", false, {},
         L{{Base::Local, L"NVIDIA\\DXCache"}, {Base::Local, L"NVIDIA\\GLCache"}, {Base::LocalLow, L"NVIDIA\\PerDriverVersion\\DXCache"}}},
        {"amd.cache", "AMD", "Shader cache", "Shaders the driver rebuilds; games' first launches may stutter.", false, {},
         L{{Base::Local, L"AMD\\DxCache"}, {Base::Local, L"AMD\\DxcCache"}, {Base::Local, L"AMD\\GLCache"}, {Base::Local, L"AMD\\VkCache"}}},
        {"claude.cache", "Claude", "Cache", "Pictures and data the Claude app cached. Your chats stay.", true, {"claude.exe"},
         electron(Base::Roaming, L"Claude")},
        {"chatgpt.cache", "ChatGPT", "Cache", "Pictures and data the ChatGPT app cached. Your chats stay.", true, {"chatgpt.exe"},
         electron(Base::Roaming, L"ChatGPT")},
        {"vscode.cache", "Visual Studio Code", "Cache and logs", "Caches and logs VS Code rebuilds. Settings and extensions stay.", true,
         {"code.exe"},
         cat_dirs(electron(Base::Roaming, L"Code"),
                  L{{Base::Roaming, L"Code\\CachedData"}, {Base::Roaming, L"Code\\CachedExtensionVSIXs"}, {Base::Roaming, L"Code\\logs"}})},
        {"slack.cache", "Slack", "Cache", "Pictures and files Slack cached.", true, {"slack.exe"}, electron(Base::Roaming, L"Slack")},
    };
    for (const auto& a : caches) {
        Category c;
        c.id = a.id;
        c.group = "Apps";
        c.app = a.app;
        c.label = a.label;
        c.desc = a.desc;
        c.on = a.on;
        c.processes = a.processes;
        const auto dirs = a.dirs;
        defs.push_back({c, [dirs](Items& items, const Options& o, const std::atomic<bool>*) {
                            for (const auto& [b, rel] : dirs) {
                                const std::wstring base = base_dir(b);
                                if (base.empty()) continue;
                                dir_item(items, u8(rel), fs::join(base, rel), o);
                            }
                        }});
    }

    auto cat = [](const char* id, const char* app, const char* label, const char* desc, bool on, std::vector<std::string> procs = {}) {
        Category c;
        c.id = id;
        c.group = "Apps";
        c.app = app;
        c.label = label;
        c.desc = desc;
        c.on = on;
        c.processes = std::move(procs);
        return c;
    };
    defs.push_back({cat("office.recent", "Office", "Recent files", "The recent files Word, Excel and PowerPoint list.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        pattern_item(items, "Office recent files", J({places().roaming, L"Microsoft", L"Office", L"Recent"}), L"*.lnk", false, o);
                    }});
    defs.push_back({cat("steam.cache", "Steam", "Web cache and logs", "Steam's store pages cache, logs and crash dumps. Games stay.", true,
                        {"steam.exe", "steamwebhelper.exe"}),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        dir_item(items, "htmlcache", J({places().local, L"Steam", L"htmlcache"}), o);
                        std::wstring steam = places().program_files_x86.empty() ? L"" : fs::join(places().program_files_x86, L"Steam");
                        if (HKEY h = open_key(map_key(L"HKCU\\Software\\Valve\\Steam"), KEY_READ)) {
                            wchar_t buf[MAX_PATH];
                            DWORD size = sizeof buf, type = 0;
                            if (::RegQueryValueExW(h, L"SteamPath", nullptr, &type, reinterpret_cast<BYTE*>(buf), &size) == ERROR_SUCCESS && type == REG_SZ) {
                                steam = buf;
                                std::replace(steam.begin(), steam.end(), L'/', L'\\');
                            }
                            ::RegCloseKey(h);
                        }
                        if (steam.empty()) return;
                        dir_item(items, "Steam logs", fs::join(steam, L"logs"), o);
                        dir_item(items, "Steam crash dumps", fs::join(steam, L"dumps"), o);
                    }});
    defs.push_back({cat("vlc.recent", "VLC", "Recent media", "The files and streams VLC lists as recent.", false, {"vlc.exe"}),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const std::wstring file = J({places().roaming, L"vlc", L"vlc-qt-interface.ini"});
                        if (excluded(o, file)) return;
                        const std::string text = read_text(file);
                        const auto sec = text.find("[RecentsMRU]");
                        if (sec == std::string::npos) return;
                        const auto end = text.find("\n[", sec + 1);
                        const std::string body = text.substr(sec, end == std::string::npos ? std::string::npos : end - sec);
                        if (body.find("\nlist=") == std::string::npos || body.find("\nlist=\r") != std::string::npos ||
                            body.find("\nlist=@Invalid()") != std::string::npos)
                            return;
                        Json it = Json::object();
                        it["label"] = "VLC recent media";
                        it["kind"] = "ini";
                        it["file"] = u8(file);
                        it["section"] = "RecentsMRU";
                        it["keys"] = Json::array({"list", "times"});
                        it["entries"] = 1;
                        it["bytes"] = 0;
                        it["files"] = 0;
                        it["reveal"] = u8(file);
                        items.push_back(std::move(it));
                    }});
    defs.push_back({cat("wmp.recent", "Windows Media Player", "Recent media", "The files and addresses Windows Media Player lists as recent.", false,
                        {"wmplayer.exe"}),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        reg_item(items, "Recent files", L"HKCU\\Software\\Microsoft\\MediaPlayer\\Player\\RecentFileList", false);
                        reg_item(items, "Recent addresses", L"HKCU\\Software\\Microsoft\\MediaPlayer\\Player\\RecentURLList", false);
                    }});
    defs.push_back({cat("store.cache", "Microsoft Store apps", "Web caches and temp", "Temporary files and web caches of Store apps.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        for (const auto& pkg : subdirs(fs::join(places().local, L"Packages"))) {
                            if (cancel && *cancel) return;
                            std::vector<std::wstring> paths;
                            for (const auto& rel : {J({pkg, L"AC", L"INetCache"}), J({pkg, L"AC", L"Temp"}), fs::join(pkg, L"TempState")})
                                if (real_dir(rel)) paths.push_back(rel);
                            push(items, files_item(u8(fs::basename(pkg)), paths, pkg, 0, false, o));
                        }
                    }});
    defs.push_back({cat("dev.caches", "Developer tools", "Package caches", "npm, Yarn, pip, uv, NuGet, Gradle, Go, Cargo and Composer downloads.", false),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        const Places& pl = places();
                        const std::vector<std::pair<const char*, std::wstring>> all = {
                            {"npm cache", fs::join(pl.local, L"npm-cache")}, {"npm cache", fs::join(pl.roaming, L"npm-cache")},
                            {"Yarn cache", J({pl.local, L"Yarn", L"Cache"})}, {"pip cache", J({pl.local, L"pip", L"Cache"})},
                            {"uv cache", J({pl.local, L"uv", L"cache"})}, {"NuGet HTTP cache", J({pl.local, L"NuGet", L"v3-cache"})},
                            {"NuGet plugins cache", J({pl.local, L"NuGet", L"plugins-cache"})},
                            {"Gradle caches", J({pl.home, L".gradle", L"caches"})}, {"Go build cache", fs::join(pl.local, L"go-build")},
                            {"Cargo download cache", J({pl.home, L".cargo", L"registry", L"cache"})},
                            {"Composer cache", fs::join(pl.local, L"Composer")}};
                        std::set<std::wstring> seen;
                        for (const auto& [label, path] : all)
                            if (!path.empty() && seen.insert(fs::normcase(path)).second) dir_item(items, label, path, o);
                    }});
}

// ---- advanced -----------------------------------------------------------------------------------------

void add_advanced(std::vector<Def>& defs) {
    auto cat = [](const char* id, const char* label, const char* desc, bool admin = false, const char* warn = "") {
        Category c;
        c.id = id;
        c.group = "Advanced";
        c.label = label;
        c.desc = desc;
        c.admin = admin;
        c.warn = warn;
        return c;
    };
    const std::wstring ex = kExplorer;
    defs.push_back({cat("adv.eventlogs", "Windows event logs", "Every log in Event Viewer. Troubleshooting history goes with them.", true,
                        "Event Viewer's history is cleared for good."),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        if (places().fake) return;
                        EVT_HANDLE en = ::EvtOpenChannelEnum(nullptr, 0);
                        if (!en) return;
                        std::int64_t bytes = 0, logs = 0;
                        wchar_t name[512];
                        DWORD used = 0;
                        while (::EvtNextChannelPath(en, 512, name, &used)) {
                            EVT_HANDLE log = ::EvtOpenLog(nullptr, name, EvtOpenChannelPath);
                            if (!log) continue;
                            EVT_VARIANT v[2];
                            DWORD need = 0;
                            if (::EvtGetLogInfo(log, EvtLogNumberOfLogRecords, sizeof(EVT_VARIANT), v, &need) && v[0].UInt64Val > 0) {
                                ++logs;
                                if (::EvtGetLogInfo(log, EvtLogFileSize, sizeof(EVT_VARIANT), v, &need)) bytes += static_cast<std::int64_t>(v[0].UInt64Val);
                            }
                            ::EvtClose(log);
                        }
                        ::EvtClose(en);
                        if (logs) {
                            Json it = api_item("Event logs with entries", "eventlogs", bytes);
                            it["entries"] = logs;
                            items.push_back(std::move(it));
                        }
                    }});
    defs.push_back({cat("adv.prefetch", "Old Prefetch data", "Start-up hints for programs not run in 30 days.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>*) {
                        pattern_item(items, "Prefetch", fs::join(places().windir, L"Prefetch"), L"*.pf", false, o, 30 * kDay);
                    }});
    defs.push_back({cat("adv.menuorder", "Menu order cache", "How you arranged the Start menu's folders (Windows puts them in order again)."),
                    [ex](Items& items, const Options&, const std::atomic<bool>*) { reg_item(items, "Menu order", ex + L"\\MenuOrder", true); }});
    defs.push_back({cat("adv.tray", "Tray notifications cache", "The list of icons the notification area remembers, old ones included."),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        reg_item(items, "Notification area icons",
                                 L"HKCU\\Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\TrayNotify", false,
                                 Json::array({"IconStreams", "PastIconsStream"}));
                    }});
    defs.push_back({cat("adv.windows", "Window size and location cache", "How each folder's window was sized and viewed. Folders open with the defaults."),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        for (const std::wstring base : {std::wstring(L"HKCU\\Software\\Microsoft\\Windows\\Shell"),
                                                        std::wstring(L"HKCU\\Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell")}) {
                            reg_item(items, "Folder views (" + std::string(base.find(L"Classes") != std::wstring::npos ? "local" : "roaming") + ")",
                                     base + L"\\Bags", true);
                            reg_item(items, "Folder list (" + std::string(base.find(L"Classes") != std::wstring::npos ? "local" : "roaming") + ")",
                                     base + L"\\BagMRU", true);
                        }
                    }});
    defs.push_back({cat("adv.userassist", "UserAssist history", "Which programs you started and how often (Windows uses it for Start's suggestions)."),
                    [ex](Items& items, const Options&, const std::atomic<bool>*) {
                        const std::wstring ua = ex + L"\\UserAssist";
                        HKEY h = open_key(map_key(ua), KEY_READ);
                        if (!h) return;
                        wchar_t name[256];
                        for (DWORD i = 0;; ++i) {
                            DWORD n = 256;
                            if (::RegEnumKeyExW(h, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                            reg_item(items, "UserAssist " + u8(std::wstring(name, n)), ua + L"\\" + std::wstring(name, n) + L"\\Count", false);
                        }
                        ::RegCloseKey(h);
                    }});
    defs.push_back({cat("adv.path", "Missing PATH folders", "Folders in your PATH that no longer exist (backed up first; network and removable drives are kept).",
                        false, "Programs looking for tools in those folders already can't find them."),
                    [](Items& items, const Options&, const std::atomic<bool>*) {
                        for (const auto& [key, label] : {std::pair{std::wstring(L"HKCU\\Environment"), "Your PATH"},
                                                         std::pair{std::wstring(L"HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment"),
                                                                   "Everyone's PATH"}}) {
                            HKEY h = open_key(map_key(key), KEY_READ);
                            if (!h) continue;
                            DWORD type = 0, size = 0;
                            std::wstring data;
                            if (::RegQueryValueExW(h, L"Path", nullptr, &type, nullptr, &size) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
                                data.assign(size / sizeof(wchar_t) + 1, L'\0');
                                ::RegQueryValueExW(h, L"Path", nullptr, &type, reinterpret_cast<BYTE*>(data.data()), &size);
                                data.resize(wcsnlen(data.c_str(), data.size()));
                            }
                            ::RegCloseKey(h);
                            Json gone = Json::array();
                            std::wstringstream in(data);
                            for (std::wstring part; std::getline(in, part, L';');) {
                                if (part.empty()) continue;
                                wchar_t full[MAX_PATH * 2] = {};
                                if (!::ExpandEnvironmentStringsW(part.c_str(), full, MAX_PATH * 2)) continue;
                                const std::wstring f = full;
                                if (f.find(L'%') != std::wstring::npos || f.size() < 3 || f[1] != L':') continue;
                                if (::GetDriveTypeW(f.substr(0, 3).c_str()) != DRIVE_FIXED) continue;
                                if (::GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES && ::GetLastError() != ERROR_ACCESS_DENIED)
                                    gone.push_back(u8(part));
                            }
                            if (gone.empty()) continue;
                            Json it = Json::object();
                            it["label"] = label;
                            it["kind"] = "path";
                            it["key"] = u8(key);
                            it["value"] = "Path";
                            it["remove"] = gone;
                            it["entries"] = gone.size();
                            it["bytes"] = 0;
                            it["files"] = 0;
                            it["where"] = u8(key);
                            it["detail"] = gone;
                            items.push_back(std::move(it));
                        }
                    }});
    defs.push_back({cat("adv.iis", "IIS log files", "Web server logs of Internet Information Services.", true),
                    [](Items& items, const Options& o, const std::atomic<bool>* cancel) {
                        const std::wstring drive = places().systemdrive.empty() ? L"" : places().systemdrive + L"\\";
                        pattern_item(items, "IIS logs", J({drive, L"inetpub", L"logs", L"LogFiles"}), L"*.log", true, o, 0, cancel);
                    }});
}

void add_includes(std::vector<Def>& defs, const Options& o) {
    for (size_t i = 0; i < o.include.size(); ++i) {
        const Include in = o.include[i];
        Category c;
        c.id = "include." + std::to_string(i);
        c.group = "Your folders";
        c.label = u8(in.path);
        c.desc = std::string(in.subfolders ? "Files and subfolders" : "Files") + " matching " + u8(in.pattern);
        c.on = true;
        defs.push_back({c, [in](Items& items, const Options& opts, const std::atomic<bool>* cancel) {
                            if (!real_dir(in.path)) return;
                            Json it = files_item(u8(in.path), match_files(in.path, in.pattern, in.subfolders, cancel), in.path, 0, false, opts);
                            push(items, std::move(it));
                        }});
    }
}

std::vector<Def> all_defs(const Options& o) {
    std::vector<Def> defs;
    for (const auto& b : chromiums()) add_chromium(defs, b);
    add_firefox(defs);
    add_windows(defs);
    add_apps(defs);
    add_advanced(defs);
    add_includes(defs, o);
    return defs;
}

}  // namespace

std::vector<Category> catalogue(const Options& o) {
    std::vector<Category> out;
    for (auto& d : all_defs(o)) out.push_back(std::move(d.cat));
    return out;
}

const Category* find_category(const std::vector<Category>& cats, const std::string& id) {
    for (const auto& c : cats)
        if (c.id == id) return &c;
    return nullptr;
}

Json scan(const std::string& id, const Options& o, const std::atomic<bool>* cancel) {
    Json items = Json::array();
    for (auto& d : all_defs(o)) {
        if (d.cat.id != id) continue;
        struct Scope {   // (measuring walks on this thread watch the Stop flag while the scan runs)
            explicit Scope(const std::atomic<bool>* c) { t_cancel = c; }
            ~Scope() { t_cancel = nullptr; }
        } scope(cancel);
        if (cancel && *cancel) return items;
        d.scan(items, o, cancel);
        if (cancel && *cancel) return Json::array();   // (a stopped scan's partial numbers aren't shown)
        // Each item carries what the page needs: its category, the app that must be closed, a key it's
        // protected by, and where it is.
        for (auto& it : items) {
            it["category"] = id;
            if (!d.cat.processes.empty()) {
                it["processes"] = d.cat.processes;
                it["app"] = d.cat.app;
            }
            std::string where = it.contains("where") ? it["where"].get<std::string>()
                              : it.contains("db")    ? it["db"].get<std::string>()
                              : it.contains("file")  ? it["file"].get<std::string>()
                              : it.contains("paths") && !it["paths"].empty() ? it["paths"][0].get<std::string>()
                                                                             : it.value("label", std::string());
            if (!it.contains("where")) it["where"] = where;
            it["_key"] = id + ":" + u8(lower(u16(where))) + ":" + it.value("label", std::string());
        }
        std::stable_sort(items.begin(), items.end(), [](const Json& a, const Json& b) {
            return a.value("bytes", std::int64_t{0}) > b.value("bytes", std::int64_t{0});
        });
        break;
    }
    return items;
}

Json cookie_sites() {
    std::map<std::string, std::pair<std::int64_t, std::set<std::string>>> sites;
    auto site_of = [](std::string host) {
        while (!host.empty() && host.front() == '.') host.erase(host.begin());
        std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // the last two labels (three for country domains like co.uk)
        std::vector<std::string> parts;
        std::stringstream ss(host);
        for (std::string p; std::getline(ss, p, '.');) parts.push_back(p);
        if (parts.size() <= 2) return host;
        size_t keep = 2;
        if (parts.back().size() == 2 && parts[parts.size() - 2].size() <= 3) keep = 3;
        std::string out;
        for (size_t i = parts.size() - (std::min)(keep, parts.size()); i < parts.size(); ++i) out += (out.empty() ? "" : ".") + parts[i];
        return out;
    };
    auto read = [&](const std::wstring& db_path, const char* table, const char* column, const std::string& browser) {
        Db db;
        if (!db.open(db_path, false) || !db.has_table(table)) return;
        for (const auto& [host, n] : db.group_count(std::string("SELECT ") + column + ", COUNT(*) FROM " + table + " GROUP BY " + column)) {
            auto& s = sites[site_of(host)];
            s.first += n;
            s.second.insert(browser);
        }
    };
    for (const auto& b : chromiums())
        for (const auto& p : chromium_profiles(b)) read(chromium_cookies(p.dir), "cookies", "host_key", b.name);
    for (const auto& p : firefox_profiles()) read(fs::join(p.dir, L"cookies.sqlite"), "moz_cookies", "host", "Firefox");
    Json out = Json::array();
    for (const auto& [site, v] : sites) {
        if (site.empty()) continue;
        Json s = Json::object();
        s["site"] = site;
        s["cookies"] = v.first;
        s["browsers"] = Json::array();
        for (const auto& b : v.second) s["browsers"].push_back(b);
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace orbit::clean
