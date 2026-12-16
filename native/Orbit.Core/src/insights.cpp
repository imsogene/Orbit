// pdu_insights.py, ported: see orbit/insights.h. Python's names and order are kept so the two can be
// compared finding by finding (native/tools/parity/check_insights.py).
#include "orbit/insights.h"

#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <batclass.h>
#include <devguid.h>
#include <objbase.h>
#include <setupapi.h>
#include <shlwapi.h>
#include <wbemidl.h>
#include <winevt.h>
#include <xmllite.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <optional>
#include <ctime>
#include <format>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <thread>

#include <winrt/base.h>

#include "orbit/fs.h"
#include "orbit/winutil.h"

#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "xmllite.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "wbemuuid.lib")

namespace orbit::insights {
namespace {

using fs::utf8;
using fs::wide;
using winrt::com_ptr;

std::mutex g_mu;
EventSource g_source;

double now_s() { return static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                std::chrono::system_clock::now().time_since_epoch()).count()) / 1e6; }

std::string s_(const Json& o, const char* k) { return o.is_object() && o.contains(k) && o[k].is_string() ? o[k].get<std::string>() : std::string(); }
double when_of(const Json& f) { return f.contains("when") && f["when"].is_number() ? f["when"].get<double>() : 0; }
bool has_when(const Json& f) { return f.contains("when") && f["when"].is_number(); }
long long days_between(double now, double t) { return static_cast<long long>(std::floor((now - t) / 86400.0)); }   // timedelta.days

std::string lower(std::string v) {
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v;
}
std::string get_d(const Json& e, const char* k) {   // e["d"].get(k) as text ("" when missing)
    return e.contains("d") && e["d"].is_object() && e["d"].contains(k) && e["d"][k].is_string() ? e["d"][k].get<std::string>() : std::string();
}
std::string get_v(const Json& e, size_t i) {
    return e.contains("v") && e["v"].is_array() && i < e["v"].size() ? e["v"][i].get<std::string>() : std::string();
}
size_t v_len(const Json& e) { return e.contains("v") && e["v"].is_array() ? e["v"].size() : 0; }

// ISO 8601 UTC ("2026-12-08T01:02:24.1234567Z") -> unix seconds
std::optional<double> parse_iso(const std::string& t) {
    int y, mo, d, h, mi;
    double s;
    if (sscanf_s(t.c_str(), "%d-%d-%dT%d:%d:%lf", &y, &mo, &d, &h, &mi, &s) != 6) return std::nullopt;
    SYSTEMTIME st{static_cast<WORD>(y), static_cast<WORD>(mo), 0, static_cast<WORD>(d), static_cast<WORD>(h), static_cast<WORD>(mi), 0, 0};
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return std::nullopt;
    const auto v = (static_cast<long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return static_cast<double>(v - 116444736000000000LL) / 1e7 + s;
}

// ---------------------------------------------------------------- event XML (a tiny DOM over XmlLite)
struct XNode {
    std::wstring name;
    std::map<std::wstring, std::wstring> attrs;
    std::wstring text;   // its own text
    std::vector<XNode> kids;
    std::wstring inner() const {
        std::wstring t = text;
        for (auto& k : kids) t += k.inner();
        return t;
    }
    const XNode* child(const wchar_t* n) const {
        for (auto& k : kids)
            if (k.name == n) return &k;
        return nullptr;
    }
};

std::optional<XNode> parse_xml(const std::wstring& xml) {
    com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(xml.data()), static_cast<UINT>(xml.size() * sizeof(wchar_t))));
    if (!stream) return std::nullopt;
    com_ptr<IXmlReader> reader;
    if (FAILED(CreateXmlReader(__uuidof(IXmlReader), reader.put_void(), nullptr))) return std::nullopt;
    com_ptr<IUnknown> input;
    if (FAILED(CreateXmlReaderInputWithEncodingName(stream.get(), nullptr, L"utf-16", FALSE, nullptr, input.put()))) return std::nullopt;
    reader->SetInput(input.get());
    XNode root;
    std::vector<XNode*> stack = {&root};
    XmlNodeType type;
    while (reader->Read(&type) == S_OK) {
        if (type == XmlNodeType_Element) {
            const wchar_t* local = nullptr;
            reader->GetLocalName(&local, nullptr);
            XNode n;
            n.name = local ? local : L"";
            for (HRESULT hr = reader->MoveToFirstAttribute(); hr == S_OK; hr = reader->MoveToNextAttribute()) {
                const wchar_t *an = nullptr, *av = nullptr;
                reader->GetLocalName(&an, nullptr);
                reader->GetValue(&av, nullptr);
                if (an && wcscmp(an, L"xmlns") != 0) n.attrs[an] = av ? av : L"";
            }
            reader->MoveToElement();
            const bool empty = reader->IsEmptyElement();
            stack.back()->kids.push_back(std::move(n));
            if (!empty) stack.push_back(&stack.back()->kids.back());
        } else if (type == XmlNodeType_EndElement) {
            if (stack.size() > 1) stack.pop_back();
        } else if (type == XmlNodeType_Text || type == XmlNodeType_CDATA) {
            const wchar_t* v = nullptr;
            reader->GetValue(&v, nullptr);
            if (v) stack.back()->text += v;
        }
    }
    if (root.kids.empty()) return std::nullopt;
    return std::move(root.kids[0]);
}

struct EvtHandle {
    EVT_HANDLE h = nullptr;
    ~EvtHandle() {
        if (h) EvtClose(h);
    }
};

std::wstring render_xml(EVT_HANDLE e) {
    DWORD used = 0, props = 0;
    EvtRender(nullptr, e, EvtRenderEventXml, 0, nullptr, &used, &props);
    std::vector<wchar_t> buf(used / sizeof(wchar_t) + 1);
    if (!EvtRender(nullptr, e, EvtRenderEventXml, static_cast<DWORD>(buf.size() * sizeof(wchar_t)), buf.data(), &used, &props)) return L"";
    return buf.data();
}

std::wstring format_message(EVT_HANDLE e, const std::wstring& provider) {
    static std::mutex mu;
    static std::map<std::wstring, EVT_HANDLE> pubs;
    EVT_HANDLE pub = nullptr;
    {
        std::lock_guard g(mu);
        auto it = pubs.find(provider);
        if (it == pubs.end()) it = pubs.emplace(provider, EvtOpenPublisherMetadata(nullptr, provider.c_str(), nullptr, 0, 0)).first;
        pub = it->second;
    }
    if (!pub) return L"";
    DWORD used = 0;
    EvtFormatMessage(pub, e, 0, 0, nullptr, EvtFormatMessageEvent, 0, nullptr, &used);
    if (!used) return L"";
    std::vector<wchar_t> buf(used + 1);
    if (!EvtFormatMessage(pub, e, 0, 0, nullptr, EvtFormatMessageEvent, static_cast<DWORD>(buf.size()), buf.data(), &used)) return L"";
    return buf.data();
}

Json real_events(const std::string& log, int days, const std::vector<int>& ids, const std::string& provider, int max_events,
                 bool with_message) {
    std::wstring sys = L"TimeCreated[timediff(@SystemTime) <= " + std::to_wstring(static_cast<long long>(days) * 86400000LL) + L"]";
    if (!ids.empty()) {
        std::wstring o;
        for (size_t i = 0; i < ids.size(); ++i) o += (i ? L" or " : L"") + std::wstring(L"EventID=") + std::to_wstring(ids[i]);
        sys = L"(" + o + L") and " + sys;
    }
    if (!provider.empty()) sys = L"Provider[@Name='" + wide(provider) + L"'] and " + sys;
    const std::wstring query = L"*[System[" + sys + L"]]";
    EvtHandle q;
    q.h = EvtQuery(nullptr, wide(log).c_str(), query.c_str(), EvtQueryChannelPath | EvtQueryReverseDirection);
    if (!q.h) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) throw NeedsAdmin("Attempted to perform an unauthorized operation.");
        return Json::array();   // (no such log)
    }
    Json out = Json::array();
    EVT_HANDLE batch[64];
    while (static_cast<int>(out.size()) < max_events) {
        DWORD got = 0;
        if (!EvtNext(q.h, 64, batch, INFINITE, 0, &got)) {
            if (GetLastError() == ERROR_ACCESS_DENIED) throw NeedsAdmin("Attempted to perform an unauthorized operation.");
            break;
        }
        for (DWORD i = 0; i < got; ++i) {
            if (static_cast<int>(out.size()) < max_events) {
                Json e = parse_event_xml(render_xml(batch[i]));
                if (!e.is_null()) {
                    if (with_message) {
                        std::wstring m = format_message(batch[i], wide(s_(e, "p")));
                        if (m.size() > 600) m = m.substr(0, 600);
                        e["m"] = m.empty() ? Json(nullptr) : Json(utf8(m));
                    }
                    out.push_back(std::move(e));
                }
            }
            EvtClose(batch[i]);
        }
    }
    return out;
}

}  // namespace

