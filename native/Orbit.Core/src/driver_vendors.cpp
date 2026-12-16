// The makers' own drivers (pdu_core: Intel's catalog and Wi-Fi page, NVIDIA's lookup, AMD's page),
// ported with the same sources, rules and checks. See native/DRIVERS_ENGINE_PLAN.md §3.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <regex>
#include <set>

#include "drivers_internal.h"
#include "orbit/drivers.h"
#include "orbit/fs.h"
#include "orbit/http.h"
#include "orbit/startup.h"
#include "orbit/winutil.h"
#include "orbit/zip.h"

namespace orbit::drivers {
namespace {

constexpr const char* kIntelPage =
    "https://www.intel.com/content/www/us/en/download/19351/intel-wireless-wi-fi-drivers-for-windows-10-and-windows-11.html";
constexpr const char* kIntelPrefix = "https://downloadmirror.intel.com/";
constexpr const char* kIntelCatalog = "https://dsadata.intel.com/data/en";
constexpr const char* kNvidiaProducts = "https://www.nvidia.com/Download/API/lookupValueSearch.aspx?TypeID=3";
constexpr const char* kNvidiaDriver =
    "https://gfwsl.geforce.com/services_toolkit/services/com/nvidia/services/AjaxDriverService.php?func=DriverManualLookup"
    "&psid={}&pfid={}&osID={}&languageCode=1033&beta=0&isWHQL=1&dltype=-1&dch=1&upCRD=0&qnf=0&sort1=0&numberOfResults=1";
constexpr const char* kNvidiaPrefix = "https://us.download.nvidia.com/";
constexpr const char* kAmdPage = "https://www.amd.com/en/support/download/drivers.html";
constexpr const char* kAmdPrefix = "https://drivers.amd.com/drivers/";

std::string nvidia_url(const std::string& psid, const std::string& pfid, const std::string& os) {
    std::string url = kNvidiaDriver;
    for (const std::string* v : {&psid, &pfid, &os}) url.replace(url.find("{}"), 2, *v);
    return url;
}

const std::vector<std::string> kPageHeaders = {"Accept-Language: en-US,en;q=0.9"};

std::string s(const Json& o, const char* key) {
    if (!o.is_object() || !o.contains(key)) return {};
    const Json& v = o[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number()) return std::format("{}", v.get<double>());
    return {};
}

bool truthy(const Json& o, const char* key) {
    if (!o.is_object() || !o.contains(key)) return false;
    const Json& v = o[key];
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0;
    if (v.is_string()) return !v.get<std::string>().empty();
    return !v.is_null();
}

const Json& arr(const Json& o, const char* key) {
    static const Json empty = Json::array();
    if (!o.is_object() || !o.contains(key) || !o[key].is_array()) return empty;
    return o[key];
}

bool starts(const std::string& a, const std::string& b) { return a.compare(0, b.size(), b) == 0; }
bool ends(const std::string& a, const std::string& b) {
    return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0;
}

std::string base_name(const std::string& url) {
    auto at = url.find_last_of('/');
    return at == std::string::npos ? url : url.substr(at + 1);
}

// fnmatch.fnmatchcase: * ? [seq] [!seq]
bool fnmatch(const char* p, const char* t) {
    for (;; ++p, ++t) {
        if (*p == '*') {
            while (*p == '*') ++p;
            if (!*p) return true;
            for (; *t; ++t)
                if (fnmatch(p, t)) return true;
            return false;
        }
        if (!*p) return !*t;
        if (!*t) return false;
        if (*p == '?') continue;
        if (*p == '[') {
            const char* q = p + 1;
            bool neg = *q == '!';
            if (neg) ++q;
            const char* close = std::strchr(*q == ']' ? q + 1 : q, ']');
            if (!close) {   // no closing bracket: a plain '['
                if (*t != '[') return false;
                continue;
            }
            bool hit = false;
            for (const char* c = q; c < close; ++c) {
                if (c + 2 < close && c[1] == '-') {
                    if (*c <= *t && *t <= c[2]) hit = true;
                    c += 2;
                } else if (*c == *t) {
                    hit = true;
                }
            }
            if (hit == neg) return false;
            p = close;
            continue;
        }
        if (*p != *t) return false;
    }
}

std::set<std::string> hwid_parts(const std::string& hwid) {
    std::string up = upper(hwid);
    auto at = up.find('\\');
    std::string body = at == std::string::npos ? up : up.substr(at + 1, up.find('\\', at + 1) - at - 1);
    std::set<std::string> out;
    size_t from = 0;
    for (;;) {
        auto amp = body.find('&', from);
        out.insert(body.substr(from, amp == std::string::npos ? std::string::npos : amp - from));
        if (amp == std::string::npos) break;
        from = amp + 1;
    }
    return out;
}

bool detect_match(const std::string& pattern, const std::vector<std::set<std::string>>& part_sets) {
    std::vector<std::string> want;
    std::string up = upper(pattern);
    size_t from = 0;
    for (;;) {
        auto amp = up.find('&', from);
        want.push_back(up.substr(from, amp == std::string::npos ? std::string::npos : amp - from));
        if (amp == std::string::npos) break;
        from = amp + 1;
    }
    for (auto& parts : part_sets) {
        bool all = true;
        for (auto& w : want) {
            bool any = false;
            for (auto& p : parts)
                if (fnmatch(w.c_str(), p.c_str())) {
                    any = true;
                    break;
                }
            if (!any) {
                all = false;
                break;
            }
        }
        if (all) return true;
    }
    return false;
}

bool os_ok(const Json& list, const std::string& tag) {
    for (auto& o : list)
        if (o.is_string() && starts(o.get<std::string>(), tag) && ends(o.get<std::string>(), "-64")) return true;
    return false;
}

// Every match of `re` that starts at an occurrence of `lead` (re must begin with it), in order and not
// overlapping, as its groups (0 = the whole match): re.findall without running a regex over a whole page.
std::vector<std::vector<std::string>> find_from(const std::string& text, const std::string& lead, const std::regex& re,
                                                size_t window = 400) {
    std::vector<std::vector<std::string>> out;
    size_t at = 0;
    while ((at = text.find(lead, at)) != std::string::npos) {
        const std::string part = text.substr(at, window);
        std::smatch m;
        if (std::regex_search(part, m, re, std::regex_constants::match_continuous)) {
            std::vector<std::string> groups;
            for (size_t g = 0; g < m.size(); ++g) groups.push_back(m[g].str());
            out.push_back(std::move(groups));
            at += static_cast<size_t>(m.length(0));
        } else {
            at += lead.size();
        }
    }
    return out;
}

std::string url_unquote(const std::string& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size() && std::isxdigit(static_cast<unsigned char>(v[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(v[i + 2]))) {
            out += static_cast<char>(std::stoi(v.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += v[i];
        }
    }
    return fs::utf8(fs::wide(out));   // bad UTF-8 -> U+FFFD (errors="replace")
}

std::string strip(std::string v) {
    auto sp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!v.empty() && sp(static_cast<unsigned char>(v.back()))) v.pop_back();
    size_t i = 0;
    while (i < v.size() && sp(static_cast<unsigned char>(v[i]))) ++i;
    return v.substr(i);
}

std::string drop_nvidia(const std::string& name) {   // re.sub(r"^nvidia\s+", "", name.strip(), flags=re.I)
    std::string v = strip(name);
    if (v.size() > 6 && lower(v.substr(0, 6)) == "nvidia" && std::isspace(static_cast<unsigned char>(v[6]))) {
        size_t i = 6;
        while (i < v.size() && std::isspace(static_cast<unsigned char>(v[i]))) ++i;
        return v.substr(i);
    }
    return v;
}

std::string nv_date(const std::string& v) {   // "%a %b %d, %Y" -> iso
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const std::regex re(R"(^([A-Za-z]{3}) ([A-Za-z]{3}) (\d{1,2}), (\d{4})$)");
    std::smatch m;
    if (!std::regex_match(v, m, re)) return {};
    int mon = 0;
    for (int i = 0; i < 12; ++i)
        if (lower(m[2].str()) == lower(months[i])) mon = i + 1;
    int day = std::stoi(m[3].str());
    if (!mon || day < 1 || day > 31) return {};
    return std::format("{}-{:02}-{:02}", m[4].str(), mon, day);
}

void remove_quietly(const std::wstring& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

// _require_signer: a valid Authenticode signature whose signer names the company, or the file (or
// cleanup) is deleted.
void require_signer(const std::wstring& path, std::initializer_list<const char*> words, const std::string& company,
                    const std::wstring& cleanup = {}) {
    Json v = startup::verify_file(path);
    std::string signer = lower(s(v, "signer"));
    bool named = false;
    for (auto w : words)
        if (signer.find(w) != std::string::npos) named = true;
    if (s(v, "status") != "Signed" || !named) {
        remove_quietly(cleanup.empty() ? path : cleanup);
        throw std::runtime_error("The download isn't validly signed by " + company + " (" + s(v, "status") +
                                 "), so it was deleted.");
    }
}

}  // namespace

// ---- finding the cards and adapters ----
Json find_intel_wifi(const Json& installed) {
    static const std::regex re(R"(wi-?fi|wireless|\bAX\d{3}|\bBE\d{3})", std::regex::icase);
    Json out = Json::array();
    for (auto& d : installed) {
        std::string vendor = s(d, "DriverProviderName") + " " + s(d, "Manufacturer");
        if (upper(s(d, "DeviceClass")) == "NET" && lower(vendor).find("intel") != std::string::npos &&
            std::regex_search(s(d, "DeviceName"), re))
            out.push_back(d);
    }
    return out;
}

Json find_nvidia_gpus(const Json& installed) {
    Json out = Json::array();
    for (auto& d : installed)
        if (upper(s(d, "DeviceClass")) == "DISPLAY" &&
            lower(s(d, "DeviceName") + " " + s(d, "DriverProviderName")).find("nvidia") != std::string::npos)
            out.push_back(d);
    return out;
}

Json find_amd_gpus(const Json& installed) {
    static const std::regex re(R"(\bamd\b|radeon|advanced micro|\bati\b)", std::regex::icase);
    Json out = Json::array();
    for (auto& d : installed)
        if (upper(s(d, "DeviceClass")) == "DISPLAY" && std::regex_search(s(d, "DeviceName") + " " + s(d, "DriverProviderName"), re))
            out.push_back(d);
    return out;
}

std::string nvidia_version(const std::string& win_ver) {
    std::vector<std::string> parts;
    size_t from = 0;
    for (;;) {
        auto dot = win_ver.find('.', from);
        parts.push_back(win_ver.substr(from, dot == std::string::npos ? std::string::npos : dot - from));
        if (dot == std::string::npos) break;
        from = dot + 1;
    }
    std::string joined;
    for (size_t i = parts.size() >= 2 ? parts.size() - 2 : 0; i < parts.size(); ++i) joined += parts[i];
    std::string digits;
    for (char c : joined)
        if (c >= '0' && c <= '9') digits += c;
    if (digits.size() < 5) return {};
    std::string d = digits.substr(digits.size() - 5);
    return std::to_string(std::stoi(d.substr(0, 3))) + "." + d.substr(3);
}

bool windows11() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    static const bool v = [] {
        OSVERSIONINFOW info{sizeof info};
        if (auto f = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")); f && f(&info) == 0)
            return info.dwBuildNumber >= 22000;
        return false;
    }();
    return v;
}

// ---- Intel ----
Json fetch_intel_catalog() {
    Json data;
    try {
        std::string raw = http::get(kIntelCatalog);
        data = Json::parse(zip::read(raw, "software-configurations.json"));
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("could not read Intel's driver list (") + e.what() + ")");
    }
    if (!data.is_array()) throw std::runtime_error("Intel's driver list wasn't understood");
    return data;
}

Json intel_latest_wifi(const Json& catalog) {
    static const std::regex file_re(R"(https://downloadmirror\.intel\.com/\d+/WiFi-(\d+(?:\.\d+)+)-Driver64-Win10-Win11\.exe)");
    Json best;
    for (auto& entry : catalog.is_array() ? catalog : Json::array()) {
        for (auto& f : arr(entry, "Files")) {
            std::string url = s(f, "Url");
            std::smatch m;
            if (std::regex_match(url, m, file_re) && !truthy(entry, "IsBeta") &&
                (best.is_null() || version3(m[1].str()) > version3(s(best, "version"))))
                best = {{"version", m[1].str()}, {"url", url}, {"sha512", nullptr}, {"sha1", lower(s(f, "Hash"))}};
        }
    }
    if (!best.is_null()) return best;

    std::string html;
    try {
        html = http::get(kIntelPage, kPageHeaders);
    } catch (const http::Error& e) {
        if (e.status == 403 || e.status == 429)
            throw IntelBlocked("Intel's site blocks automatic checks (HTTP " + std::to_string(e.status) + ")");
        throw std::runtime_error(std::string("could not reach Intel's page (") + e.what() + ")");
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("could not reach Intel's page (") + e.what() + ")");
    }
    static const std::regex page_re(R"((https://downloadmirror\.intel\.com/\d+/WiFi-(\d+(?:\.\d+)+)-Driver64-Win10-Win11\.exe))");
    auto found = find_from(html, kIntelPrefix, page_re);
    if (found.empty()) throw std::runtime_error("Intel's page layout was not recognised");
    const auto* top = &found[0];
    for (auto& m : found)
        if (version3(m[2]) > version3((*top)[2])) top = &m;
    std::set<std::string> hashes;   // \b[0-9A-Fa-f]{128}\b
    for (size_t i = 0; i < html.size();) {
        auto word = [&](size_t k) { return std::isalnum(static_cast<unsigned char>(html[k])) || html[k] == '_'; };
        if (!word(i)) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < html.size() && word(j)) ++j;
        if (j - i == 128 && std::all_of(html.begin() + static_cast<long long>(i), html.begin() + static_cast<long long>(j),
                                        [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }))
            hashes.insert(lower(html.substr(i, 128)));
        i = j;
    }
    Json sha = hashes.size() == 1 ? Json(*hashes.begin()) : Json(nullptr);
    return {{"version", (*top)[2]}, {"url", (*top)[1]}, {"sha512", sha}};
}

