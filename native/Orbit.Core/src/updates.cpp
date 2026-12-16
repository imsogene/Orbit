#include "orbit/updates.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/http.h"
#include "orbit/process.h"
#include "orbit/winget.h"
#include "orbit/winget_backend.h"
#include "orbit/winutil.h"

namespace orbit::updates {
namespace {

using fs::utf8;
using fs::wide;

const char* kPythonReleases = "https://endoflife.date/api/python.json";
const char* kPythonDownloads = "https://www.python.org/downloads/";
const char* kPipJson = "https://pypi.org/pypi/pip/json";
const char* kPipPage = "https://pypi.org/project/pip/";
const char* kNodeIndex = "https://nodejs.org/dist/index.json";
const char* kNodeEol = "https://endoflife.date/api/nodejs.json";
const char* kNodeDownloads = "https://nodejs.org/en/download";
const char* kNpmLatest = "https://registry.npmjs.org/npm/latest";
const char* kNpmPage = "https://www.npmjs.com/package/npm";
const char* kDotnetDownloads = "https://dotnet.microsoft.com/download/dotnet";
const char* kVcPage = "https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist";
const std::vector<std::string> kDotnetIndex = {
    "https://builds.dotnet.microsoft.com/dotnet/release-metadata/releases-index.json",
    "https://dotnetcli.blob.core.windows.net/dotnet/release-metadata/releases-index.json"};

std::string s8(const Json& e, const char* k) {
    return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : std::string();
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s, const char* chars = " \t\r\n") {
    size_t a = s.find_first_not_of(chars), b = s.find_last_not_of(chars);
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string today() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

bool vless(const std::string& a, const std::string& b, size_t n = 4) { return vkey(a, n) < vkey(b, n); }

// The leading numbers of a version, as ints (vkey with numbers).
std::vector<long long> vnums(const std::string& v, size_t n) {
    std::vector<long long> out;
    for (auto& p : vkey(v, n).parts) out.push_back(p.empty() ? 0 : std::atoll(p.c_str()));
    return out;
}

bool has_version(const std::string& v) {
    return v.find_first_of("0123456789") != std::string::npos && lower(trim(v)) != "unknown" && trim(v) != "-";
}

bool is_eol(const Json& e) {
    if (!e.contains("eol")) return false;
    const Json& v = e["eol"];
    return (v.is_boolean() && v.get<bool>()) || (v.is_string() && v.get<std::string>() <= today());
}

std::string str_of(const Json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null()) return "None";
    if (v.is_number_float()) {
        std::ostringstream o;
        o << v.get<double>();
        return o.str();
    }
    return v.dump();
}

// shutil.which for a bare name (PATH + PATHEXT).
std::wstring which(const std::wstring& name) {
    std::vector<std::wstring> exts{L""};
    if (fs::splitext(name).second.empty()) {
        exts.clear();
        std::wstringstream ss(fs::env_or(L"PATHEXT", L".COM;.EXE;.BAT;.CMD"));
        std::wstring e;
        while (std::getline(ss, e, L';'))
            if (!e.empty()) exts.push_back(e);
    }
    std::wstringstream ps(fs::env_or(L"PATH"));
    std::wstring dir;
    while (std::getline(ps, dir, L';')) {
        if (dir.empty()) continue;
        for (auto& e : exts) {
            std::wstring p = fs::join(dir, name + e);
            if (fs::isfile(p)) return p;
        }
    }
    return {};
}

std::string read_text(const std::wstring& path, size_t limit = 1 << 20) {
    std::ifstream f(std::filesystem::path(path), std::ios::binary);
    if (!f) return {};
    std::string s(limit, '\0');
    f.read(s.data(), static_cast<std::streamsize>(limit));
    s.resize(static_cast<size_t>(f.gcount()));
    return s;
}

// The Windows Store "app execution alias" stubs (0-byte links in WindowsApps) aren't programs.
bool is_alias_stub(const std::wstring& path) {
    return fs::py_lower(path).find(L"\\microsoft\\windowsapps\\") != std::wstring::npos;
}

}  // namespace

// ---- helpers ------------------------------------------------------------------------------------------------

std::string clean_app_name(const std::string& name) {
    std::wstring n = wide(name);
    static const std::wregex bits(LR"([\(\[]?\b(x64|x86|amd64|arm64|64-bit|32-bit|64 bit|32 bit)\b[\)\]]?)", std::regex::icase);
    n = std::regex_replace(n, bits, L" ");
    size_t a = n.find_first_not_of(L" \t\r\n"), b = n.find_last_not_of(L" \t\r\n");
    n = a == std::wstring::npos ? L"" : n.substr(a, b - a + 1);
    static const std::wregex ver(LR"(\s+v?\d+(\.\d+)+\S*\s*$)");
    n = std::regex_replace(n, ver, L"");
    static const std::wregex spaces(LR"(\s{2,})");
    n = std::regex_replace(n, spaces, L" ");
    const std::wstring chars = L" -\u2013";
    a = n.find_first_not_of(chars);
    b = n.find_last_not_of(chars);
    return utf8(a == std::wstring::npos ? L"" : n.substr(a, b - a + 1));
}

bool same_maker(const std::string& publisher, const std::string& other) {
    static const std::set<std::string> skip{"inc", "llc", "ltd", "gmbh", "corp", "corporation", "the", "software",
                                            "technologies", "co"};
    std::set<std::string> a;
    {
        std::istringstream ss(wg::norm_app(publisher));
        std::string w;
        while (ss >> w)
            if (w.size() > 2 && !skip.count(w)) a.insert(w);
    }
    std::string camel;
    for (size_t i = 0; i < other.size(); ++i) {
        if (i > 0 && other[i - 1] >= 'a' && other[i - 1] <= 'z' && other[i] >= 'A' && other[i] <= 'Z') camel += ' ';
        camel += other[i];
    }
    std::vector<std::string> b;
    for (auto& src : {wg::norm_app(camel), wg::norm_app(other)}) {
        std::istringstream ss(src);
        std::string w;
        while (ss >> w) b.push_back(w);
    }
    std::string joined;
    for (char c : wg::norm_app(other))
        if (c != ' ') joined += c;
    if (a.empty()) return false;
    for (auto& w : a)
        if (std::find(b.begin(), b.end(), w) != b.end() || joined.find(w) != std::string::npos) return true;
    return false;
}

bool node_range_ok(const std::string& spec, const std::string& ver) {
    auto have = vnums(ver, 3);
    static const std::regex term_re(R"((>=|>|\^|~|=)?v?(\d+)(?:\.(\d+|x|\*))?(?:\.(\d+|x|\*))?)");
    std::string rest = spec;
    size_t pos = 0;
    for (;;) {
        size_t bar = rest.find("||", pos);
        std::string part = rest.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
        bool ok = true;
        std::istringstream ss(part);
        std::string term;
        while (ss >> term) {
            std::smatch m;
            if (!std::regex_match(term, m, term_re)) continue;
            std::string op = m[1].matched ? m[1].str() : "=";
            auto num = [&](int g) {
                return m[g].matched && !m[g].str().empty() && std::isdigit(static_cast<unsigned char>(m[g].str()[0]))
                           ? std::atoll(m[g].str().c_str())
                           : 0LL;
            };
            std::vector<long long> want{num(2), num(3), num(4)};
            if (op == ">=")
                ok = ok && have >= want;
            else if (op == ">")
                ok = ok && have > want;
            else if (op == "^")
                ok = ok && have >= want && have[0] == want[0];
            else if (op == "~")
                ok = ok && have >= want && have[0] == want[0] && have[1] == want[1];
            else
                ok = ok && have[0] == want[0] &&
                     (!m[3].matched || m[3].str() == "x" || m[3].str() == "*" || have[1] == want[1]);
        }
        if (ok) return true;
        if (bar == std::string::npos) break;
        pos = bar + 2;
    }
    return trim(spec).empty();
}

std::string python_version_from_file(const std::vector<unsigned>& v) {
    if (v.size() < 3) return {};
    unsigned micro = v[2] / 1000, level = (v[2] % 1000) / 10;
    std::string s = std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(micro);
    if (level == 15) return s;
    if (level == 10) return s + "-alpha";
    if (level == 11) return s + "-beta";
    if (level == 12) return s + "-candidate";
    return {};
}

// ---- programs (winget) -------------------------------------------------------------------------------------

Json check_programs(const std::atomic<bool>* cancel) {
    auto b = wg::backend();
    auto l = b->list(cancel);
    Json outdated = Json::array(), current = Json::array(), untracked = Json::array();
    int truncated = 0;
    for (auto& p : l.upgrades) {
        if (p.truncated) {
            ++truncated;
            outdated.push_back(make_row(p.name, p.installed, p.available, "manual", "",
                                        "winget cut this name short, so it can't be targeted safely. "
                                        "Run 'winget upgrade' in a wide terminal window."));
            continue;
        }
        if (p.unknown_version) continue;   // (winget upgrade leaves these out too)
        std::string note = "Source: " + (p.source.empty() ? std::string("unknown") : p.source) + ".";
        if (p.explicit_) note += " winget lists this separately (pinned or needs explicit targeting).";
        outdated.push_back(make_row(p.name, p.installed, p.available, "update", p.id, note));
    }
    for (auto& p : l.current) current.push_back(make_row(p.name, p.installed, "", "ok", p.id));
    std::stable_sort(current.begin(), current.end(), [](const Json& x, const Json& y) {
        return fs::py_less(fs::py_lower(wide(s8(x, "name"))), fs::py_lower(wide(s8(y, "name"))));
    });
    for (auto& p : l.untracked)
        untracked.push_back({{"name", p.name}, {"id", p.id}, {"installed", p.installed}, {"source", p.source}});
    std::string note;
    if (l.note.rfind("winget reports", 0) == 0) {   // no table at all: winget's own words (and any problem after)
        note = l.note;
    } else {
        note = "Only programs winget knows about are listed. Programs that update themselves may show here too.";
        if (truncated)
            note += " " + std::to_string(truncated) + (truncated == 1 ? " entry was" : " entries were") + " cut short by winget.";
        if (!l.note.empty()) note += " " + l.note;
    }
    return {{"outdated", outdated}, {"current", current}, {"untracked", untracked}, {"note", note}};
}

void match_installed(Json& rows, const Json& progs) {
    std::map<std::string, const Json*> exact;
    for (auto& e : progs) exact.try_emplace(wg::norm_app(s8(e, "name")), &e);
    std::vector<std::string> keys;
    for (auto& [k, v] : exact) keys.push_back(k);
    std::stable_sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (auto& r : rows) {
        std::string n = wg::norm_app(s8(r, "name"));
        const Json* e = nullptr;
        if (auto it = exact.find(n); it != exact.end()) e = it->second;
        if (!e && n.size() >= 5)
            for (auto& k : keys)
                if (k.size() >= 5 && (k.rfind(n, 0) == 0 || n.rfind(k, 0) == 0)) {
                    e = exact[k];
                    break;
                }
        std::string pub = e ? s8(*e, "publisher") : "";
        std::string id = s8(r, "id");
        if (pub.empty() && !id.empty() && id.find('.') != std::string::npos && id.find('\\') == std::string::npos)
            pub = id.substr(0, id.find('.'));
        r["publisher"] = pub;
        r["icon_ref"] = e ? s8(*e, "icon") : "";
        r["date"] = e ? s8(*e, "date") : "";
        r["size_kb"] = e && (*e).contains("size_kb") ? (*e)["size_kb"] : Json(0);
        if (s8(r, "site").empty()) r["site"] = e ? s8(*e, "site") : "";
        r["key"] = id + "|" + s8(r, "name");
        if (e) r["program"] = s8(*e, "id");
    }
}

// ---- deeper search -------------------------------------------------------------------------------------------

namespace {

std::filesystem::path deep_cache_path() {
    auto base = settings_path();
    return (base ? base->parent_path() : std::filesystem::temp_directory_path()) / L"deep-search.json";
}

std::string url_quote(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~' || c == '/') {
            out += static_cast<char>(c);
        } else {
            char buf[4];
            snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

// Chocolatey's newest package of exactly this name: [version, project page, authors], or null.
// Throws when Chocolatey asks us to slow down or can't be reached.
Json choco_by_name(const std::string& name) {
    std::string q;
    for (char c : name)
        if (c != '\'') q += c;
    std::string url = "https://community.chocolatey.org/api/v2/Search()?searchTerm=" + url_quote("'" + q + "'") +
                      "&targetFramework=''&includePrerelease=false&$top=8";
    std::string xml;
    try {
        xml = http::get(url, {}, std::chrono::seconds(30));
    } catch (const http::Error& e) {
        if (e.status == 429 || e.status == 0) throw;
        return nullptr;
    }
    std::string want = wg::norm_app(name);
    static const std::regex entry_re(R"(<entry>[\s\S]*?</entry>)");
    for (std::sregex_iterator it(xml.begin(), xml.end(), entry_re), end; it != end; ++it) {
        std::string en = (*it)[0].str();
        auto g = [&](const char* tag) {
            std::regex re(std::string("<d:") + tag + "[^>]*>([^<]*)</d:" + tag + ">");
            std::smatch m;
            return std::regex_search(en, m, re) ? m[1].str() : std::string();
        };
        if (wg::norm_app(g("Title")) == want && g("IsLatestVersion") == "true")
            return Json::array({g("Version"), g("ProjectUrl"), g("Authors")});
    }
    return nullptr;
}

}  // namespace

Json deep_search(const Json& untracked, const Json& progs, const std::atomic<bool>* cancel,
                 const std::function<void(size_t, size_t)>& progress) {
    std::map<std::string, std::string> pubs;
    for (auto& e : progs) pubs.try_emplace(wg::norm_app(s8(e, "name")), s8(e, "publisher"));
    Json cache = Json::object();
    {
        std::ifstream f(deep_cache_path(), std::ios::binary);
        if (f) {
            auto parsed = parse_json_like_python(std::string((std::istreambuf_iterator<char>(f)), {}));
            if (parsed && parsed->is_object()) cache = *parsed;
        }
    }
    const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    const double ttl = 20 * 3600.0;
    static const std::regex skip(
        R"(^(steam app \d+|microsoft (visual c\+\+|\.net|windows|edge webview|update health)|update for|security update|hotfix|windows driver package))",
        std::regex::icase);
    std::vector<std::string> jobs;
    std::map<std::string, std::vector<const Json*>> seen;
    std::vector<std::string> seen_order;
    for (auto& it : untracked) {
        std::string name = s8(it, "name");
        if (std::regex_search(name, skip)) continue;
        std::string clean = clean_app_name(name);
        std::string nc = wg::norm_app(clean);
        if (nc.size() < 3) continue;
        if (!seen.count(nc)) seen_order.push_back(nc);
        seen[nc].push_back(&it);
        if (seen[nc].size() == 1) jobs.push_back(clean);
    }
    std::map<std::string, Json> results;
    std::vector<std::string> todo;
    for (auto& c : jobs) {
        if (cache.contains(c) && cache[c].is_object() && cache[c].contains("t") && cache[c]["t"].is_number() &&
            now - cache[c]["t"].get<double>() < ttl)
            results[c] = cache[c];
        else
            todo.push_back(c);
    }
    std::atomic<size_t> done{jobs.size() - todo.size()};
    std::mutex mu;
    auto tick = [&] {
        size_t d = ++done;
        if (progress) progress((std::min)(d, jobs.size()), jobs.size());
    };
    auto stopped = [&] { return cancel && cancel->load(); };
    // winget's own searches clash when many run at once, so few at a time; Chocolatey takes more
    auto b = wg::backend();
    {
        std::atomic<size_t> next{0};
        auto work = [&] {
            for (size_t i; (i = next++) < todo.size();) {
                if (stopped()) return;
                Json res = {{"t", now}};
                try {
                    if (auto f = b->find_by_name(todo[i])) res["winget"] = Json::array({f->id, f->version, f->name});
                } catch (const std::exception&) {
                    res = Json::object();   // failed: not "not found", nothing cached
                }
                bool counted = res.contains("winget") || res.empty();
                {
                    std::lock_guard lock(mu);
                    results[todo[i]] = res;
                }
                if (counted) tick();
            }
        };
        std::vector<std::thread> pool;
        for (size_t i = 0; i < (std::min)(todo.size(), size_t(3)); ++i) pool.emplace_back(work);
        for (auto& t : pool) t.join();
    }
    if (stopped()) return {{"outdated", Json::array()}, {"unchecked", Json::array()}};
    std::vector<std::string> need;
    for (auto& c : todo)
        if (results[c].contains("t") && !results[c].contains("winget")) need.push_back(c);
    {
        std::atomic<bool> choco_ok{true};
        std::atomic<size_t> next{0};
        auto work = [&] {
            for (size_t i; (i = next++) < need.size();) {
                if (stopped()) return;
                Json r;
                bool ok = choco_ok.load(), failed = false;
                if (ok) {
                    try {
                        r = choco_by_name(need[i]);
                    } catch (const std::exception&) {
                        choco_ok = false;   // rate-limited or offline: winget only from here on
                        failed = true;
                    }
                }
                {
                    std::lock_guard lock(mu);
                    Json& res = results[need[i]];
                    if (!ok || failed)
                        res.erase("t");   // not looked up: don't cache it
                    else if (!r.is_null())
                        res["choco"] = r;
                }
                tick();
            }
        };
        std::vector<std::thread> pool;
        for (size_t i = 0; i < (std::min)(need.size(), size_t(8)); ++i) pool.emplace_back(work);
        for (auto& t : pool) t.join();
    }
    if (stopped()) return {{"outdated", Json::array()}, {"unchecked", Json::array()}};
    for (auto& c : todo)
        if (results[c].contains("t")) cache[c] = results[c];
    try {
        Json kept = Json::object();
        for (auto& [k, v] : cache.items())
            if (v.is_object() && v.contains("t") && v["t"].is_number() && now - v["t"].get<double>() < ttl) kept[k] = v;
        std::ofstream f(deep_cache_path(), std::ios::binary);
        std::string text = dump_json_like_python(kept);
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
    } catch (...) {
    }

    Json outdated = Json::array(), unchecked = Json::array();
    for (auto& norm : seen_order) {
        const Json& it = *seen[norm][0];
        std::string clean = clean_app_name(s8(it, "name"));
        Json res = results.count(clean) ? results[clean] : Json::object();
        std::string have = s8(it, "installed");
        std::string pub = pubs.count(wg::norm_app(s8(it, "name"))) ? pubs[wg::norm_app(s8(it, "name"))]
                          : pubs.count(norm)                       ? pubs[norm]
                                                                   : "";
        if (res.contains("winget") && res["winget"].is_array()) {
            std::string wid = res["winget"][0].get<std::string>();
            if (!same_maker(pub, wid.substr(0, wid.find('.')))) {
                res["other"] = res["winget"][2];
                res["winget"] = nullptr;
            }
        }
        if (res.contains("choco") && res["choco"].is_array()) {
            std::string authors = res["choco"].size() > 2 ? res["choco"][2].get<std::string>() : "";
            if (!same_maker(pub, authors)) res["choco"] = nullptr;
        }
        Json row;
        bool w = res.contains("winget") && res["winget"].is_array();
        bool c = res.contains("choco") && res["choco"].is_array();
        if (w && has_version(have)) {
            std::string wid = res["winget"][0], ver = res["winget"][1], wname = res["winget"][2];
            if (vless(have, ver))
                row = make_row(s8(it, "name"), have, ver, "update", wid,
                               "Found on winget as " + wname + "; updating installs its newest version over this one.", "",
                               true,
                               {"winget", "install", "--id", wid, "--exact", "--silent", "--accept-package-agreements",
                                "--accept-source-agreements", "--disable-interactivity"});
        } else if (c && has_version(have)) {
            std::string ver = res["choco"][0], page = res["choco"][1];
            if (vless(have, ver))
                row = make_row(s8(it, "name"), have, ver, "manual", "",
                               "A newer version is listed on Chocolatey. Get it from the maker's site.", page);
        }
        if (!row.is_null()) {
            row["found"] = w ? "winget" : "chocolatey";
            outdated.push_back(row);
        } else {
            std::string listed = w ? res["winget"][1].get<std::string>() : c ? res["choco"][0].get<std::string>() : "";
            unchecked.push_back(make_row(
                s8(it, "name"), have, "", "untracked", "",
                (w || c) ? "The newest version listed in a catalog is " + listed +
                               ", not newer than yours. It may update itself; its maker's site has the latest."
                         : "Not in winget's or Chocolatey's catalog, so it can't be compared. It may update itself; its "
                           "maker's site has the latest."));
        }
    }
    return {{"outdated", outdated}, {"unchecked", unchecked}};
}

// ---- Python ---------------------------------------------------------------------------------------------------

Json installed_pythons() {
    Json found = Json::array();
    std::set<std::wstring> seen;
    auto add = [&](const std::wstring& path) {
        if (path.empty() || is_alias_stub(path)) return;
        std::wstring key = fs::normcase(fs::abspath(path));
        if (seen.count(key) || !fs::isfile(path)) return;
        seen.insert(key);
        std::string v;
        if (auto fv = win::file_version(path)) v = python_version_from_file({(*fv)[0], (*fv)[1], (*fv)[2], (*fv)[3]});
        if (v.empty()) {   // no version resource: ask it, as the Python app does
            try {
                auto r = run_cmd({utf8(path), "-c",
                                  "import sys;v=sys.version_info;print('%d.%d.%d'%v[:3]+('' if v.releaselevel=='final' "
                                  "else '-'+v.releaselevel))"},
                                 std::chrono::seconds(30));
                std::string out = trim(r.out);
                if (out.find('\n') != std::string::npos) out = trim(out.substr(out.rfind('\n')));
                static const std::regex ok(R"(\d+\.\d+\.\d+(-\w+)?)");
                if (r.exit_code == 0 && std::regex_match(out, ok)) v = out;
            } catch (const std::exception&) {
            }
        }
        if (v.empty()) return;
        // a launcher (the Python Install Manager's python3.exe) has no Lib folder beside it: ask it
        // where its Python lives, for pip, and skip it when that Python is already listed
        std::wstring home = fs::dirname(path);
        if (!fs::isdir(fs::join(home, L"Lib"))) {
            try {
                auto r = run_cmd({utf8(path), "-c", "import sys;print(sys.prefix)"}, std::chrono::seconds(30));
                std::string pre = trim(r.out);
                if (r.exit_code == 0 && !pre.empty() && fs::isdir(wide(pre))) home = wide(pre);
            } catch (const std::exception&) {
            }
        }
        for (auto& f : found)
            if (fs::normcase(wide(s8(f, "home"))) == fs::normcase(home) && s8(f, "version") == v) return;
        found.push_back({{"version", v}, {"path", utf8(path)}, {"home", utf8(home)}});
    };
    // PEP 514: what the py launcher lists (py -0p), every company
    for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
        for (const wchar_t* base : {L"Software\\Python", L"Software\\WOW6432Node\\Python"}) {
            for (auto& company : win::reg_subkeys(hive, base, L"")) {
                if (company == L"PyLauncher") continue;
                for (auto& tag : win::reg_subkeys(hive, std::wstring(base) + L"\\" + company, L"")) {
                    std::wstring k = std::wstring(base) + L"\\" + company + L"\\" + tag + L"\\InstallPath";
                    std::wstring exe;
                    if (auto v = win::reg_get(hive, k, L"ExecutablePath", L"")) exe = win::reg_string(*v);
                    if (exe.empty())
                        if (auto v = win::reg_get(hive, k, L"", L"")) {
                            std::wstring dir = win::reg_string(*v);
                            if (!dir.empty()) exe = fs::join(dir, L"python.exe");
                        }
                    add(exe);
                }
            }
        }
    }
    for (const wchar_t* n : {L"python", L"python3"}) add(which(n));
    return found;
}

namespace {

std::string pip_version(const std::wstring& py) {
    std::wstring site = fs::join({fs::dirname(py), L"Lib", L"site-packages"});
    std::string init = read_text(fs::join({site, L"pip", L"__init__.py"}), 4096);
    static const std::regex ver(R"re(__version__\s*=\s*["']([0-9][0-9.]*)["'])re");
    std::smatch m;
    if (std::regex_search(init, m, ver)) return m[1].str();
    try {
        for (auto& d : fs::scandir(site)) {
            std::string n = utf8(d.name);
            static const std::regex di(R"(pip-(\d+(?:\.\d+)*)\.dist-info)", std::regex::icase);
            std::smatch dm;
            if (d.is_dir() && std::regex_match(n, dm, di)) return dm[1].str();
        }
    } catch (const std::exception&) {
    }
    return {};
}

struct PipRelease {
    VersionKey key;
    std::string version;
    std::pair<int, int> min_py;
};

std::vector<PipRelease> pip_releases() {
    Json data = http::get_json({kPipJson}, std::chrono::seconds(45));
    std::vector<PipRelease> out;
    static const std::regex plain(R"(\d+(?:\.\d+)*)");
    static const std::regex need(R"(>=\s*(\d+)\.(\d+))");
    if (data.contains("releases") && data["releases"].is_object()) {
        for (auto& [ver, files] : data["releases"].items()) {
            if (!std::regex_match(ver, plain) || !files.is_array() || files.empty()) continue;
            bool all_yanked = true;
            std::string spec;
            for (auto& f : files) {
                if (!(f.contains("yanked") && f["yanked"].is_boolean() && f["yanked"].get<bool>())) all_yanked = false;
                if (spec.empty() && f.contains("requires_python") && f["requires_python"].is_string())
                    spec = f["requires_python"].get<std::string>();
            }
            if (all_yanked) continue;
            std::smatch m;
            std::pair<int, int> mp{0, 0};
            if (std::regex_search(spec, m, need)) mp = {std::atoi(m[1].str().c_str()), std::atoi(m[2].str().c_str())};
            out.push_back({vkey(ver, 4), ver, mp});
        }
    }
    if (out.empty()) throw std::runtime_error("PyPI returned no pip releases");
    std::sort(out.begin(), out.end(), [](const PipRelease& a, const PipRelease& b) { return a.key < b.key; });
    return out;
}

}  // namespace