Json parse_event_xml(const std::wstring& xml) {
    auto ev = parse_xml(xml);
    if (!ev) return nullptr;
    const XNode* sys = ev->child(L"System");
    if (!sys) return nullptr;
    Json e = {{"id", 0}, {"p", ""}, {"t", nullptr}, {"d", Json::object()}, {"v", Json::array()}, {"m", nullptr}};
    if (auto id = sys->child(L"EventID")) e["id"] = std::stoi(id->inner().empty() ? L"0" : id->inner());
    if (auto p = sys->child(L"Provider"); p && p->attrs.count(L"Name")) e["p"] = utf8(p->attrs.at(L"Name"));
    if (auto t = sys->child(L"TimeCreated"); t && t->attrs.count(L"SystemTime")) e["t"] = utf8(t->attrs.at(L"SystemTime"));
    std::vector<const XNode*> nodes;
    if (auto ed = ev->child(L"EventData"))
        for (auto& k : ed->kids) nodes.push_back(&k);
    if (auto ud = ev->child(L"UserData"))
        for (auto& c : ud->kids)
            for (auto& k : c.kids) nodes.push_back(&k);
    for (const XNode* n : nodes) {
        const std::string t = utf8(n->inner());
        if (n->attrs.count(L"Name"))
            e["d"][utf8(n->attrs.at(L"Name"))] = t;
        else if (n->name != L"Data" && n->name != L"Binary")
            e["d"][utf8(n->name)] = t;
        e["v"].push_back(t);
    }
    return e;
}

void set_event_source(EventSource f) {
    std::lock_guard g(g_mu);
    g_source = std::move(f);
}

Json read_events(const std::string& log, int days, const std::vector<int>& ids, const std::string& provider, int max_events, bool with_message) {
    EventSource src;
    {
        std::lock_guard g(g_mu);
        src = g_source;
    }
    Json raw = src ? src(log, days, ids, provider, max_events, with_message) : real_events(log, days, ids, provider, max_events, with_message);
    Json out = Json::array();
    for (auto& e : raw) {
        if (!e.is_object()) continue;
        Json x = e;
        auto w = x["t"].is_string() ? parse_iso(x["t"].get<std::string>()) : std::nullopt;
        x["when"] = w ? Json(*w) : Json(nullptr);
        if (!x.contains("d") || !x["d"].is_object()) x["d"] = Json::object();
        if (!x.contains("v") || !x["v"].is_array()) x["v"] = Json::array();
        out.push_back(std::move(x));
    }
    return out;
}

long long parse_int(const std::string& raw, long long fallback) {
    std::string s = raw;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
    try {
        size_t used = 0;
        long long v;
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
            v = static_cast<long long>(std::stoull(s.substr(2), &used, 16)), used += 2;
        else
            v = std::stoll(s, &used, 10);
        return used == s.size() ? v : fallback;
    } catch (...) {
        return fallback;
    }
}

// ---------------------------------------------------------------- Crash Detective
std::pair<std::string, std::string> bugcheck_text(long long code) {
    static const std::map<long long, std::pair<const char*, const char*>> table = {
        {0x0A, {"IRQL_NOT_LESS_OR_EQUAL", "A driver touched memory it shouldn't have."}},
        {0x1A, {"MEMORY_MANAGEMENT", "Windows found memory in a broken state. Often faulty RAM or an unstable memory overclock (XMP/EXPO)."}},
        {0x1E, {"KMODE_EXCEPTION_NOT_HANDLED", "A driver hit an error it couldn't handle."}},
        {0x3B, {"SYSTEM_SERVICE_EXCEPTION", "A driver or system service crashed. Graphics and antivirus drivers are common causes."}},
        {0x50, {"PAGE_FAULT_IN_NONPAGED_AREA", "Something read memory that wasn't there. A driver bug or faulty RAM."}},
        {0x7E, {"SYSTEM_THREAD_EXCEPTION_NOT_HANDLED", "A system thread crashed, usually inside a driver."}},
        {0x7F, {"UNEXPECTED_KERNEL_MODE_TRAP", "The CPU raised an error Windows couldn't recover from. Often hardware or overclocking."}},
        {0x9F, {"DRIVER_POWER_STATE_FAILURE", "A driver didn't answer while the PC went to sleep or woke up."}},
        {0xC2, {"BAD_POOL_CALLER", "A driver misused Windows' memory pool."}},
        {0xD1, {"DRIVER_IRQL_NOT_LESS_OR_EQUAL", "A driver touched memory it shouldn't have. Network, storage and graphics drivers are common causes."}},
        {0xEF, {"CRITICAL_PROCESS_DIED", "A process Windows can't live without stopped. Can be disk errors or damaged system files."}},
        {0x101, {"CLOCK_WATCHDOG_TIMEOUT", "A CPU core stopped responding. Very often an unstable CPU, overclock or BIOS."}},
        {0x113, {"VIDEO_DXGKRNL_FATAL_ERROR", "The graphics system failed. Usually the graphics driver."}},
        {0x116, {"VIDEO_TDR_FAILURE", "The graphics card stopped responding and couldn't be reset. Usually the graphics driver, sometimes heat or power."}},
        {0x117, {"VIDEO_TDR_TIMEOUT_DETECTED", "The graphics card stopped responding for a moment."}},
        {0x119, {"VIDEO_SCHEDULER_INTERNAL_ERROR", "The graphics scheduler failed. Usually the graphics driver."}},
        {0x124, {"WHEA_UNCORRECTABLE_ERROR", "The hardware itself reported a fatal error: CPU, memory or motherboard. Check overclocks, BIOS and temperatures."}},
        {0x133, {"DPC_WATCHDOG_VIOLATION", "A driver took too long. Storage (SSD) and network drivers are common causes."}},
        {0x139, {"KERNEL_SECURITY_CHECK_FAILURE", "Windows found damaged data in the kernel. A driver bug or faulty RAM."}},
        {0x13A, {"KERNEL_MODE_HEAP_CORRUPTION", "A driver damaged kernel memory."}},
        {0x154, {"UNEXPECTED_STORE_EXCEPTION", "Windows' memory store failed. Often the system drive."}},
        {0xFC, {"ATTEMPTED_EXECUTE_OF_NOEXECUTE_MEMORY", "Code ran from memory that holds only data. A driver bug, faulty RAM or an unstable CPU."}},
        {0x1D8, {"ATTEMPTED_SWITCH_FROM_DPC", "A driver did something not allowed at that moment."}},
    };
    auto it = table.find(code);
    if (it == table.end()) return {std::format("Stop code 0x{:X}", code), "Windows stopped to protect itself. Check for driver and BIOS updates."};
    return {it->second.first, it->second.second};
}