Json intel_catalog_updates(const Json& installed, const Json& catalog, bool win11) {
    const std::string tag = win11 ? "windows-11" : "windows-10";
    Json found = Json::array();
    for (auto& d : installed) {
        std::vector<std::string> ids;
        for (auto& h : arr(d, "HardwareIds"))
            if (h.is_string()) ids.push_back(h.get<std::string>());
        if (ids.empty() && !s(d, "HardWareID").empty()) ids.push_back(s(d, "HardWareID"));
        ids.push_back(s(d, "DeviceID"));
        std::string joined;
        for (auto& i : ids) joined += upper(i) + " ";
        if (joined.find("VEN_8086") == std::string::npos && joined.find("VID_8087") == std::string::npos) continue;
        std::vector<std::set<std::string>> part_sets;
        for (auto& i : ids)
            if (!i.empty()) part_sets.push_back(hwid_parts(i));
        std::vector<long long> best_v;
        const Json *best_comp = nullptr, *best_entry = nullptr, *best_file = nullptr;
        for (auto& entry : catalog) {
            if (truthy(entry, "IsBeta")) continue;
            const Json* file = nullptr;
            for (auto& f : arr(entry, "Files"))
                if (starts(s(f, "Url"), kIntelPrefix) && os_ok(arr(f, "OperatingSystems"), tag)) {
                    file = &f;
                    break;
                }
            if (!file) continue;
            for (auto& comp : arr(entry, "Components")) {
                const Json& osx = arr(comp, "OperatingSystemOverrides");
                if (s(comp, "DetectionType") != "Default" || s(comp, "Version").empty() || (!osx.empty() && !os_ok(osx, tag)))
                    continue;
                bool hit = false;
                for (auto& p : arr(comp, "DetectionValues"))
                    if (p.is_string() && detect_match(p.get<std::string>(), part_sets)) {
                        hit = true;
                        break;
                    }
                if (!hit) continue;
                auto v = full_version(s(comp, "Version"));
                if (!best_comp || v > best_v) {
                    best_v = v;
                    best_comp = &comp;
                    best_entry = &entry;
                    best_file = file;
                }
            }
        }
        std::string have = s(d, "DriverVersion");
        if (best_comp && best_v > full_version(have)) {
            std::string name = s(*best_entry, "Name");
            if (name.empty()) name = "Intel driver";
            for (const char* mark : {"\xC2\xAE", "\xE2\x84\xA2", "*"})   // ® ™ *
                for (size_t at; (at = name.find(mark)) != std::string::npos;) name.erase(at, std::strlen(mark));
            double size = (*best_file).contains("Size") && (*best_file)["Size"].is_number() ? (*best_file)["Size"].get<double>() : 0;
            std::string dname = s(d, "DeviceName");
            found.push_back({{"device", dname.empty() ? "Intel device" : dname},
                             {"device_id", s(d, "DeviceID")},
                             {"have", have},
                             {"version", s(*best_comp, "Version")},
                             {"name", strip(name)},
                             {"package", s(*best_entry, "Version")},
                             {"url", s(*best_file, "Url")},
                             {"sha1", lower(s(*best_file, "Hash"))},
                             {"size", size ? std::format("{:.0f} MB", size / (1 << 20)) : ""},
                             {"date", s(*best_entry, "DisplayReleaseDate").substr(0, 10)},
                             {"klass", s(d, "DeviceClass")},
                             {"page", s(*best_entry, "Url")}});
        }
    }
    return found;
}