Json check_python() {
    Json pys = installed_pythons();
    Json data = http::get_json({kPythonReleases});
    std::map<std::string, Json> cycles;
    for (auto& e : data)
        if (e.is_object() && e.contains("cycle")) cycles[str_of(e["cycle"])] = e;
    Json rows = Json::array();
    std::set<std::string> have;
    for (auto& p : pys) {
        std::string v = s8(p, "version"), path = s8(p, "path");
        std::string base = v.substr(0, v.find('-'));
        auto n = vnums(base, 3);
        std::string cycle = std::to_string(n[0]) + "." + std::to_string(n[1]);
        have.insert(cycle);
        std::string wid = "Python.Python." + cycle, note = "Location: " + path;
        if (v.find('-') != std::string::npos) {
            rows.push_back(make_row("Python " + v, v, "", "info", wid, note + ". Pre-release build, not compared."));
            continue;
        }
        auto it = cycles.find(cycle);
        if (it == cycles.end()) {
            rows.push_back(make_row("Python " + v, v, "", "unknown", wid, note + ". Series " + cycle + " is not in the release list."));
            continue;
        }
        const Json& e = it->second;
        std::string latest = e.contains("latest") && !e["latest"].is_null() ? str_of(e["latest"]) : "";
        std::string digits;
        for (char c : latest)
            if (c != '.') digits += c;
        std::string url = latest.empty() ? kPythonDownloads : "https://www.python.org/downloads/release/python-" + digits + "/";
        std::string status = "ok";
        if (!latest.empty() && vless(v, latest, 3))
            status = "update";
        else if (is_eol(e)) {
            status = "eol";
            note += ". This series no longer receives security fixes.";
        }
        rows.push_back(make_row("Python " + v, v, latest, status, wid, note, url));
    }
    std::vector<PipRelease> rel;
    std::string pip_err;
    try {
        rel = pip_releases();
    } catch (const std::exception& e) {
        pip_err = e.what();
    }
    for (auto& p : pys) {
        std::string v = s8(p, "version"), path = s8(p, "path");
        auto n = vnums(v.substr(0, v.find('-')), 3);
        std::string name = "pip (Python " + v + ")", where = "Location: " + path + ". ";
        std::string current = pip_version(fs::join(wide(s8(p, "home")), L"python.exe"));
        if (current.empty()) {
            rows.push_back(make_row(name, "not installed", "", "info", "pip (PyPI)",
                                    where + "pip was not found for this Python. To add it, run:  \"" + path +
                                        "\" -m ensurepip --upgrade",
                                    kPipPage));
            continue;
        }
        if (!pip_err.empty()) {
            rows.push_back(make_row(name, current, "", "unknown", "pip (PyPI)",
                                    where + "Couldn't read PyPI (" + pip_err + "). Check by hand with:  \"" + path +
                                        "\" -m pip install --upgrade pip",
                                    kPipPage));
            continue;
        }
        const PipRelease& newest = rel.back();
        std::string latest;
        for (auto it = rel.rbegin(); it != rel.rend(); ++it)
            if (it->min_py <= std::pair<int, int>{static_cast<int>(n[0]), static_cast<int>(n[1])}) {
                latest = it->version;
                break;
            }
        if (latest.empty()) {
            rows.push_back(make_row(name, current, "", "unknown", "pip (PyPI)", where + "No pip release on PyPI supports this Python.", kPipPage));
            continue;
        }
        std::string note = where + "Updates pip for this Python with:  \"" + path + "\" -m pip install --upgrade pip.";
        if (vless(latest, newest.version))
            note += " Newest pip overall is " + newest.version + ", but it needs Python " + std::to_string(newest.min_py.first) +
                    "." + std::to_string(newest.min_py.second) + " or newer.";
        if (vless(current, latest))
            rows.push_back(make_row(name, current, latest, "update", "pip (PyPI)", note, kPipPage, true,
                                    {path, "-m", "pip", "install", "--upgrade", "--disable-pip-version-check", "--no-input",
                                     "--progress-bar", "off", "pip"}));
        else
            rows.push_back(make_row(name, current, latest, "ok", "pip (PyPI)", note, kPipPage));
    }
    const Json* newest = nullptr;
    std::vector<const Json*> live;
    for (auto& e : data)
        if (e.is_object() && !is_eol(e)) live.push_back(&e);
    std::stable_sort(live.begin(), live.end(), [](const Json* a, const Json* b) {
        return vkey(str_of((*b)["cycle"]), 2) < vkey(str_of((*a)["cycle"]), 2);
    });
    if (!live.empty()) newest = live[0];
    if (newest && !have.count(str_of((*newest)["cycle"]))) {
        std::string cyc = str_of((*newest)["cycle"]);
        std::string latest = newest->contains("latest") && !(*newest)["latest"].is_null() ? str_of((*newest)["latest"]) : "";
        std::string digits;
        for (char c : latest)
            if (c != '.') digits += c;
        rows.push_back(make_row("Python " + cyc + " (newest series)", "not installed", latest, "info", "Python.Python." + cyc,
                                "A new series installs side by side and does not replace your current Python.",
                                "https://www.python.org/downloads/release/python-" + digits + "/", false));
    }
    std::string note = pys.empty() ? "No Python installation was found through the 'py' launcher."
                                   : "Patch updates (for example 3.12.1 to 3.12.8) replace the old patch. A new series "
                                     "(for example 3.14) installs alongside your current one. pip rows update pip itself "
                                     "for that one Python.";
    return {{"rows", rows}, {"note", note}};
}