namespace {

std::string bsod_advice(long long code) {
    if (code == 0x116 || code == 0x117 || code == 0x113 || code == 0x119)
        return "Update or reinstall the graphics driver (Drivers page). If it continues, check GPU temperatures and power.";
    if (code == 0x124 || code == 0x101 || code == 0x7F)
        return "Remove CPU and memory overclocks (including XMP/EXPO), update the BIOS, and check temperatures.";
    if (code == 0x1A || code == 0x50 || code == 0x139 || code == 0x13A)
        return "Run Windows Memory Diagnostic, and turn off memory overclocks (XMP/EXPO) to test.";
    if (code == 0x133 || code == 0x154 || code == 0xEF)
        return "Update the storage (SSD/chipset) driver and the SSD's firmware, and check the drive's health.";
    return "Check the Drivers page for updates, especially graphics, network and chipset drivers.";
}

bool starts_any(const std::string& m, std::initializer_list<const char*> ps) {
    for (auto p : ps)
        if (m.rfind(p, 0) == 0) return true;
    return false;
}

std::string app_why(const std::string& app, const std::string& mod, const std::string&, bool hang) {
    if (hang) return "The program stopped responding and Windows closed it.";
    const std::string m = lower(mod);
    if (m == "ntdll.dll" || m == "kernelbase.dll" || m == "ucrtbase.dll" || m == "msvcrt.dll" || m.rfind("vcruntime", 0) == 0)
        return "It crashed inside a Windows library (" + mod + "), which usually means a bug in the program itself.";
    if (starts_any(m, {"nvwgf", "nvoglv", "atio", "amdxx", "igd", "d3d", "dxgi"})) return "It crashed inside the graphics driver (" + mod + ").";
    if (!mod.empty() && lower(mod) != lower(app)) return "It crashed inside " + mod + ".";
    return "It crashed in its own code.";
}

std::string app_advice(const std::string& mod, bool hang, const std::string& path) {
    const std::string m = lower(mod);
    const std::string win = lower(utf8(fs::env_or(L"SystemRoot", L"C:\\Windows")));
    const std::string p = lower(path);
    if (!path.empty() && (p.rfind(win, 0) == 0 || p.find("\\windowsapps\\microsoft.") != std::string::npos || p.find("windows defender") != std::string::npos))
        return "It's part of Windows. Keep Windows Update current; Windows restarts it on its own.";
    if (starts_any(m, {"nvwgf", "nvoglv", "atio", "amdxx", "igd"})) return "Update the graphics driver on the Drivers page.";
    if (m.rfind("vcruntime", 0) == 0 || m.rfind("msvcp", 0) == 0) return "Update the Visual C++ runtimes on the Updates page, then the program.";
    if (hang) return "Update the program. If it hangs often, check free memory and disk space.";
    return "Update the program on the Updates page, or reinstall it.";
}

std::optional<long long> apic_of(const Json& e) {
    for (auto& [k, v] : e["d"].items())
        if (lower(k).find("apic") != std::string::npos) {
            long long x = parse_int(v.is_string() ? v.get<std::string>() : "", LLONG_MIN);
            return x == LLONG_MIN ? std::nullopt : std::optional<long long>(x);
        }
    static const std::regex re(R"(APIC ID:\s*(\d+))");
    std::smatch m;
    const std::string msg = s_(e, "m");
    if (std::regex_search(msg, m, re)) return std::stoll(m[1].str());
    return std::nullopt;
}

std::string whea_component(const Json& e) {
    static const std::regex re(R"(Component:\s*([^\r\n]+))");
    std::smatch m;
    const std::string msg = s_(e, "m");
    if (std::regex_search(msg, m, re)) {
        std::string c = m[1].str();
        while (!c.empty() && std::isspace(static_cast<unsigned char>(c.back()))) c.pop_back();
        while (!c.empty() && std::isspace(static_cast<unsigned char>(c.front()))) c.erase(0, 1);
        return c;
    }
    const std::string src = get_d(e, "ErrorSource");
    if (src == "1" || src == "2") return "Processor";
    if (src == "3" || src == "4") return "PCI Express";
    return "Hardware";
}

Json jwhen(double w) { return w ? Json(w) : Json(nullptr); }

}  // namespace

