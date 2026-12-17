// A line-by-line port of pdu_core.load_settings / save_settings / _clean_dash (Python app 2.0).
// Python's rules, kept on purpose:
//   - isinstance(x, int) is true for True/False, but _finite() and the "not bool" checks rule
//     those out where the Python code does; `x in (0, 1)` matches True, False, 0.0 and 1.0.
//   - s[:n] counts code points; list(d.items())[:n] takes the first n in file order, before any
//     filtering; dict assignment to an existing key keeps its place.
// Known differences (Python would crash or keep a value JSON can't hold): a check_plan that is a
// list or object makes Python's load_settings raise (unhashable); here it's just ignored. NaN /
// Infinity values are dropped (Python keeps them inside "ignore" values).
#include "orbit/settings.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <set>
#include <string>

#include "orbit/app_info.h"
#include "orbit/pytext.h"

namespace orbit {
namespace {

using py::truncate;

bool is_int(const Json& v) {
    return v.is_number_integer();   // (signed or unsigned; never a bool)
}

bool is_num(const Json& v) {
    return v.is_number();            // int or float, not bool
}

double num(const Json& v) {
    if (v.is_number_unsigned()) return static_cast<double>(v.get<std::uint64_t>());
    if (v.is_number_integer()) return static_cast<double>(v.get<std::int64_t>());
    return v.get<double>();
}

// _finite(v): an int or float (not a bool) that isn't NaN or infinite.
bool finite(const Json& v) {
    return is_num(v) && std::isfinite(num(v));
}

// Python's int(v) for an int or a finite float (floats are cut towards zero). Callers only pass
// values already known to be small enough.
Json py_int(const Json& v) {
    if (is_int(v)) return v;
    return Json(static_cast<std::int64_t>(std::trunc(v.get<double>())));
}

// max(lo, min(hi, int(v))) without overflowing on huge values.
std::int64_t clamped_int(const Json& v, std::int64_t lo, std::int64_t hi) {
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        return u > static_cast<std::uint64_t>(hi) ? hi : (std::max)(lo, static_cast<std::int64_t>(u));
    }
    if (v.is_number_integer()) {
        return std::clamp(v.get<std::int64_t>(), lo, hi);
    }
    const double d = std::trunc(std::clamp(v.get<double>(), -1e18, 1e18));
    return std::clamp(static_cast<std::int64_t>(d), lo, hi);
}

// The value under key, or null (dict.get).
const Json& get(const Json& obj, const char* key) {
    static const Json none;
    if (!obj.is_object()) return none;
    const auto it = obj.find(key);
    return it == obj.end() ? none : *it;
}

bool is_str_in(const Json& v, std::initializer_list<const char*> options) {
    if (!v.is_string()) return false;
    const auto& s = v.get_ref<const std::string&>();
    return std::any_of(options.begin(), options.end(), [&](const char* o) { return s == o; });
}

// `v in (0, 1)` in Python: equal to 0 or 1, which True, False, 0.0, -0.0 and 1.0 are.
bool in_zero_one(const Json& v) {
    if (v.is_boolean()) return true;
    if (!is_num(v)) return false;
    const double d = num(v);
    return d == 0.0 || d == 1.0;
}

Json clean_dash(const Json& d, double now) {
    if (!d.is_object()) return Json();   // None
    auto when = [&](const Json& t) { return finite(t) && num(t) > 0 && num(t) < now + 366 * 86400.0; };
    auto count = [&](const Json& n) { return finite(n) && num(n) >= 0 && num(n) < 1e18; };

    Json res = Json::object();
    const Json& r = get(d, "res");
    if (r.is_object()) {
        for (const auto& [key, rec] : r.items()) {
            if (!rec.is_object()) continue;
            Json good = Json::object();
            for (const auto& [name, val] : rec.items()) {
                if (name == "at") {
                    if (when(val)) good[name] = num(val);
                } else if (name == "err") {
                    good[name] = py::truthy(val);
                } else if (count(val)) {
                    good[name] = py_int(val);
                }
            }
            const std::string k = key == "pkg:VC++ Redistributable" ? "pkg:VC++" : key;   // the page's old name
            res[k] = std::move(good);
        }
    }
    Json out = Json::object();
    out["res"] = std::move(res);
    const Json& cl = get(d, "cleared");
    if (cl.is_object()) {   // notifications cleared from the bell: {title: what it said}
        Json c = Json::object();
        int n = 0;
        for (const auto& [k, v] : cl.items()) {
            if (n++ >= 60) break;
            if (v.is_string()) c[truncate(k, 200)] = truncate(v.get_ref<const std::string&>(), 600);
        }
        out["cleared"] = std::move(c);
    }
    for (const char* key : {"upd_hist", "free_hist", "health_hist"}) {
        const Json& hist = get(d, key);
        Json list = Json::array();
        if (hist.is_array()) {
            for (const auto& x : hist) {
                if (x.is_array() && x.size() == 2 && when(x[0]) && count(x[1])) {
                    list.push_back(Json::array({num(x[0]), py_int(x[1])}));
                }
            }
            if (list.size() > 20) {
                list.erase(list.begin(), list.begin() + static_cast<std::ptrdiff_t>(list.size() - 20));
            }
        }
        out[key] = std::move(list);
    }
    return out;
}

Json defaults() {
    Json d = Json::object();
    d["theme"] = "dark";
    d["blur"] = 45;
    d["sidebar_compact"] = false;
    return d;
}

std::optional<std::string> read_file(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return std::nullopt;
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

double unix_now() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

Json sanitize_settings(std::string_view bytes, double now) {
    Json data = defaults();
    // encoding="utf-8-sig": one leading byte order mark is skipped; bytes that aren't UTF-8 fail.
    if (bytes.substr(0, 3) == "\xEF\xBB\xBF") bytes.remove_prefix(3);
    if (!py::valid_utf8(bytes)) return data;
    const auto parsed = parse_json_like_python(bytes);
    if (!parsed || !parsed->is_object()) return data;
    const Json& saved = *parsed;

    const Json& theme = get(saved, "theme");
    if (is_str_in(theme, {"dark", "light"})) data["theme"] = theme;
    if (finite(get(saved, "blur"))) data["blur"] = clamped_int(get(saved, "blur"), 0, 100);
    if (get(saved, "sidebar_compact").is_boolean()) data["sidebar_compact"] = get(saved, "sidebar_compact");
    const Json& at = get(saved, "shutdown_at");
    if (finite(at) && num(at) > 0 && num(at) < now + kShutdownMaxSeconds) data["shutdown_at"] = num(at);
    if (is_str_in(get(saved, "shutdown_action"), {"shutdown", "restart", "sleep", "hibernate"}))
        data["shutdown_action"] = get(saved, "shutdown_action");
    Json dash = clean_dash(get(saved, "dash"), now);
    if (!dash.is_null()) data["dash"] = std::move(dash);

    const Json& skip = get(saved, "skip");   // {page: {row key: skipped version}}
    if (skip.is_object()) {
        Json out = Json::object();
        int n = 0;
        for (const auto& [p, d] : skip.items()) {
            if (n++ >= 20) break;
            if (!d.is_object()) continue;
            Json inner = Json::object();
            int m = 0;
            for (const auto& [k, v] : d.items()) {
                if (m++ >= 500) break;
                if (v.is_string()) inner[truncate(k, 300)] = truncate(v.get_ref<const std::string&>(), 60);
            }
            out[truncate(p, 40)] = std::move(inner);
        }
        data["skip"] = std::move(out);
    }
    const Json& plan = get(saved, "check_plan");
    if (plan.is_string() && std::any_of(std::begin(kCheckPlans), std::end(kCheckPlans),
                                        [&](const char* k) { return plan.get_ref<const std::string&>() == k; }))
        data["check_plan"] = plan;
    const Json& cpus = get(saved, "avoid_cpus");   // logical CPUs this PC's Orbit stays off
    if (cpus.is_array()) {
        std::set<std::int64_t> s;
        size_t i = 0;
        for (const auto& n : cpus) {
            if (i++ >= 64) break;
            if (is_int(n) && num(n) >= 0 && num(n) < 1024) s.insert(static_cast<std::int64_t>(num(n)));
        }
        data["avoid_cpus"] = Json(std::vector<std::int64_t>(s.begin(), s.end()));
    }
    const Json& alerts = get(saved, "alerts");
    if (alerts.is_object()) {
        Json a = Json::object();
        for (const char* k : {"on", "popup", "tray"})
            if (get(alerts, k).is_boolean()) a[k] = get(alerts, k);
        struct Range { const char* k; std::int64_t lo, hi; };
        for (const Range& r : {Range{"cpu", 50, 100}, Range{"mem", 50, 100}, Range{"cpu_temp", 60, 110},
                               Range{"gpu_temp", 60, 110}}) {
            const Json& v = get(alerts, r.k);
            if (finite(v)) {
                // int(max(lo, min(hi, v))): clamp first, then cut towards zero
                const double c = std::clamp(num(v), static_cast<double>(r.lo), static_cast<double>(r.hi));
                a[r.k] = static_cast<std::int64_t>(std::trunc(c));
            }
        }
        data["alerts"] = std::move(a);
    }
    const Json& room = get(saved, "orb_room");   // {planet page: [narrower, shorter]}
    if (room.is_object()) {
        Json out = Json::object();
        int n = 0;
        for (const auto& [k, v] : room.items()) {
            if (n++ >= 40) break;
            if (v.is_array() && v.size() == 2 &&
                std::all_of(v.begin(), v.end(), [](const Json& x) { return is_int(x) && num(x) >= 0 && num(x) < 4000; }))
                out[truncate(k, 80)] = Json::array({py_int(v[0]), py_int(v[1])});
        }
        data["orb_room"] = std::move(out);
    }
    if (is_str_in(get(saved, "appearance"), {"system", "dark", "light"})) data["appearance"] = get(saved, "appearance");
    for (const char* k : {"driver_backup", "autopilot_updates", "privacy_alert"})   // (privacy_alert: C++ only)
        if (get(saved, k).is_boolean()) data[k] = get(saved, k);
    if (in_zero_one(get(saved, "cleanup_section"))) data["cleanup_section"] = get(saved, "cleanup_section");
    const Json& ap = get(saved, "autopilot");
    if (ap.is_string() && py::length(ap.get_ref<const std::string&>()) <= 20) data["autopilot"] = ap;
    // (C++ only: the quiet update check, and the version whose "What's new" was shown)
    const Json& uc = get(saved, "update_checked");
    if (finite(uc) && num(uc) > 0) data["update_checked"] = num(uc);
    for (const char* k : {"update_latest", "seen_version"}) {
        const Json& v = get(saved, k);
        if (v.is_string() && py::length(v.get_ref<const std::string&>()) <= 20) data[k] = v;
    }
    // (C++ only: motion in the app: as Windows' animation effects, always, or never)
    if (is_str_in(get(saved, "animations"), {"windows", "on", "off"})) data["animations"] = get(saved, "animations");
    // (C++ only: the PC the welcome film was shown on, by its Windows machine ID)
    if (const Json& w = get(saved, "welcome_pc"); w.is_string() && py::length(w.get_ref<const std::string&>()) <= 64)
        data["welcome_pc"] = w;
    const Json& set_at = get(saved, "shutdown_set_at");
    if (data.contains("shutdown_at") && finite(set_at)) data["shutdown_set_at"] = num(set_at);
    for (const char* k : {"junk_drives", "clean_protected", "registry_ignore"}) {
        const Json& v = get(saved, k);
        if (v.is_array()) {
            Json list = Json::array();
            size_t i = 0;
            for (const auto& x : v) {
                if (i++ >= 5000) break;
                if (x.is_string()) list.push_back(truncate(x.get_ref<const std::string&>(), 600));
            }
            data[k] = std::move(list);
        }
    }
    const Json& ign = get(saved, "ignore");   // {page: {row key: name}}: updates you chose to hide
    if (ign.is_object()) {
        Json out = Json::object();
        int n = 0;
        for (const auto& [pg, d] : ign.items()) {
            if (n++ >= 20) break;
            if (!d.is_object()) continue;
            Json inner = Json::object();
            int m = 0;
            for (const auto& [k, v] : d.items()) {
                if (m++ >= 500) break;
                if (v.is_string() || v.is_boolean() || is_int(v) || (v.is_number_float() && std::isfinite(num(v))))
                    inner[truncate(k, 300)] = v;
            }
            out[truncate(pg, 40)] = std::move(inner);
        }
        data["ignore"] = std::move(out);
    }
    const Json& prof = get(saved, "profile");   // a profile left on: what it changed, to put back
    if (prof.is_object() && get(prof, "name").is_string() && get(prof, "prev").is_object()) {
        Json prev = Json::object();
        for (const auto& [k, v] : get(prof, "prev").items()) {
            const bool known = k == "plan" || k == "notif" || k == "game" || k == "awake" || k == "icons";
            if (known && (v.is_string() || is_int(v) || v.is_boolean())) prev[k] = v;
        }
        Json p = Json::object();
        p["name"] = truncate(get(prof, "name").get_ref<const std::string&>(), 20);
        p["prev"] = std::move(prev);
        data["profile"] = std::move(p);
    }
    return data;
}

Json load_settings_from(const std::filesystem::path& file, std::optional<double> now) {
    const auto bytes = read_file(file);
    if (!bytes) return defaults();
    return sanitize_settings(*bytes, now.value_or(unix_now()));
}

Json load_settings(std::optional<double> now) {
    const auto path = settings_path();
    if (!path) return defaults();
    return load_settings_from(*path, now);
}

bool save_settings_to(const std::filesystem::path& file, const Json& data) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const std::filesystem::path tmp = file.wstring() + L".tmp";
    const std::string text = dump_json_like_python(data);
    HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                    written == text.size() && ::FlushFileBuffers(h);
    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileW(tmp.c_str());
        return false;
    }
    return ::MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool save_settings(const Json& data) {
    const auto path = settings_path();
    return path && save_settings_to(*path, data);
}

}  // namespace orbit