// ---- Node.js ---------------------------------------------------------------------------------------------------

namespace {
std::wstring nvm_home() {
    std::wstring h = fs::env_or(L"NVM_HOME");
    return h.empty() ? fs::join(fs::env_or(L"APPDATA"), L"nvm") : h;
}
}  // namespace

Json installed_nodes() {
    Json found = Json::array();
    std::set<std::wstring> seen;
    auto add = [&](const std::wstring& path) {
        if (path.empty() || is_alias_stub(path)) return;
        std::wstring key = fs::normcase(fs::realpath(path));
        if (seen.count(key) || !fs::isfile(path)) return;
        seen.insert(key);
        std::string v = utf8(win::file_version_string(path, L"ProductVersion"));
        if (!v.empty() && v[0] == 'v') v = v.substr(1);
        static const std::regex ok(R"(\d+\.\d+\.\d+(-[\w.]+)?)");
        if (!std::regex_match(v, ok)) {
            v.clear();
            try {
                auto r = run_cmd({utf8(path), "--version"}, std::chrono::seconds(30));
                std::string out = trim(r.out);
                if (!out.empty() && out[0] == 'v') out = out.substr(1);
                if (r.exit_code == 0 && std::regex_match(out, ok)) v = out;
            } catch (const std::exception&) {
            }
        }
        if (!v.empty()) found.push_back({{"version", v}, {"path", utf8(path)}});
    };
    for (const wchar_t* env : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432"}) {
        std::wstring base = fs::env_or(env);
        if (!base.empty()) add(fs::join({base, L"nodejs", L"node.exe"}));
    }
    add(which(L"node"));
    try {
        std::vector<std::wstring> names = fs::listdir(nvm_home());
        std::sort(names.begin(), names.end(), fs::py_less);
        static const std::wregex vd(LR"(v?\d+\.\d+\.\d+)");
        for (auto& d : names)
            if (std::regex_match(d, vd)) add(fs::join({nvm_home(), d, L"node.exe"}));
    } catch (const std::exception&) {
    }
    return found;
}