Json scan_crashes(int days, const Log& log, double now) {
    auto note = [&](const std::string& s) {
        if (log) log(s);
    };
    if (!now) now = now_s();
    std::vector<Json> found;
    note("Reading blue screens and unexpected restarts");
    Json sys_ev = read_events("System", days, {41, 1001, 6008});
    note("Reading hardware errors");
    Json whea = read_events("System", days, {}, "Microsoft-Windows-WHEA-Logger", 400, true);
    note("Reading app crashes");
    Json app_ev = read_events("Application", days, {1000, 1002}, "", 600);

    // blue screens: BugCheck 1001 (from WER) carries the stop code and dump; Kernel-Power 41 also has it
    std::vector<std::optional<double>> seen_bsod;
    static const std::regex hex_re("0x[0-9a-fA-F]+");
    for (auto& e : sys_ev) {
        const int id = e["id"].get<int>();
        const std::string p = s_(e, "p");
        const bool bugcheck = (id == 1001 && (p + " " + get_v(e, 0)).find("BugCheck") != std::string::npos) ||
                              (id == 1001 && p.find("SystemErrorReporting") != std::string::npos);
        if (!bugcheck) continue;
        std::string first = get_d(e, "param1");
        if (first.empty()) first = get_v(e, 0);
        std::smatch m;
        const long long code = std::regex_search(first, m, hex_re) ? parse_int(m[0].str(), 0) : 0;
        std::string dump = get_d(e, "param2");
        if (dump.empty()) dump = v_len(e) > 1 ? get_v(e, 1) : "";
        auto [name, why] = bugcheck_text(code);
        const double w = has_when(e) ? when_of(e) : 0;
        seen_bsod.push_back(w ? std::optional<double>(std::floor(w / 60) * 60) : std::nullopt);
        found.push_back({{"kind", "bsod"}, {"severity", "high"}, {"code", code}, {"dump", dump}, {"title", "Blue screen: " + name},
                         {"why", why}, {"when", jwhen(w)}, {"advice", bsod_advice(code)}, {"count", 1}, {"key", std::format("bsod:{:X}", code)}});
    }
    for (auto& e : sys_ev) {
        if (e["id"].get<int>() != 41) continue;
        const long long code = parse_int(get_d(e, "BugcheckCode"), 0);
        const double w = has_when(e) ? when_of(e) : 0;
        bool close_by = false;
        for (auto& k : seen_bsod)
            if (k && w && std::fabs(w - *k) < 600) close_by = true;
        if (code && close_by) continue;   // the same blue screen, already listed
        if (code) {
            auto [name, why] = bugcheck_text(code);
            found.push_back({{"kind", "bsod"}, {"severity", "high"}, {"code", code}, {"dump", ""}, {"title", "Blue screen: " + name},
                             {"why", why}, {"when", jwhen(w)}, {"advice", bsod_advice(code)}, {"count", 1}, {"key", std::format("bsod:{:X}", code)}});
        } else {
            const bool button = parse_int(get_d(e, "PowerButtonTimestamp"), 0) != 0;
            found.push_back({{"kind", "restart"},
                             {"severity", "medium"},
                             {"title", "Unexpected restart"},
                             {"why", button ? "The power button was held down to turn the PC off."
                                            : "The PC turned off or restarted without shutting down: a freeze, a power cut, or a hardware fault "
                                              "that left no blue screen."},
                             {"advice", button ? "If the PC had frozen first, look at the other entries around this time."
                                               : "If this keeps happening, check temperatures, the power supply and any CPU or memory overclock."},
                             {"when", jwhen(w)},
                             {"count", 1},
                             {"key", "restart"}});
        }
    }

    // hardware errors, grouped by component and CPU (in the order first seen)
    struct G {
        std::string comp;
        std::optional<long long> apic;
        bool fatal;
        long long n = 0;
        double last = 0, first = 0;
    };
    std::vector<G> groups;
    for (auto& e : whea) {
        const int id = e["id"].get<int>();
        const bool fatal = id == 1 || id == 18 || id == 20 || id == 46;
        const std::string comp = whea_component(e);
        const auto apic = apic_of(e);
        auto it = std::find_if(groups.begin(), groups.end(), [&](const G& g) { return g.comp == comp && g.apic == apic && g.fatal == fatal; });
        if (it == groups.end()) {
            groups.push_back({comp, apic, fatal});
            it = groups.end() - 1;
        }
        ++it->n;
        if (has_when(e)) {
            const double w = when_of(e);
            if (!it->last || w > it->last) it->last = w;
            if (!it->first || w < it->first) it->first = w;
        }
    }
    for (auto& g : groups) {
        std::string where = g.comp;
        if (g.apic && lower(g.comp).find("proc") != std::string::npos) where = "CPU core (APIC ID " + std::to_string(*g.apic) + ")";
        const bool cpu = lower(g.comp).find("proc") != std::string::npos || where.find("CPU") != std::string::npos;
        std::string key = "whea:" + g.comp + ":" + (g.apic ? std::to_string(*g.apic) : "None") + ":" + (g.fatal ? "True" : "False");
        found.push_back(
            {{"kind", "whea"},
             {"severity", g.fatal || g.n >= 5 ? "high" : "medium"},
             {"title", where + " reported " + (g.fatal ? "a fatal" : "corrected") + " hardware error" + (g.n > 1 && !g.fatal ? "s" : "")},
             {"why", !g.fatal ? "The hardware caught its own mistake and fixed it this time. Repeated errors from one core usually mean it's unstable."
                              : "The hardware hit an error it couldn't fix, which stops Windows."},
             {"advice", cpu ? "Remove any CPU or memory overclock, update the BIOS, and check temperatures. If one core keeps reporting errors, the "
                              "CPU may need replacing under warranty."
                            : "Update the BIOS and the driver for this device, and reseat it if you can."},
             {"when", jwhen(g.last)},
             {"first", jwhen(g.first)},
             {"count", g.n},
             {"apic", g.apic ? Json(*g.apic) : Json(nullptr)},
             {"key", key}});
    }

    // app crashes and hangs, grouped by program (and the module that failed)
    struct A {
        std::string app, low;
        int id;
        bool hang;
        long long n = 0;
        std::vector<std::pair<std::string, int>> mods, exc;
        double last = 0;
        std::string path;
    };
    std::vector<A> apps;
    auto bump = [](std::vector<std::pair<std::string, int>>& v, const std::string& k) {
        for (auto& p : v)
            if (p.first == k) {
                ++p.second;
                return;
            }
        v.emplace_back(k, 1);
    };
    for (auto& e : app_ev) {
        const std::string p = s_(e, "p");
        if (p != "Application Error" && p != "Application Hang") continue;
        const int id = e["id"].get<int>();
        std::string app = get_d(e, "AppName");
        if (app.empty()) app = get_d(e, "Application");
        if (app.empty()) app = get_v(e, 0);
        if (app.empty()) continue;
        std::string mod = get_d(e, "ModuleName");
        if (mod.empty()) mod = id == 1000 && v_len(e) > 3 ? get_v(e, 3) : "";
        std::string ex = get_d(e, "ExceptionCode");
        if (ex.empty()) ex = id == 1000 && v_len(e) > 6 ? get_v(e, 6) : "";
        const std::string low = utf8(fs::py_lower(wide(app)));
        auto it = std::find_if(apps.begin(), apps.end(), [&](const A& a) { return a.low == low && a.id == id; });
        if (it == apps.end()) {
            std::string path = get_d(e, "AppPath");
            if (path.empty()) path = v_len(e) > 10 ? get_v(e, 10) : "";
            apps.push_back({app, low, id, id == 1002, 0, {}, {}, 0, path});
            it = apps.end() - 1;
        }
        ++it->n;
        if (!mod.empty()) bump(it->mods, mod);
        if (!ex.empty()) bump(it->exc, ex);
        if (has_when(e) && (!it->last || when_of(e) > it->last)) it->last = when_of(e);
    }
    auto top = [](const std::vector<std::pair<std::string, int>>& v) {
        const std::pair<std::string, int>* best = nullptr;
        for (auto& p : v)
            if (!best || p.second > best->second) best = &p;
        return best ? best->first : std::string();
    };
    for (auto& a : apps) {
        const std::string mod = top(a.mods), exc = top(a.exc);
        found.push_back({{"kind", a.hang ? "hang" : "app"},
                         {"severity", a.n >= 5 ? "medium" : "low"},
                         {"title", a.app + (a.hang ? " stopped responding" : " crashed")},
                         {"why", app_why(a.app, mod, exc, a.hang)},
                         {"advice", app_advice(mod, a.hang, a.path)},
                         {"module", mod},
                         {"exception", exc},
                         {"path", a.path},
                         {"when", jwhen(a.last)},
                         {"count", a.n},
                         {"key", "app:" + a.low + ":" + (a.hang ? "True" : "False")}});
    }
    std::stable_sort(found.begin(), found.end(), [](const Json& x, const Json& y) { return when_of(x) > when_of(y); });
    // each event on its local day (the stability timeline)
    Json daily = Json::object();
    auto count_day = [&](const Json& e, const char* what) {
        if (!has_when(e)) return;
        const std::time_t tt = static_cast<std::time_t>(when_of(e));
        std::tm lt{};
        localtime_s(&lt, &tt);
        const std::string day = std::format("{:04}-{:02}-{:02}", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
        if (!daily.contains(day)) daily[day] = {{"bsod", 0}, {"restart", 0}, {"whea", 0}, {"app", 0}, {"hang", 0}};
        daily[day][what] = daily[day][what].get<int>() + 1;
    };
    for (auto& e : sys_ev) {
        const int id = e["id"].get<int>();
        if (id == 1001) count_day(e, "bsod");
        else if (id == 41 && !parse_int(get_d(e, "BugcheckCode"), 0)) count_day(e, "restart");
    }
    for (auto& e : whea) count_day(e, "whea");
    for (auto& e : app_ev) {
        const std::string p = s_(e, "p");
        if (p == "Application Error") count_day(e, "app");
        if (p == "Application Hang") count_day(e, "hang");
    }
    Json list = Json::array();
    for (auto& f : found) list.push_back(std::move(f));
    Json pat = instability(list, 30, now);
    if (!pat.is_null()) list.insert(list.begin(), pat);
    return {{"found", list}, {"summary", crash_summary(list, days, now)}, {"daily", daily}};
}

Json instability(const Json& found, int days, double now) {
    if (!now) now = now_s();
    std::vector<const Json*> recent;
    for (auto& f : found)
        if (has_when(f) && days_between(now, when_of(f)) < days) recent.push_back(&f);
    std::set<std::string> apps;
    std::set<long long> codes;
    long long bsods = 0, whea = 0, restarts = 0;
    for (auto* f : recent) {
        const std::string k = s_(*f, "kind");
        const long long c = (*f)["count"].get<long long>();
        if (k == "app") {
            std::string t = s_(*f, "title");
            auto at = t.rfind(" crashed");
            apps.insert(utf8(fs::py_lower(wide(at == std::string::npos ? t : t.substr(0, at)))));
        }
        if (k == "bsod") {
            codes.insert(f->contains("code") && (*f)["code"].is_number() ? (*f)["code"].get<long long>() : LLONG_MIN);
            bsods += c;
        }
        if (k == "whea") whea += c;
        if (k == "restart") restarts += c;
    }
    if (!(whea || (apps.size() >= 4 && (codes.size() >= 2 || bsods + restarts >= 3)))) return nullptr;
    std::vector<std::string> bits;
    if (apps.size() >= 2) bits.push_back(std::to_string(apps.size()) + " different programs");
    if (bsods)
        bits.push_back("Windows itself (" + std::to_string(bsods) + " blue screen" + (bsods != 1 ? "s" : "") +
                       (codes.size() > 1 ? " with " + std::to_string(codes.size()) + " different stop codes" : "") + ")");
    if (whea) bits.push_back("the hardware (" + std::to_string(whea) + " error report" + (whea != 1 ? "s" : "") + ")");
    std::string who = "Your PC";
    if (!bits.empty()) {
        who.clear();
        for (size_t i = 0; i + 1 < bits.size(); ++i) who += (i ? ", " : "") + bits[i];
        who += (bits.size() > 1 ? " and " : "") + bits.back();
    }
    double last = 0;
    for (auto* f : recent) last = std::max(last, when_of(*f));
    return {{"kind", "pattern"},
            {"severity", "high"},
            {"title", "Your PC looks unstable, not just one program"},
            {"why", "In the last " + std::to_string(days) + " days " + who +
                        " crashed in unrelated places. When crashes are spread like this, the cause is usually the hardware or its settings, "
                        "not any one program."},
            {"advice", "Turn off CPU and memory overclocks (including XMP/EXPO), update the BIOS, check temperatures, and run Windows Memory "
                       "Diagnostic. If it continues, a CPU core or memory stick may be faulty."},
            {"when", last},
            {"count", recent.size()},
            {"key", "pattern"}};
}

Json crash_summary(const Json& found, int days, double now) {
    if (!now) now = now_s();
    std::vector<const Json*> recent;
    bool pattern = false;
    for (auto& f : found) {
        pattern = pattern || s_(f, "kind") == "pattern";
        if (has_when(f) && days_between(now, when_of(f)) < 30 && s_(f, "kind") != "pattern") recent.push_back(&f);
    }
    long long bsod = 0, restarts = 0, whea = 0, apps = 0;
    for (auto* f : recent) {
        const std::string k = s_(*f, "kind");
        const long long c = (*f)["count"].get<long long>();
        if (k == "bsod") bsod += c;
        if (k == "restart") restarts += c;
        if (k == "whea") whea += c;
        if (k == "app" || k == "hang") apps += c;
    }
    const long long score = std::max(0LL, 100 - std::min(45LL, bsod * 15) - std::min(25LL, restarts * 6) - std::min(25LL, whea * 3) - std::min(15LL, apps));
    std::string verdict;
    if (pattern) {
        verdict = "Your PC looks unstable, not just one program";
    } else if (bsod || restarts || whea) {
        const Json* best = nullptr;
        auto rank = [](const Json& f) {
            const std::string k = s_(f, "kind");
            return std::make_pair(k == "whea" ? 3 : k == "bsod" ? 2 : 1, f["count"].get<long long>());
        };
        for (auto* f : recent) {
            const std::string k = s_(*f, "kind");
            if (k != "bsod" && k != "restart" && k != "whea") continue;
            if (!best || rank(*f) > rank(*best)) best = f;
        }
        verdict = best ? s_(*best, "title") : "";
    } else if (apps) {
        verdict = "Windows is stable; a few programs crashed";
    } else {
        verdict = "No crashes in the last 30 days";
    }
    return {{"score", score}, {"bsod", bsod}, {"restarts", restarts}, {"whea", whea}, {"apps", apps}, {"verdict", verdict}, {"days", days}};
}

// ---------------------------------------------------------------- stability timeline
Json stability_index() {
    Json out = Json::object();
    try {
        win::com_thread();
        auto loc = winrt::create_instance<IWbemLocator>(CLSID_WbemLocator);
        com_ptr<IWbemServices> svc;
        BSTR ns = SysAllocString(L"ROOT\\CIMV2");
        HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.put());
        SysFreeString(ns);
        if (FAILED(hr)) return out;
        CoSetProxyBlanket(svc.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
        BSTR lang = SysAllocString(L"WQL"), q = SysAllocString(L"SELECT TimeGenerated, SystemStabilityIndex FROM Win32_ReliabilityStabilityMetrics");
        com_ptr<IEnumWbemClassObject> en;
        hr = svc->ExecQuery(lang, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, en.put());
        SysFreeString(lang);
        SysFreeString(q);
        if (FAILED(hr)) return out;
        std::map<std::string, std::pair<std::string, double>> latest;   // day -> (time, index)
        for (;;) {
            com_ptr<IWbemClassObject> o;
            ULONG n = 0;
            if (en->Next(WBEM_INFINITE, 1, o.put(), &n) != WBEM_S_NO_ERROR || !n) break;
            VARIANT t, x;
            VariantInit(&t);
            VariantInit(&x);
            if (SUCCEEDED(o->Get(L"TimeGenerated", 0, &t, nullptr, nullptr)) && t.vt == VT_BSTR &&
                SUCCEEDED(o->Get(L"SystemStabilityIndex", 0, &x, nullptr, nullptr))) {
                VARIANT d;
                VariantInit(&d);
                const std::string when = utf8(std::wstring(t.bstrVal, SysStringLen(t.bstrVal)));   // "20261216150000.000000-300" (local)
                if (when.size() >= 14 && SUCCEEDED(VariantChangeType(&d, &x, 0, VT_R8))) {
                    const std::string day = when.substr(0, 4) + "-" + when.substr(4, 2) + "-" + when.substr(6, 2);
                    auto& cur = latest[day];
                    if (cur.first.empty() || when.substr(0, 14) > cur.first) cur = {when.substr(0, 14), d.dblVal};
                }
            }
            VariantClear(&t);
            VariantClear(&x);
        }
        for (auto& [day, v] : latest) out[day] = std::round(v.second * 100) / 100;
    } catch (...) {
    }
    return out;
}

Json timeline(const Json& daily, const Json& index, int days, double now) {
    if (!now) now = now_s();
    Json out = Json::array();
    for (int back = days - 1; back >= 0; --back) {
        const std::time_t tt = static_cast<std::time_t>(now - back * 86400.0);
        std::tm lt{};
        localtime_s(&lt, &tt);
        const std::string day = std::format("{:04}-{:02}-{:02}", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
        Json d = {{"date", day}, {"index", index.is_object() && index.contains(day) ? index[day] : Json(nullptr)},
                  {"bsod", 0}, {"restart", 0}, {"whea", 0}, {"app", 0}, {"hang", 0}};
        if (daily.is_object() && daily.contains(day))
            for (auto& [k, v] : daily[day].items()) d[k] = v;
        out.push_back(std::move(d));
    }
    return out;
}

// ---------------------------------------------------------------- Boot Story
Json scan_boot(int boots, const Log& log) {
    static const std::map<int, const char*> kinds = {{101, "app"},  {102, "driver"},       {103, "service"}, {104, "cache"},  {105, "core"},
                                                     {106, "optimization"}, {107, "app"}, {108, "device"}, {109, "device"}, {110, "core"}};
    if (log) log("Reading Windows' boot timings");
    std::vector<int> ids = {100};
    for (auto& [k, v] : kinds) ids.push_back(k);
    Json ev = read_events("Microsoft-Windows-Diagnostics-Performance/Operational", 120, ids, "", 900);
    if (ev.empty() && !win::is_admin()) throw NeedsAdmin("Windows only lets administrators read its boot timings");
    std::vector<const Json*> starts;
    for (auto& e : ev)
        if (e["id"].get<int>() == 100 && has_when(e)) starts.push_back(&e);
    std::stable_sort(starts.begin(), starts.end(), [](const Json* a, const Json* b) { return when_of(*a) > when_of(*b); });
    Json out = Json::array();
    for (size_t i = 0; i < starts.size() && static_cast<int>(i) < boots; ++i) {
        const Json& e = *starts[i];
        const double total = static_cast<double>(parse_int(get_d(e, "BootTime"), 0)) / 1000.0;
        const double main = static_cast<double>(parse_int(get_d(e, "MainPathBootTime"), 0)) / 1000.0;
        const double post = static_cast<double>(parse_int(get_d(e, "BootPostBootTime"), 0)) / 1000.0;
        if (total <= 0) continue;
        const std::string deg = get_d(e, "IsDegradation");
        out.push_back({{"when", when_of(e)}, {"total_s", total}, {"main_s", main}, {"post_s", post},
                       {"degraded", parse_int(deg, 0) == 1 || lower(deg.empty() ? "None" : deg) == "true"}});
    }
    if (log) log("Finding what slowed them");
    struct D {
        std::string name, low, kind, file;
        long long boots = 0;
        double sum = 0, max = 0, last = 0;
    };
    std::vector<D> deg;
    for (auto& e : ev) {
        const int id = e["id"].get<int>();
        if (!kinds.count(id) || !has_when(e)) continue;
        std::string name = get_d(e, "FriendlyName");
        if (name.empty()) name = get_d(e, "Name");
        if (name.empty()) continue;
        const double extra = static_cast<double>(parse_int(get_d(e, "DegradationTime"), 0)) / 1000.0;
        const double total = static_cast<double>(parse_int(get_d(e, "TotalTime"), 0)) / 1000.0;
        const std::string low = utf8(fs::py_lower(wide(name)));
        auto it = std::find_if(deg.begin(), deg.end(), [&](const D& d) { return d.low == low; });
        if (it == deg.end()) {
            deg.push_back({name, low, kinds.at(id), get_d(e, "Name")});
            it = deg.end() - 1;
        }
        ++it->boots;
        const double x = extra ? extra : total;
        it->sum += x;
        it->max = std::max(it->max, x);
        if (!it->last || when_of(e) > it->last) it->last = when_of(e);
    }
    std::vector<Json> slow;
    for (auto& g : deg)
        slow.push_back({{"name", g.name}, {"kind", g.kind}, {"boots", g.boots}, {"avg_s", g.sum / static_cast<double>(g.boots)}, {"max_s", g.max},
                        {"file", g.file}, {"last", jwhen(g.last)}});
    std::stable_sort(slow.begin(), slow.end(), [](const Json& a, const Json& b) {
        auto w = [](const Json& g) { return g["avg_s"].get<double>() * static_cast<double>(std::min<long long>(g["boots"].get<long long>(), 5)); };
        return w(a) > w(b);
    });
    Json sl = Json::array();
    for (auto& s : slow) sl.push_back(std::move(s));
    return {{"boots", out}, {"slow", sl}};
}

Json boot_summary(const Json& boots) {
    if (boots.empty()) return {{"last", nullptr}, {"avg", nullptr}, {"best", nullptr}, {"trend", 0.0}};
    auto t = [&](size_t i) { return boots[i]["total_s"].get<double>(); };
    double sum = 0, best = t(0);
    for (size_t i = 0; i < boots.size(); ++i) {
        sum += t(i);
        best = std::min(best, t(i));
    }
    const size_t n = boots.size();
    double newer = 0, older = 0;
    const size_t nn = std::max<size_t>(1, n / 2);
    for (size_t i = 0; i < nn; ++i) newer += t(i);
    for (size_t i = n / 2; i < n; ++i) older += t(i);
    const double trend = n - n / 2 ? newer / static_cast<double>(nn) - older / static_cast<double>(n - n / 2) : 0.0;
    return {{"last", t(0)}, {"avg", sum / static_cast<double>(n)}, {"best", best}, {"trend", trend}};
}

// ---------------------------------------------------------------- Privacy Radar
std::string privacy_settings_uri(const std::string& cap) {
    if (cap == "webcam") return "ms-settings:privacy-webcam";
    if (cap == "microphone") return "ms-settings:privacy-microphone";
    if (cap == "location") return "ms-settings:privacy-location";
    if (cap == "graphicsCaptureProgrammatic") return "ms-settings:privacy-graphicscaptureprogrammatic";
    return "ms-settings:privacy";
}

std::string file_description(const std::wstring& path) {
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!size) return "";
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return "";
    std::vector<std::pair<WORD, WORD>> langs;
    void* p = nullptr;
    UINT n = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", &p, &n) && n >= 4) {
        auto* arr = static_cast<WORD*>(p);
        langs.emplace_back(arr[0], arr[1]);
    }
    langs.emplace_back(static_cast<WORD>(0x0409), static_cast<WORD>(0x04B0));
    static const std::wregex junk(LR"([\w.-]*(shipping|launcher|client)[\w.-]*)", std::regex::icase);
    for (auto [lang, cp] : langs)
        for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
            wchar_t q[128];
            swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\%s", lang, cp, field);
            if (VerQueryValueW(buf.data(), q, &p, &n) && n > 1) {
                std::wstring t(static_cast<wchar_t*>(p), n - 1);
                while (!t.empty() && std::iswspace(t.back())) t.pop_back();
                while (!t.empty() && std::iswspace(t.front())) t.erase(0, 1);
                if (!t.empty() && !std::regex_match(t, junk)) return utf8(t);
            }
        }
    return "";
}