// ---- NVIDIA ----
Json fetch_nvidia_latest(const std::string& gpu_name, bool win11) {
    std::string want = lower(drop_nvidia(gpu_name));
    std::string xml;
    try {
        xml = http::get(kNvidiaProducts, kPageHeaders);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("could not reach NVIDIA (") + e.what() + ")");
    }
    // <LookupValue ParentID="(\d+)"[^>]*>\s*<Name>([^<]*)</Name>\s*<Value>(\d+)</Value>
    std::string psid, pfid;
    const std::string lead = "<LookupValue ParentID=\"";
    for (size_t at = 0; (at = xml.find(lead, at)) != std::string::npos;) {
        size_t p = at + lead.size(), q = p;
        at = p;
        while (q < xml.size() && std::isdigit(static_cast<unsigned char>(xml[q]))) ++q;
        if (q == p || q >= xml.size() || xml[q] != '"') continue;
        size_t gt = xml.find('>', q);
        if (gt == std::string::npos) break;
        size_t k = gt + 1;
        auto ws = [&] {
            while (k < xml.size() && std::isspace(static_cast<unsigned char>(xml[k]))) ++k;
        };
        auto lit = [&](const char* t) {
            if (xml.compare(k, std::strlen(t), t) != 0) return false;
            k += std::strlen(t);
            return true;
        };
        ws();
        if (!lit("<Name>")) continue;
        size_t name_end = xml.find('<', k);
        if (name_end == std::string::npos) break;
        std::string name = xml.substr(k, name_end - k);
        k = name_end;
        if (!lit("</Name>")) continue;
        ws();
        if (!lit("<Value>")) continue;
        size_t v0 = k;
        while (k < xml.size() && std::isdigit(static_cast<unsigned char>(xml[k]))) ++k;
        if (k == v0) continue;
        std::string value = xml.substr(v0, k - v0);
        if (!lit("</Value>")) continue;
        if (lower(drop_nvidia(name)) == want) {
            psid = xml.substr(p, q - p);
            pfid = value;
            break;
        }
    }
    if (psid.empty()) throw std::runtime_error("NVIDIA's driver search doesn't list " + gpu_name);
    Json info;
    try {
        std::string body = http::get(nvidia_url(psid, pfid, win11 ? "135" : "57"),
                                     kPageHeaders);
        info = Json::parse(body).at("IDS").at(0).at("downloadInfo");
        if (!info.is_object()) throw std::runtime_error("");
    } catch (const http::Error& e) {
        throw std::runtime_error(std::string("could not reach NVIDIA (") + e.what() + ")");
    } catch (const std::exception&) {
        throw std::runtime_error("NVIDIA's driver lookup gave an answer that wasn't understood");
    }
    std::string url = s(info, "DownloadURL");
    if (!starts(url, kNvidiaPrefix) || !ends(lower(url), ".exe"))
        throw std::runtime_error("NVIDIA's driver lookup pointed to an unexpected address");
    std::string name = s(info, "Name");
    return {{"version", s(info, "Version")},
            {"url", url},
            {"size", s(info, "DownloadURLFileSize")},
            {"name", name.empty() ? "GeForce Game Ready Driver" : url_unquote(name)},
            {"date", nv_date(s(info, "ReleaseDateTime"))},
            {"details", s(info, "DetailsURL")}};
}