Json check_node() {
    Json nodes = installed_nodes();
    Json index = http::get_json({kNodeIndex}, std::chrono::seconds(45));
    struct Rel {
        VersionKey key;
        std::vector<long long> nums;
        std::string version;
        Json lts;
    };
    std::vector<Rel> releases;
    for (auto& e : index)
        if (e.is_object() && e.contains("version") && e["version"].is_string()) {
            std::string v = e["version"].get<std::string>();
            std::string bare = v.find_first_not_of('v') == std::string::npos ? "" : v.substr(v.find_first_not_of('v'));
            releases.push_back({vkey(v, 3), vnums(v, 3), bare, e.contains("lts") ? e["lts"] : Json(nullptr)});
        }
    if (releases.empty()) throw std::runtime_error("nodejs.org returned no releases");
    auto rel_less = [](const Rel& a, const Rel& b) { return a.key < b.key; };
    std::map<std::string, Json> eol;
    try {
        for (auto& e : http::get_json({kNodeEol}))
            if (e.is_object() && e.contains("cycle")) eol[str_of(e["cycle"])] = e.contains("eol") ? e["eol"] : Json(nullptr);
    } catch (const std::exception&) {
    }
    const std::string day = today();
    std::map<std::string, std::optional<std::string>> winget_cache;
    auto b = wg::backend();
    auto winget_for = [&](long long major, const std::string& latest) -> std::string {
        for (const char* pat : {"OpenJS.NodeJS.{major}", "OpenJS.NodeJS.LTS", "OpenJS.NodeJS"}) {
            std::string wid = pat;
            if (auto at = wid.find("{major}"); at != std::string::npos) wid.replace(at, 7, std::to_string(major));
            if (!winget_cache.count(wid)) winget_cache[wid] = b->latest_version(wid);
            if (winget_cache[wid] && vkey(*winget_cache[wid], 3) == vkey(latest, 3)) return wid;
        }
        return "";
    };
    Json rows = Json::array();
    std::set<long long> majors;
    const std::wstring nvm = fs::normcase(nvm_home());
    auto lts_text = [](const Json& l) { return l.is_string() ? l.get<std::string>() : std::string(); };
    auto lts_true = [](const Json& l) { return l.is_string() ? !l.get<std::string>().empty() : l.is_boolean() && l.get<bool>(); };
    for (auto& nd : nodes) {
        std::string v = s8(nd, "version"), path = s8(nd, "path");
        long long major = vnums(v, 1)[0];
        majors.insert(major);
        std::string name = "Node.js " + v, note = "Location: " + path;
        std::vector<const Rel*> line;
        for (auto& r : releases)
            if (r.nums[0] == major) line.push_back(&r);
        if (v.find('-') != std::string::npos || line.empty()) {
            rows.push_back(make_row(name, v, "", v.find('-') != std::string::npos ? "info" : "unknown", "",
                                    note + (v.find('-') != std::string::npos
                                                ? ". Pre-release build, not compared."
                                                : ". Node.js " + std::to_string(major) + " is not in nodejs.org's release list.")));
            continue;
        }
        const Rel* top = *std::max_element(line.begin(), line.end(), [&](const Rel* a, const Rel* c) { return rel_less(*a, *c); });
        std::string latest = top->version;
        std::string url = "https://nodejs.org/en/blog/release/v" + latest;
        Json e = eol.count(std::to_string(major)) ? eol[std::to_string(major)] : Json(nullptr);
        bool past = (e.is_boolean() && e.get<bool>()) || (e.is_string() && e.get<std::string>() <= day);
        if (lts_true(top->lts))
            note += ". Node.js " + std::to_string(major) + " is an LTS line (" + (top->lts.is_string() ? lts_text(top->lts) : "True") + ")";
        else if (major % 2)
            note += ". Node.js " + std::to_string(major) + " is a short-lived odd-numbered line";
        if (vless(v, latest, 3)) {
            if (fs::normcase(wide(path)).rfind(nvm + L"\\", 0) == 0) {
                rows.push_back(make_row(name, v, latest, "update", "", note + ". Installed with nvm: run  nvm install " + latest, url, false));
                continue;
            }
            std::string wid = winget_for(major, latest);
            if (!wid.empty())
                rows.push_back(make_row(name, v, latest, "update", wid,
                                        note + ". Updates with winget (" + wid + "), which installs over this one.", url, true,
                                        {"winget", "install", "--id", wid, "--exact", "--version", latest, "--silent",
                                         "--accept-package-agreements", "--accept-source-agreements", "--disable-interactivity"}));
            else
                rows.push_back(make_row(name, v, latest, "update", "", note + ". Get the installer from nodejs.org.", url, false));
        } else if (past) {
            rows.push_back(make_row(name, v, latest, "eol", "", note + ". This line no longer receives security fixes.", kNodeDownloads));
        } else {
            rows.push_back(make_row(name, v, latest, "ok", "", note + ".", url));
        }
    }
    std::string npm_latest, npm_needs, npm_err;
    try {
        Json npm = http::get_json({kNpmLatest}, std::chrono::seconds(45));
        npm_latest = npm.contains("version") && !npm["version"].is_null() ? str_of(npm["version"]) : "";
        if (npm.contains("engines") && npm["engines"].is_object() && npm["engines"].contains("node"))
            npm_needs = str_of(npm["engines"]["node"]);
        if (npm_latest.empty()) npm_err = "no version";
    } catch (const std::exception& ex) {
        npm_err = ex.what();
    }
    for (auto& nd : nodes) {
        std::string v = s8(nd, "version"), path = s8(nd, "path");
        std::wstring dir = fs::dirname(wide(path));
        std::wstring cli = fs::join({dir, L"node_modules", L"npm", L"bin", L"npm-cli.js"});
        std::string current;
        if (fs::isfile(cli)) {
            Json pj = parse_json_like_python(read_text(fs::join({dir, L"node_modules", L"npm", L"package.json"}))).value_or(Json());
            std::string ver = pj.is_object() && pj.contains("version") && pj["version"].is_string() ? pj["version"].get<std::string>() : "";
            static const std::regex ok(R"(\d+\.\d+\.\d+)");
            if (std::regex_match(ver, ok)) current = ver;
        }
        std::string name = "npm (Node.js " + v + ")", where = "Location: " + utf8(dir) + ". ";
        if (current.empty())
            rows.push_back(make_row(name, "not installed", "", "info", "npm", where + "npm was not found beside this Node.js.", kNpmPage));
        else if (!npm_err.empty())
            rows.push_back(make_row(name, current, "", "unknown", "npm", where + "Couldn't read the npm registry (" + npm_err + ").", kNpmPage));
        else if (!node_range_ok(npm_needs, v))
            rows.push_back(make_row(name, current, "", "info", "npm",
                                    where + "Newest npm is " + npm_latest + ", but it needs Node.js " + npm_needs + "; update Node.js first.",
                                    kNpmPage));
        else if (vless(current, npm_latest, 3))
            rows.push_back(make_row(name, current, npm_latest, "update", "npm",
                                    where + "Updates npm for this Node.js with:  npm install -g npm@" + npm_latest, kNpmPage, true,
                                    {path, utf8(cli), "install", "-g", "npm@" + npm_latest, "--no-fund", "--no-audit", "--loglevel", "warn"}));
        else
            rows.push_back(make_row(name, current, npm_latest, "ok", "npm", trim(where), kNpmPage));
    }
    std::vector<const Rel*> lts_lines;
    for (auto& r : releases)
        if (lts_true(r.lts)) lts_lines.push_back(&r);
    if (!nodes.empty() && !lts_lines.empty()) {
        const Rel* newest = *std::max_element(lts_lines.begin(), lts_lines.end(), [&](const Rel* a, const Rel* c) { return rel_less(*a, *c); });
        if (newest->nums[0] > *majors.rbegin())
            rows.push_back(make_row("Node.js " + std::to_string(newest->nums[0]) + " (newest LTS)", "not installed", newest->version, "info", "",
                                    "A newer long-term support line is out (" + lts_text(newest->lts) +
                                        "). Installing it replaces the Node.js in Program Files, so check your projects support it first.",
                                    "https://nodejs.org/en/blog/release/v" + newest->version, false));
    }
    std::string note = nodes.empty() ? "No Node.js was found on this PC."
                                     : "Patch and minor updates stay on your Node.js line (for example 22.11 to 22.20). npm rows "
                                       "update npm itself for that one Node.js.";
    return {{"rows", rows}, {"note", note}};
}