std::string exe_pretty(const std::wstring& name, const std::wstring& path) {
    if (!path.empty() && fs::isfile(path)) {
        const std::string d = file_description(path);
        if (!d.empty() && fs::wide(d).size() <= 48) return d;
    }
    std::wstring base = fs::splitext(name).first;
    static const std::wregex suffix(LR"((Client)?-Win64-Shipping$|-Win64$|_retail_?$)", std::regex::icase);
    std::wstring cut = std::regex_replace(base, suffix, L"");
    if (!cut.empty()) base = cut;
    static const std::map<std::string, const char*> known = {
        {"chrome", "Google Chrome"}, {"msedge", "Microsoft Edge"}, {"firefox", "Firefox"}, {"discord", "Discord"}, {"zoom", "Zoom"},
        {"teams", "Microsoft Teams"}, {"ms-teams", "Microsoft Teams"}, {"slack", "Slack"}, {"obs64", "OBS Studio"}, {"steam", "Steam"},
        {"steamwebhelper", "Steam"}, {"brave", "Brave"}, {"opera", "Opera"}, {"whatsapp", "WhatsApp"}, {"telegram", "Telegram"},
        {"spotify", "Spotify"}, {"explorer", "File Explorer"}, {"claude", "Claude"}, {"nvcontainer", "NVIDIA"}, {"skype", "Skype"}};
    auto it = known.find(utf8(fs::py_lower(base)));
    if (it != known.end()) return it->second;
    if (base.empty()) return "";
    std::wstring first = base.substr(0, 1);
    first = std::wstring(1, static_cast<wchar_t>(std::towupper(first[0])));   // str.upper of one character (ASCII and common letters)
    return utf8(first + base.substr(1));
}