// ---- AMD ----
Json fetch_amd_latest() {
    std::string html;
    try {
        html = http::get(kAmdPage, kPageHeaders);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("could not reach AMD (") + e.what() + ")");
    }
    static const std::regex re(
        R"((https://drivers\.amd\.com/drivers/installer/[\d.]+/whql/amd-software-adrenalin-edition-(\d+\.\d+\.\d+)-minimalsetup-(\d{6})_web\.exe))");
    auto found = find_from(html, "https://drivers.amd.com/drivers/installer/", re);
    if (found.empty()) throw std::runtime_error("AMD's driver page layout was not recognised");
    const auto* top = &found[0];
    for (auto& m : found)
        if (full_version(m[2]) > full_version((*top)[2])) top = &m;
    std::string ymd = (*top)[3];
    return {{"version", (*top)[2]},
            {"url", (*top)[1]},
            {"date", "20" + ymd.substr(0, 2) + "-" + ymd.substr(2, 2) + "-" + ymd.substr(4)}};
}

// ---- downloads ----
std::wstring download_vendor(const Json& update, const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                             const std::atomic<bool>* cancel) {
    const std::string src = s(update, "source");
    const Json info = update.contains("vendor") ? update["vendor"] : Json::object();
    const std::string url = s(info, "url");
    const std::string low = lower(url);
    const std::wstring dest = fs::join(fs::gettempdir(), fs::wide(base_name(url)));

    if (src == "nvidia") {
        if (!starts(url, kNvidiaPrefix) || !ends(low, ".exe")) throw std::runtime_error("Refusing to download from an unexpected address.");
        http::download(url, dest, {}, progress, cancel);
        require_signer(dest, {"nvidia"}, "NVIDIA");
        return dest;
    }
    if (src == "amd") {
        if (!starts(url, kAmdPrefix) || !ends(low, ".exe")) throw std::runtime_error("Refusing to download from an unexpected address.");
        http::download(url, dest, {"Referer: https://www.amd.com/"}, progress, cancel);
        require_signer(dest, {"advanced micro devices", "amd"}, "AMD");
        return dest;
    }
    if (src == "intelwifi") {
        if (!starts(url, kIntelPrefix) || !ends(low, ".exe")) throw std::runtime_error("Refusing to download from an unexpected address.");
        const std::string sha1 = s(info, "sha1"), sha512 = lower(s(info, "sha512"));
        bool have = !sha1.empty() && win::file_hash_hex(dest, L"SHA1") == sha1;
        if (!have) http::download(url, dest, {}, progress, cancel);
        if ((!sha1.empty() && win::file_hash_hex(dest, L"SHA1") != sha1) ||
            (sha1.empty() && !sha512.empty() && win::file_hash_hex(dest, L"SHA512") != sha512)) {
            remove_quietly(dest);
            throw std::runtime_error("Checksum mismatch - the download was deleted.");
        }
        require_signer(dest, {"intel"}, "Intel");   // (Python checked only the hash)
        return dest;
    }
    if (src == "intel") {
        if (!starts(url, kIntelPrefix) || !(ends(low, ".exe") || ends(low, ".zip")))
            throw std::runtime_error("Refusing to download from an unexpected address.");
        const std::string sha1 = s(info, "sha1");
        if (sha1.empty()) throw std::runtime_error("The download doesn't match Intel's checksum, so it was deleted.");
        if (win::file_hash_hex(dest, L"SHA1") != sha1) http::download(url, dest, {}, progress, cancel);
        if (win::file_hash_hex(dest, L"SHA1") != sha1) {
            remove_quietly(dest);
            throw std::runtime_error("The download doesn't match Intel's checksum, so it was deleted.");
        }
        if (ends(low, ".exe")) {
            require_signer(dest, {"intel"}, "Intel");
            return dest;
        }
        std::wstring folder = dest.substr(0, dest.size() - 4);
        remove_quietly(folder);
        {
            std::string raw;
            {
                std::ifstream f(std::filesystem::path(dest), std::ios::binary);
                raw.assign(std::istreambuf_iterator<char>(f), {});
            }
            try {
                zip::extract(raw, folder);
            } catch (const zip::Error& e) {
                remove_quietly(folder);
                throw std::runtime_error(std::string(e.what()) == "the package contains an unsafe path"
                                             ? "Intel's package contains an unsafe path."
                                             : std::string("Intel's package couldn't be unpacked (") + e.what() + ").");
            }
        }
        remove_quietly(dest);
        std::vector<std::wstring> tops;
        for (auto& n : fs::listdir(folder))
            if (ends(lower(fs::utf8(n)), ".exe") && fs::isfile(fs::join(folder, n))) tops.push_back(n);
        std::sort(tops.begin(), tops.end(), [](const std::wstring& a, const std::wstring& b) {
            std::string la = lower(fs::utf8(a)), lb = lower(fs::utf8(b));
            bool sa = !(starts(la, "setup") || starts(la, "install")), sb = !(starts(lb, "setup") || starts(lb, "install"));
            return sa != sb ? sa < sb : la < lb;
        });
        if (tops.empty()) {
            sys().open(folder);
            throw std::runtime_error("Intel's package has no installer to start; its folder was opened instead.");
        }
        std::wstring exe = fs::join(folder, tops[0]);
        require_signer(exe, {"intel"}, "Intel", folder);
        return exe;
    }
    throw std::runtime_error("This update has no download.");
}

}  // namespace orbit::drivers