// ---- .NET ----------------------------------------------------------------------------------------------------

Json check_dotnet() {
    std::wstring root;
    std::wstring on_path = which(L"dotnet");
    if (!on_path.empty() && !is_alias_stub(on_path)) root = fs::dirname(on_path);
    if (root.empty() || !fs::isdir(fs::join(root, L"shared"))) {
        std::wstring pf = fs::join(fs::env_or(L"ProgramFiles", L"C:\\Program Files"), L"dotnet");
        if (fs::isfile(fs::join(pf, L"dotnet.exe"))) root = pf;
    }
    if (root.empty()) return {{"rows", Json::array()}, {"note", ".NET was not found on this PC (no 'dotnet' command)."}};
    static const std::wregex verdir(LR"(\d+\.\d+\.\d+(-[\w.]+)?)");
    struct Item {
        std::string kind, ver, loc;
    };
    std::vector<Item> items;
    const std::map<std::string, std::pair<std::string, std::string>> runtimes{
        {"Microsoft.NETCore.App", {".NET Runtime", "Microsoft.DotNet.Runtime"}},
        {"Microsoft.AspNetCore.App", {"ASP.NET Core Runtime", "Microsoft.DotNet.AspNetCore"}},
        {"Microsoft.WindowsDesktop.App", {".NET Desktop Runtime", "Microsoft.DotNet.DesktopRuntime"}}};
    for (auto& [name, _] : runtimes) {
        std::wstring dir = fs::join({root, L"shared", wide(name)});
        try {
            for (auto& d : fs::scandir(dir))
                if (d.is_dir() && std::regex_match(d.name, verdir)) items.push_back({name, utf8(d.name), utf8(dir)});
        } catch (const std::exception&) {
        }
    }
    {
        std::wstring dir = fs::join(root, L"sdk");
        try {
            for (auto& d : fs::scandir(dir))
                if (d.is_dir() && std::regex_match(d.name, verdir) && fs::isfile(fs::join(d.path, L"dotnet.dll")))
                    items.push_back({"SDK", utf8(d.name), utf8(dir)});
        } catch (const std::exception&) {
        }
    }
    Json idx = http::get_json(kDotnetIndex);
    Json index = idx.contains("releases-index") && idx["releases-index"].is_array() ? idx["releases-index"] : Json::array();
    std::map<std::string, Json> channels;
    for (auto& e : index)
        if (e.is_object() && e.contains("channel-version")) channels[str_of(e["channel-version"])] = e;
    const std::string day = today();
    auto eol = [&](const Json& e) {
        return (e.contains("support-phase") && e["support-phase"] == "eol") ||
               (e.contains("eol-date") && e["eol-date"].is_string() && e["eol-date"].get<std::string>() <= day);
    };
    std::map<std::tuple<std::string, long long, long long>, std::pair<std::string, std::string>> best;
    for (auto& it : items) {
        auto n = vnums(it.ver, 3);
        auto key = std::make_tuple(it.kind, n[0], n[1]);
        if (!best.count(key) || vless(best[key].first, it.ver, 3)) best[key] = {it.ver, it.loc};
    }
    std::vector<std::pair<std::tuple<std::string, long long, long long>, std::pair<std::string, std::string>>> sorted(best.begin(), best.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) {
        auto& [ka, ma, na] = a.first;
        auto& [kb, mb, nb] = b.first;
        return std::make_tuple(ka, -ma, -na) < std::make_tuple(kb, -mb, -nb);
    });
    Json rows = Json::array();
    for (auto& [key, val] : sorted) {
        auto& [kind, mj, mn] = key;
        auto& [ver, loc] = val;
        std::string channel = std::to_string(mj) + "." + std::to_string(mn);
        std::string label, base, field;
        if (kind == "SDK") {
            label = ".NET SDK";
            base = "Microsoft.DotNet.SDK";
            field = "latest-sdk";
        } else {
            label = runtimes.at(kind).first;
            base = runtimes.at(kind).second;
            field = "latest-runtime";
        }
        std::string wid = mj >= 5 ? base + "." + std::to_string(mj) : base + "." + std::to_string(mj) + "_" + std::to_string(mn);
        std::string name = label + " " + channel, note = "Installed at: " + loc;
        if (ver.find('-') != std::string::npos) {
            rows.push_back(make_row(name, ver, "", "info", wid, note + ". Preview build, not compared."));
            continue;
        }
        auto ch = channels.find(channel);
        if (ch == channels.end() || !ch->second.contains(field) || ch->second[field].is_null() ||
            str_of(ch->second[field]).empty()) {
            rows.push_back(make_row(name, ver, "", "unknown", wid, note + ". Channel " + channel + " is not in Microsoft's release list."));
            continue;
        }
        std::string latest = str_of(ch->second[field]);
        if (kind == "SDK" && vnums(latest, 3)[2] / 100 != vnums(ver, 3)[2] / 100) {
            rows.push_back(make_row(name, ver, latest, "info", wid,
                                    note + ". An older SDK feature band; the latest band is " + latest +
                                        ". Updating installs the newest band alongside it.",
                                    kDotnetDownloads, false));
            continue;
        }
        std::string status = "ok";
        if (vless(ver, latest, 3))
            status = "update";
        else if (eol(ch->second)) {
            status = "eol";
            note += ". This .NET version is out of support.";
        }
        rows.push_back(make_row(name, ver, latest, status, wid, note, std::string(kDotnetDownloads) + "/" + channel));
    }
    std::string note = "Older patch versions installed next to a newer one are safe to leave.";
    for (auto& e : index) {
        if (e.is_object() && e.contains("support-phase") && (e["support-phase"] == "active" || e["support-phase"] == "maintenance")) {
            std::string rt = e.contains("release-type") ? str_of(e["release-type"]) : "";
            for (auto& c : rt) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            note = "Newest supported .NET: " + str_of(e["channel-version"]) + " (" + rt + "), runtime " +
                   (e.contains("latest-runtime") ? str_of(e["latest-runtime"]) : "?") + ", SDK " +
                   (e.contains("latest-sdk") ? str_of(e["latest-sdk"]) : "?") + ". " + note;
            break;
        }
    }
    if (rows.empty()) note = "No .NET runtimes or SDKs were found.";
    return {{"rows", rows}, {"note", note}};
}