std::string packaged_label(const std::string& key) {
    static const std::map<std::string, const char*> known = {
        {"WindowsCamera", "Camera"}, {"WindowsSoundRecorder", "Sound Recorder"}, {"SkypeApp", "Skype"}, {"MicrosoftTeams", "Microsoft Teams"},
        {"MSTeams", "Microsoft Teams"}, {"ZuneVideo", "Films & TV"}, {"WindowsMaps", "Maps"}, {"Windows.Photos", "Photos"},
        {"ScreenSketch", "Snipping Tool"}, {"BingWeather", "Weather"}, {"Win32WebViewHost", "Web view host"}, {"OutlookForWindows", "Outlook"},
        {"immersivecontrolpanel", "Windows Settings"}, {"CBS", "Windows"}, {"XboxGamingOverlay", "Xbox Game Bar"}, {"Client.CBS", "Windows"},
        {"Windows.Client.CBS", "Windows"}, {"LockApp", "Lock screen"}};
    const std::string base = key.substr(0, key.find('_'));
    const auto dot = base.rfind('.');
    const std::string pretty = dot == std::string::npos ? base : base.substr(dot + 1);
    if (auto it = known.find(pretty); it != known.end()) return it->second;
    const auto first_dot = base.find('.');
    const std::string rest = first_dot == std::string::npos ? base : base.substr(first_dot + 1);
    if (auto it = known.find(rest); it != known.end()) return it->second;
    std::string out;   // re.sub(r"(?<=[a-z])(?=[A-Z])", " ", pretty)
    for (size_t i = 0; i < pretty.size(); ++i) {
        if (i && std::islower(static_cast<unsigned char>(pretty[i - 1])) && std::isupper(static_cast<unsigned char>(pretty[i]))) out += ' ';
        out += pretty[i];
    }
    return out;
}

namespace {

std::optional<double> filetime_s(const std::optional<win::RegValue>& v) {
    if (!v) return std::nullopt;
    long long x = 0;
    if ((v->type == REG_QWORD && v->data.size() >= 8)) std::memcpy(&x, v->data.data(), 8);
    else if (v->type == REG_DWORD && v->data.size() >= 4) {
        std::uint32_t d;
        std::memcpy(&d, v->data.data(), 4);
        x = d;
    } else if (v->type == REG_SZ || v->type == REG_EXPAND_SZ) x = parse_int(utf8(win::reg_string(*v)), 0);
    else return std::nullopt;
    if (x <= 0) return std::nullopt;
    return static_cast<double>(x - 116444736000000000LL) / 1e7;
}

std::optional<Json> use_record(const std::wstring& hive, const std::wstring& path, const std::wstring& prefix) {
    if (!win::reg_key_exists(hive, path, prefix)) return std::nullopt;
    auto start = filetime_s(win::reg_get(hive, path, L"LastUsedTimeStart", prefix));
    if (!start) return std::nullopt;
    auto stop = filetime_s(win::reg_get(hive, path, L"LastUsedTimeStop", prefix));
    const bool live = !stop || *stop < *start;
    auto val = win::reg_get(hive, path, L"Value", prefix);
    std::string v = "Allow";
    if (val) v = val->type == REG_SZ || val->type == REG_EXPAND_SZ ? utf8(win::reg_string(*val)) : "x";
    return Json{{"start", *start}, {"stop", live ? Json(nullptr) : Json(*stop)}, {"live", live}, {"allowed", lower(v) != "deny"}};
}

}  // namespace

