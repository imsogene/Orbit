#include "orbit/move.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <fstream>
#include <regex>
#include <set>

#include "orbit/app_info.h"
#include "orbit/fs.h"
#include "orbit/programs.h"
#include "orbit/settings.h"
#include "orbit/winget_backend.h"

namespace orbit::move {
namespace {

const char* kFormat = "orbit-move";
const char* const kSkipSettings[] = {"profile", "orb_room", "autopilot", "window", "geometry", "sidebar_compact",
                                     "avoid_cpus", "blur"};   // (this PC's own)

bool skipped(const std::string& k) {
    for (auto* s : kSkipSettings)
        if (k == s) return true;
    return false;
}

std::string s8(const Json& e, const char* k) {
    return e.contains(k) && e[k].is_string() ? e[k].get<std::string>() : std::string();
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// pdu_move._winget_list: what winget sees installed and can name ([{name, id, version, source}]).
std::vector<Json> winget_list() {
    std::vector<Json> out;
    if (!wg::winget_available()) return out;
    wg::ListResult l;
    try {
        l = wg::backend()->list(nullptr);
    } catch (const std::exception&) {
        return out;
    }
    auto take = [&](const std::vector<wg::Pkg>& v, bool store_only) {
        for (auto& p : v) {
            if (p.truncated || (p.source != "winget" && p.source != "msstore")) continue;
            if (store_only && p.source != "msstore") continue;
            out.push_back({{"name", p.name}, {"id", p.id}, {"version", p.installed}, {"source", p.source}});
        }
    };
    take(l.upgrades, false);
    take(l.current, false);
    take(l.untracked, true);
    return out;
}

std::string computer_name() {
    wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    return GetComputerNameW(buf, &n) ? fs::utf8(buf) : std::string();
}

std::string windows_version() {
    // platform.version(): "10.0.<build>"
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof vi;
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))
        fn(&vi);
    return std::to_string(vi.dwMajorVersion) + "." + std::to_string(vi.dwMinorVersion) + "." + std::to_string(vi.dwBuildNumber);
}

}  // namespace

std::string norm(const std::string& name) {
    static const std::wregex strip(LR"(\(.*?\)|\bx64\b|\bx86\b|\b\d+(\.\d+)+\b)");
    std::wstring t = std::regex_replace(fs::py_lower(fs::wide(name)), strip, L"");
    std::string out;
    for (wchar_t c : t)
        if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) out += static_cast<char>(c);
    return out;
}

Json export_bundle(const std::filesystem::path& path, const std::function<void(const std::string&)>& note) {
    auto say = [&](const char* s) {
        if (note) note(s);
    };
    say("Reading the apps winget knows");
    auto wg_items = winget_list();
    say("Reading every installed program");
    Json progs = programs::read_installed_programs();
    std::map<std::string, const Json*> by_name;
    for (auto& w : wg_items) by_name[norm(s8(w, "name"))] = &w;
    Json apps = Json::array();
    std::set<std::string> seen;
    for (auto& w : wg_items) {
        apps.push_back({{"name", w["name"]}, {"version", w["version"]}, {"publisher", ""}, {"id", w["id"]}, {"source", w["source"]}});
        seen.insert(norm(s8(w, "name")));
    }
    for (auto& p : progs) {
        std::string n = norm(s8(p, "name"));
        if (n.empty() || seen.count(n)) continue;
        seen.insert(n);
        auto it = by_name.find(n);
        const Json* w = it == by_name.end() ? nullptr : it->second;
        apps.push_back({{"name", p["name"]},
                        {"version", s8(p, "version")},
                        {"publisher", s8(p, "publisher")},
                        {"id", w ? s8(*w, "id") : ""},
                        {"source", w ? s8(*w, "source") : ""},
                        {"site", s8(p, "site")}});
    }
    std::stable_sort(apps.begin(), apps.end(), [](const Json& a, const Json& b) {
        return fs::py_less(fs::py_lower(fs::wide(s8(a, "name"))), fs::py_lower(fs::wide(s8(b, "name"))));
    });
    say("Adding Orbit's settings");
    Json settings = Json::object();
    Json current = load_settings();
    if (current.is_object())
        for (auto& [k, v] : current.items())
            if (!skipped(k)) settings[k] = v;
    const double made = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    Json bundle = {{"format", kFormat},           {"version", 1},
                   {"made", made},                {"from", computer_name()},
                   {"windows", windows_version()}, {"orbit", fs::utf8(std::wstring(kAppVersion))},
                   {"apps", apps},                {"settings", settings}};
    std::filesystem::path tmp = path;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        if (!f) throw std::runtime_error("couldn't write " + fs::utf8(path.wstring()));
        std::string text = bundle.dump(1, ' ', true);
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) throw std::runtime_error("couldn't write " + fs::utf8(path.wstring()));
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        throw std::runtime_error("couldn't write " + fs::utf8(path.wstring()));
    return bundle;
}

Json read_bundle(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("couldn't open that file");
    std::string text((std::istreambuf_iterator<char>(f)), {});
    auto b = parse_json_like_python(text);
    if (!b || !b->is_object() || !b->contains("format") || (*b)["format"] != kFormat || !b->contains("apps") ||
        !(*b)["apps"].is_array())
        throw std::runtime_error("That isn't an Orbit move file.");
    return *b;
}

Json plan(const Json& bundle, const std::function<void(const std::string&)>& note) {
    if (note) note("Reading this PC's apps");
    std::set<std::string> here_ids, here_names;
    for (auto& w : winget_list()) here_ids.insert(lower(s8(w, "id")));
    for (auto& p : programs::read_installed_programs()) here_names.insert(norm(s8(p, "name")));
    Json out = Json::array();
    if (!bundle.contains("apps") || !bundle["apps"].is_array()) return out;
    for (auto& a : bundle["apps"]) {
        if (!a.is_object() || s8(a, "name").empty()) continue;
        std::string id = s8(a, "id");
        std::string state = (!id.empty() && here_ids.count(lower(id))) || here_names.count(norm(s8(a, "name"))) ? "here"
                            : !id.empty()                                                                    ? "install"
                                                                                                             : "manual";
        Json r = a;
        r["state"] = state;
        out.push_back(r);
    }
    return out;
}

Json install(const std::string& id, const std::string& source, const std::function<void(const std::string&, double)>& progress,
             const std::atomic<bool>* cancel) {
    auto o = wg::backend()->install(id, "", source, false, progress, cancel);
    if (o.ok) return {{"ok", true}, {"message", o.restart ? "Installed (restart to finish)" : "Installed"}};
    if (o.already) return {{"ok", true}, {"message", "Already installed"}};
    return {{"ok", false}, {"message", o.reason.empty() ? "winget couldn't install it" : o.reason}};
}

Json apply_settings(const Json& bundle, const Json& current) {
    Json out = current.is_object() ? current : Json::object();
    if (bundle.contains("settings") && bundle["settings"].is_object())
        for (auto& [k, v] : bundle["settings"].items())
            if (!skipped(k)) out[k] = v;
    return out;
}

}  // namespace orbit::move