// ---- Visual C++ ----------------------------------------------------------------------------------------------

Json check_vcredist() {
    struct Vc {
        std::string name, version;
    };
    std::vector<Vc> entries;
    static const std::wregex vc(LR"(Visual C\+\+.*Redistributable)", std::regex::icase);
    for (REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
        HKEY root = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | view,
                          &root) != ERROR_SUCCESS)
            continue;
        for (DWORD i = 0;; ++i) {
            wchar_t sub[256];
            DWORD n = 256;
            if (RegEnumKeyExW(root, i, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            auto get = [&](const wchar_t* value) {
                wchar_t buf[1024]{};
                DWORD sz = sizeof buf - sizeof(wchar_t), type = 0;
                if (RegGetValueW(root, sub, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &type, buf, &sz) != ERROR_SUCCESS)
                    return std::wstring();
                return std::wstring(buf);
            };
            std::wstring dn = get(L"DisplayName");
            if (!dn.empty() && std::regex_search(dn, vc)) entries.push_back({utf8(dn), utf8(get(L"DisplayVersion"))});
        }
        RegCloseKey(root);
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Vc& a, const Vc& b) { return a.name < b.name; });
    auto b = wg::backend();
    std::map<std::string, std::optional<std::string>> latest_cache;
    std::set<std::string> seen;
    Json rows = Json::array();
    static const std::regex minimum("Minimum Runtime|Additional Runtime", std::regex::icase);
    static const std::regex v14(R"(v14|2015|2017|2019|2022)");
    static const std::regex old(R"((2005|2008|2010|2012|2013))");
    auto package_of = [&](const std::string& name, const std::string& ver) {
        std::string low = lower(name);
        std::string arch = low.find("arm64") != std::string::npos ? "arm64"
                           : low.find("x64") != std::string::npos ? "x64"
                           : low.find("x86") != std::string::npos ? "x86"
                                                                  : "";
        std::string fam;
        std::smatch m;
        if (ver.rfind("14.", 0) == 0 || std::regex_search(name, v14))
            fam = "2015+";
        else if (std::regex_search(name, m, old))
            fam = m[1].str();
        return std::pair{fam, arch};
    };
    {   // each package's newest version, all at once (one winget call each)
        std::vector<std::string> wids;
        for (auto& e : entries) {
            auto [fam, arch] = package_of(trim(e.name), trim(e.version));
            std::string wid = !fam.empty() && !arch.empty() ? "Microsoft.VCRedist." + fam + "." + arch : "";
            if (!wid.empty() && std::find(wids.begin(), wids.end(), wid) == wids.end()) wids.push_back(wid);
        }
        std::vector<std::optional<std::string>> got(wids.size());
        std::vector<std::thread> pool;
        for (size_t i = 0; i < wids.size(); ++i) pool.emplace_back([&, i] { got[i] = b->latest_version(wids[i]); });
        for (auto& t : pool) t.join();
        for (size_t i = 0; i < wids.size(); ++i) latest_cache[wids[i]] = got[i];
    }
    for (auto& e : entries) {
        std::string name = trim(e.name), ver = trim(e.version);
        if (name.empty() || seen.count(name) || std::regex_search(name, minimum)) continue;
        seen.insert(name);
        std::string low = lower(name);
        std::string arch = low.find("arm64") != std::string::npos ? "arm64"
                           : low.find("x64") != std::string::npos ? "x64"
                           : low.find("x86") != std::string::npos ? "x86"
                                                                  : "";
        std::string fam;
        std::smatch m;
        if (ver.rfind("14.", 0) == 0 || std::regex_search(name, v14))
            fam = "2015+";
        else if (std::regex_search(name, m, old))
            fam = m[1].str();
        std::string wid = !fam.empty() && !arch.empty() ? "Microsoft.VCRedist." + fam + "." + arch : "";
        std::string url = fam == "2015+" && !arch.empty() ? "https://aka.ms/vs/17/release/vc_redist." + arch + ".exe" : kVcPage;
        std::optional<std::string> latest;
        if (!wid.empty()) {
            if (!latest_cache.count(wid)) latest_cache[wid] = b->latest_version(wid);
            latest = latest_cache[wid];
        }
        if (wid.empty())
            rows.push_back(make_row(name, ver, "", "unknown", "", "Could not work out which package this is."));
        else if (!latest)
            rows.push_back(make_row(name, ver, "", "unknown", wid,
                                    "Could not read the latest version from winget. Use 'Open download page' to check by hand.", url));
        else if (vless(ver, *latest))
            rows.push_back(make_row(name, ver, *latest, "update", wid,
                                    fam == "2015+" ? "One 2015-2022 package replaces every older 14.x build." : "", url));
        else
            rows.push_back(make_row(name, ver, *latest, "ok", wid, "", url));
    }
    std::string note = rows.empty() ? "No Visual C++ Redistributable packages were found."
                                    : "The 2015-2022 (v14) package covers 2015, 2017, 2019 and 2022. Apps need the older "
                                      "2005-2013 packages only if they were built with them, so keep any you see.";
    return {{"rows", rows}, {"note", note}};
}