Json scan_privacy(const Log& log, const std::wstring& prefix) {
    static const std::pair<const char*, const char*> caps[] = {
        {"webcam", "Camera"}, {"microphone", "Microphone"}, {"location", "Location"}, {"graphicsCaptureProgrammatic", "Screen capture"}};
    const std::wstring cs = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";
    std::vector<Json> out;
    for (auto& [cap, label] : caps) {
        if (log) log(std::string("Reading ") + lower(label) + " use");
        for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
            const std::wstring root = cs + L"\\" + wide(cap);
            if (!win::reg_key_exists(hive, root, prefix)) continue;
            for (auto& name : win::reg_subkeys(hive, root, prefix)) {
                if (name == L"NonPackaged") {
                    for (auto& exe : win::reg_subkeys(hive, root + L"\\NonPackaged", prefix)) {
                        auto rec = use_record(hive, root + L"\\NonPackaged\\" + exe, prefix);
                        if (!rec) continue;
                        std::wstring path = exe;
                        std::replace(path.begin(), path.end(), L'#', L'\\');
                        Json r = *rec;
                        r["cap"] = cap;
                        r["cap_label"] = label;
                        r["app"] = exe_pretty(fs::basename(path), path);
                        r["path"] = utf8(path);
                        r["packaged"] = false;
                        r["machine"] = std::wstring(hive) == L"HKLM";
                        out.push_back(std::move(r));
                    }
                    continue;
                }
                auto rec = use_record(hive, root + L"\\" + name, prefix);
                if (!rec) continue;
                Json r = *rec;
                r["cap"] = cap;
                r["cap_label"] = label;
                r["app"] = packaged_label(utf8(name));
                r["path"] = "";
                r["packaged"] = true;
                r["machine"] = std::wstring(hive) == L"HKLM";
                r["package"] = utf8(name);
                out.push_back(std::move(r));
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) { return a["start"].get<double>() > b["start"].get<double>(); });
    Json rows = Json::array();
    std::map<std::pair<std::string, std::string>, size_t> at;
    for (auto& u : out) {
        auto k = std::make_pair(s_(u, "cap"), utf8(fs::py_lower(wide(s_(u, "app")))));
        if (auto it = at.find(k); it != at.end()) {
            rows[it->second]["times"] = rows[it->second]["times"].get<int>() + 1;
            continue;
        }
        u["times"] = 1;
        at[k] = rows.size();
        rows.push_back(u);
    }
    return rows;
}

// ---------------------------------------------------------------- live privacy alert
struct PrivacyWatch::Impl {
    std::function<void(const Json&)> on_start;
    std::wstring prefix;
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread thread;
    std::set<std::string> live;   // "cap|app" in use now

    static std::set<std::string> live_now(const Json& uses, std::vector<Json>* rows = nullptr) {
        std::set<std::string> out;
        for (auto& u : uses) {
            const std::string cap = s_(u, "cap");
            if ((cap == "webcam" || cap == "microphone") && u.value("live", false)) {
                out.insert(cap + "|" + s_(u, "app"));
                if (rows) rows->push_back(u);
            }
        }
        return out;
    }
    void run() {
        const std::wstring cs = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";
        std::vector<HKEY> keys;
        std::vector<HANDLE> events;
        for (const wchar_t* cap : {L"webcam", L"microphone"})
            for (const wchar_t* hive : {L"HKCU", L"HKLM"}) {
                const std::wstring path = win::reg_path(hive, cs + L"\\" + cap, prefix);   // "HKCU\\..." or "HKLM\\..."
                HKEY root = path.rfind(L"HKLM", 0) == 0 ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
                HKEY k = nullptr;
                if (RegOpenKeyExW(root, path.substr(5).c_str(), 0, KEY_NOTIFY, &k) != ERROR_SUCCESS) continue;
                keys.push_back(k);
                events.push_back(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            }
        auto arm = [&](size_t i) {
            RegNotifyChangeKeyValue(keys[i], TRUE, REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME, events[i], TRUE);
        };
        for (size_t i = 0; i < keys.size(); ++i) arm(i);
        live = live_now(scan_privacy(nullptr, prefix));
        std::vector<HANDLE> waits = {stop};
        waits.insert(waits.end(), events.begin(), events.end());
        for (;;) {
            const DWORD r = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, INFINITE);
            if (r == WAIT_OBJECT_0 || r == WAIT_FAILED || r < WAIT_OBJECT_0 || r >= WAIT_OBJECT_0 + waits.size()) break;
            arm(r - WAIT_OBJECT_0 - 1);
            Sleep(150);   // (an app writes its start and stop values one after the other)
            std::vector<Json> rows;
            auto now_live = live_now(scan_privacy(nullptr, prefix), &rows);
            for (auto& u : rows)
                if (!live.count(s_(u, "cap") + "|" + s_(u, "app")) && on_start) on_start(u);
            live = std::move(now_live);
        }
        for (auto k : keys) RegCloseKey(k);
        for (auto e : events) CloseHandle(e);
    }
};

PrivacyWatch::PrivacyWatch(std::function<void(const Json&)> on_start, const std::wstring& reg_prefix) : impl_(new Impl) {
    impl_->on_start = std::move(on_start);
    impl_->prefix = reg_prefix;
    impl_->thread = std::thread([this] { impl_->run(); });
}

PrivacyWatch::~PrivacyWatch() {
    SetEvent(impl_->stop);
    if (impl_->thread.joinable()) impl_->thread.join();
    CloseHandle(impl_->stop);
    delete impl_;
}

// ---------------------------------------------------------------- Hardware Health
namespace {

std::string media_name(long long v) {
    switch (v) {
        case 3: return "HDD";
        case 4: return "SSD";
        case 5: return "SCM";
        default: return "Unspecified";
    }
}
std::string bus_name(long long v) {
    static const char* names[] = {"Unknown", "SCSI", "ATAPI", "ATA", "1394", "SSA", "Fibre Channel", "USB", "RAID", "iSCSI", "SAS",
                                  "SATA", "SD", "MMC", "Virtual", "File Backed Virtual", "Storage Spaces", "NVMe", "SCM", "UFS"};
    return v >= 0 && v < static_cast<long long>(std::size(names)) ? names[v] : std::to_string(v);
}
std::string health_name(long long v) {
    switch (v) {
        case 0: return "Healthy";
        case 1: return "Warning";
        case 2: return "Unhealthy";
        default: return "Unknown";
    }
}
std::string op_name(long long v) {
    static const std::map<long long, const char*> m = {
        {0, "Unknown"}, {1, "Other"}, {2, "OK"}, {3, "Degraded"}, {4, "Stressed"}, {5, "Predictive Failure"}, {6, "Error"},
        {7, "Non-Recoverable Error"}, {8, "Starting"}, {9, "Stopping"}, {10, "Stopped"}, {11, "In Service"}, {12, "No Contact"},
        {13, "Lost Communication"}, {14, "Aborted"}, {15, "Dormant"}, {16, "Supporting Entity in Error"}, {17, "Completed"},
        {18, "Power Mode"}, {0xD010, "In Maintenance"}, {0xD011, "Transient Error"}, {0xD012, "Online"}};
    auto it = m.find(v);
    return it == m.end() ? std::to_string(v) : it->second;
}

Json variant_json(const VARIANT& v) {
    VARIANT c;
    VariantInit(&c);
    switch (v.vt) {
        case VT_NULL:
        case VT_EMPTY: return nullptr;
        case VT_BSTR: {
            std::wstring s(v.bstrVal, SysStringLen(v.bstrVal));
            return utf8(s);
        }
        case VT_BOOL: return v.boolVal != VARIANT_FALSE;
        default:
            if (v.vt & VT_ARRAY) {
                Json a = Json::array();
                SAFEARRAY* sa = v.parray;
                LONG lo = 0, hi = -1;
                SafeArrayGetLBound(sa, 1, &lo);
                SafeArrayGetUBound(sa, 1, &hi);
                for (LONG i = lo; i <= hi; ++i) {
                    VARIANT e;
                    VariantInit(&e);
                    e.vt = static_cast<VARTYPE>(v.vt & ~VT_ARRAY);
                    if (e.vt == VT_I4 || e.vt == VT_UI2 || e.vt == VT_I2 || e.vt == VT_UI1 || e.vt == VT_UI4) {
                        long long x = 0;
                        SafeArrayGetElement(sa, &i, &x);
                        a.push_back(e.vt == VT_UI1 ? (x & 0xFF) : e.vt == VT_UI2 || e.vt == VT_I2 ? (x & 0xFFFF) : (x & 0xFFFFFFFF));
                    }
                }
                return a;
            }
            if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I8))) return c.llVal;
            return nullptr;
    }
}

}  // namespace