// ---- updating ------------------------------------------------------------------------------------------------

Json run_update(const Json& row, const std::function<void(const std::string&, double)>& progress,
                const std::atomic<bool>* cancel) {
    std::vector<std::string> cmd;
    if (row.contains("cmd") && row["cmd"].is_array())
        for (auto& c : row["cmd"]) cmd.push_back(c.get<std::string>());
    auto b = wg::backend();
    wg::Outcome o;
    if (!cmd.empty() && cmd[0] == "winget") {
        std::string id, version, source;
        for (size_t i = 0; i + 1 < cmd.size(); ++i) {
            if (cmd[i] == "--id") id = cmd[i + 1];
            if (cmd[i] == "--version") version = cmd[i + 1];
            if (cmd[i] == "--source") source = cmd[i + 1];
        }
        o = b->install(id, version, source, false, progress, cancel);
    } else if (!cmd.empty()) {   // pip / npm: their own command
        std::vector<std::string> lines;
        try {
            if (progress) progress("install", -1);
            o.code = run_streaming(
                cmd,
                [&](const std::string& l) {
                    std::string t = trim(l);
                    if (t.size() > 1) {
                        lines.push_back(t);
                        if (lines.size() > 12) lines.erase(lines.begin());
                    }
                },
                cancel, std::chrono::minutes(15));
            o.ok = o.code == 0 && !(cancel && cancel->load());
            if (!o.ok) o.reason = cancel && cancel->load() ? "Stopped." : lines.empty() ? "It stopped with exit code " + std::to_string(o.code) + "." : lines.back().substr(0, 200);
        } catch (const std::exception& e) {
            o.reason = e.what();
        }
    } else {
        o = b->install(s8(row, "id"), "", "", true, progress, cancel);
    }
    return {{"ok", o.ok}, {"restart", o.restart}, {"reason", o.reason}};
}

}  // namespace orbit::updates