Json scan_battery() {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_BATTERY, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return nullptr;
    Json out = nullptr;
    SP_DEVICE_INTERFACE_DATA did{sizeof did};
    for (DWORD i = 0; out.is_null() && SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_DEVCLASS_BATTERY, i, &did); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &did, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &did, det, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD wait = 0, got = 0;
        BATTERY_QUERY_INFORMATION q{};
        if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_TAG, &wait, sizeof wait, &q.BatteryTag, sizeof q.BatteryTag, &got, nullptr) && q.BatteryTag) {
            BATTERY_INFORMATION bi{};
            q.InformationLevel = BatteryInformation;
            if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &q, sizeof q, &bi, sizeof bi, &got, nullptr) && bi.DesignedCapacity > 0 &&
                bi.DesignedCapacity != BATTERY_UNKNOWN_CAPACITY) {
                wchar_t name[128]{};
                q.InformationLevel = BatteryDeviceName;
                DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &q, sizeof q, name, sizeof name - 2, &got, nullptr);
                const double design = bi.DesignedCapacity, full = bi.FullChargedCapacity;
                out = {{"name", name[0] ? utf8(name) : "Battery"}, {"design", bi.DesignedCapacity}, {"full", bi.FullChargedCapacity},
                       {"cycles", bi.CycleCount ? Json(bi.CycleCount) : Json(nullptr)}, {"wear_pct", std::max(0.0, 100.0 * (1 - full / design))}};
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return out;
}

Json scan_health(const Log& log) {
    if (log) log("Reading drive health");
    Json disks = Json::array();
    try {
        win::com_thread();
        auto loc = winrt::create_instance<IWbemLocator>(CLSID_WbemLocator);
        com_ptr<IWbemServices> svc;
        BSTR ns = SysAllocString(L"ROOT\\Microsoft\\Windows\\Storage");
        HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, svc.put());
        SysFreeString(ns);
        if (SUCCEEDED(hr)) {
            CoSetProxyBlanket(svc.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr,
                              EOAC_NONE);
            auto query = [&](const std::wstring& wql) {
                std::vector<com_ptr<IWbemClassObject>> objs;
                BSTR lang = SysAllocString(L"WQL"), q = SysAllocString(wql.c_str());
                com_ptr<IEnumWbemClassObject> en;
                HRESULT h2 = svc->ExecQuery(lang, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, en.put());
                SysFreeString(lang);
                SysFreeString(q);
                if (FAILED(h2)) throw static_cast<long>(h2);
                CoSetProxyBlanket(en.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                                  nullptr, EOAC_NONE);
                for (;;) {
                    com_ptr<IWbemClassObject> o;
                    ULONG n = 0;
                    h2 = en->Next(WBEM_INFINITE, 1, o.put(), &n);
                    if (FAILED(h2)) throw static_cast<long>(h2);
                    if (h2 != WBEM_S_NO_ERROR || !n) break;
                    objs.push_back(o);
                }
                return objs;
            };
            auto prop = [](IWbemClassObject* o, const wchar_t* name) {
                VARIANT v;
                VariantInit(&v);
                Json j = nullptr;
                if (SUCCEEDED(o->Get(name, 0, &v, nullptr, nullptr))) j = variant_json(v);
                VariantClear(&v);
                return j;
            };
            for (auto& d : query(L"SELECT * FROM MSFT_PhysicalDisk")) {
                std::string ops;
                Json op = prop(d.get(), L"OperationalStatus");
                if (op.is_array())
                    for (auto& x : op) ops += (ops.empty() ? "" : ",") + op_name(x.get<long long>());
                const Json size = prop(d.get(), L"Size");
                Json r = {{"name", prop(d.get(), L"FriendlyName")},
                          {"media", media_name(prop(d.get(), L"MediaType").is_number() ? prop(d.get(), L"MediaType").get<long long>() : 0)},
                          {"bus", bus_name(prop(d.get(), L"BusType").is_number() ? prop(d.get(), L"BusType").get<long long>() : 0)},
                          {"health", health_name(prop(d.get(), L"HealthStatus").is_number() ? prop(d.get(), L"HealthStatus").get<long long>() : 5)},
                          {"op", ops},
                          {"size", size.is_number() ? size : size.is_string() ? Json(parse_int(size.get<std::string>(), 0)) : Json(0)},
                          {"id", prop(d.get(), L"DeviceId")},
                          {"wear", nullptr}, {"temp", nullptr}, {"tempmax", nullptr}, {"hours", nullptr}, {"rerr", nullptr}, {"werr", nullptr},
                          {"starts", nullptr}, {"denied", false}};
                const Json rel = prop(d.get(), L"__RELPATH");
                if (rel.is_string()) {
                    try {
                        auto rc = query(L"ASSOCIATORS OF {" + wide(rel.get<std::string>()) + L"} WHERE ResultClass = MSFT_StorageReliabilityCounter");
                        if (rc.empty() && !win::is_admin()) r["denied"] = true;   // (without administrator rights Windows returns none)
                        if (!rc.empty()) {
                            auto num = [&](const wchar_t* n) {
                                Json v = prop(rc[0].get(), n);
                                return v.is_string() ? Json(parse_int(v.get<std::string>(), 0)) : v;
                            };
                            r["wear"] = num(L"Wear");
                            r["temp"] = num(L"Temperature");
                            r["tempmax"] = num(L"TemperatureMax");
                            r["hours"] = num(L"PowerOnHours");
                            r["rerr"] = num(L"ReadErrorsUncorrected");
                            r["werr"] = num(L"WriteErrorsUncorrected");
                            r["starts"] = num(L"StartStopCycleCount");
                        }
                    } catch (long h3) {
                        if (h3 == WBEM_E_ACCESS_DENIED || h3 == E_ACCESSDENIED || h3 == static_cast<long>(0x80041087) /*not available*/)
                            r["denied"] = true;
                    }
                }
                const Json& wear = r["wear"];
                const Json& hours = r["hours"];
                Json life = nullptr;
                if (wear.is_number() && hours.is_number()) {
                    const double w = wear.get<double>(), h = hours.get<double>();
                    if (w > 0 && w < 100 && h > 200) life = h * (100 - w) / w;
                }
                r["life_hours"] = life;
                disks.push_back(std::move(r));
            }
        }
    } catch (...) {
        // (the Storage provider isn't there: no drives)
    }
    if (log) log("Reading battery health");
    Json bat = scan_battery();
    bool any_denied = false, none_read = !disks.empty();
    for (auto& d : disks) {
        any_denied = any_denied || d["denied"].get<bool>();
        if (!d["wear"].is_null() || !d["temp"].is_null()) none_read = false;
    }
    return {{"disks", disks}, {"battery", bat}, {"admin_needed", any_denied || none_read}};
}

// ---------------------------------------------------------------- words
std::string ago(double t, double now) {
    if (!t) return "";
    if (!now) now = now_s();
    const double s = now - t;
    if (s < 90) return "just now";
    if (s < 3600) return std::to_string(static_cast<long long>(s / 60)) + " minutes ago";
    if (s < 86400) {
        const long long h = static_cast<long long>(s / 3600);
        return h == 1 ? "1 hour ago" : std::to_string(h) + " hours ago";
    }
    auto day_no = [](double x) {
        const std::time_t tt = static_cast<std::time_t>(std::floor(x));
        std::tm lt{};
        localtime_s(&lt, &tt);
        lt.tm_hour = 12;
        lt.tm_min = lt.tm_sec = 0;
        lt.tm_isdst = -1;
        return static_cast<long long>(std::floor(static_cast<double>(_mkgmtime(&lt)) / 86400.0));
    };
    const long long d = day_no(now) - day_no(t);
    if (d <= 1) return "yesterday";
    if (d < 45) return std::to_string(d) + " days ago";
    if (d < 700) return d / 30 == 1 ? "1 month ago" : std::to_string(d / 30) + " months ago";
    return std::to_string(d / 365) + " years ago";
}

std::string duration_text(double start, double stop, double now) {
    if (!start) return "";
    const double end = stop > 0 ? stop : now ? now : now_s();
    const long long s = std::max(0LL, static_cast<long long>(end - start));
    if (s < 60) return std::to_string(s) + " s";
    if (s < 3600) return std::to_string(s / 60) + " min";
    const long long h = s / 60 / 60, m = s / 60 % 60;
    return m ? std::to_string(h) + " h " + std::to_string(m) + " min" : std::to_string(h) + " h";
}

}  // namespace orbit::insights
