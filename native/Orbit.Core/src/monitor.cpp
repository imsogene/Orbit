#include "orbit/monitor.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <dxgi1_4.h>
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <powrprof.h>
#include <winioctl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <regex>

#include <winrt/base.h>

#include "orbit/fs.h"
#include "orbit/winutil.h"

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "powrprof.lib")

namespace orbit::monitor {
namespace {

using fs::utf8;
using fs::wide;

std::uint64_t ft64(const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

using NtQuery = LONG(WINAPI*)(int, void*, ULONG, ULONG*);
NtQuery ntquery() {
    static const auto f = reinterpret_cast<NtQuery>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    return f;
}

// NtQuerySystemInformation into a buffer that grows until it fits (_ntquery)
std::vector<std::uint8_t> query(int cls, size_t hint) {
    std::vector<std::uint8_t> buf(hint);
    for (int i = 0; i < 8; ++i) {
        ULONG need = 0;
        const LONG st = ntquery()(cls, buf.data(), static_cast<ULONG>(buf.size()), &need);
        if (st >= 0) return buf;
        if (static_cast<unsigned long>(st) != 0xC0000004u) throw std::runtime_error(std::format("NtQuerySystemInformation({}) failed: {:#x}", cls, static_cast<unsigned long>(st)));
        buf.resize(std::max<size_t>(buf.size() * 2, need + 65536));
    }
    throw std::runtime_error("NtQuerySystemInformation: buffer kept growing");
}

template <class T>
T at(const std::uint8_t* p, size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}

std::wstring reg_text(HKEY root, const wchar_t* sub, const wchar_t* name) {
    wchar_t buf[512]{};
    DWORD size = sizeof buf - sizeof(wchar_t);
    if (RegGetValueW(root, sub, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return L"";
    return buf;
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
    return s;
}

// ---- SMBIOS (the firmware's own description of the PC: model, memory modules) ----
struct Smbios {
    std::vector<std::uint8_t> raw;
    struct Table {
        std::uint8_t type;
        const std::uint8_t* p;
        std::uint8_t len;
        std::vector<std::string> strings;
        std::string str(size_t off) const {
            if (off >= len) return "";
            const std::uint8_t i = p[off];
            return i && i <= strings.size() ? trim(strings[i - 1]) : "";
        }
    };
    std::vector<Table> tables;
    Smbios() {
        const DWORD sig = 'RSMB';
        const UINT size = GetSystemFirmwareTable(sig, 0, nullptr, 0);
        if (!size) return;
        raw.resize(size);
        if (GetSystemFirmwareTable(sig, 0, raw.data(), size) != size || size < 8) return;
        const std::uint32_t len = at<std::uint32_t>(raw.data(), 4);
        const std::uint8_t* p = raw.data() + 8;
        const std::uint8_t* end = p + std::min<size_t>(len, size - 8);
        while (p + 4 <= end) {
            Table t{p[0], p, p[1], {}};
            if (t.len < 4 || p + t.len > end) break;
            const std::uint8_t* s = p + t.len;
            while (s < end && *s) {   // its strings, each ending with a NUL; two NULs end the set
                const std::uint8_t* e = s;
                while (e < end && *e) ++e;
                t.strings.emplace_back(reinterpret_cast<const char*>(s), e - s);
                s = e + 1;
            }
            p = (s < end && *s == 0 && t.strings.empty()) ? s + 2 : s + 1;
            if (t.type == 127) break;
            tables.push_back(std::move(t));
        }
    }
};

// ---- NVML (NVIDIA's management library, installed with its driver) ----
struct Nvml {
    using Fn = int(__cdecl*)();
    HMODULE dll = nullptr;
    bool ok = false;
    int(__cdecl* count)(unsigned*) = nullptr;
    int(__cdecl* handle)(unsigned, void**) = nullptr;
    int(__cdecl* name)(void*, char*, unsigned) = nullptr;
    int(__cdecl* temp)(void*, int, unsigned*) = nullptr;
    int(__cdecl* util)(void*, unsigned*) = nullptr;
    int(__cdecl* mem)(void*, unsigned long long*) = nullptr;
    int(__cdecl* mem2)(void*, void*) = nullptr;   // nvmlDeviceGetMemoryInfo_v2: "used" without the driver's reserve
    int(__cdecl* fan)(void*, unsigned*) = nullptr;
    int(__cdecl* power)(void*, unsigned*) = nullptr;
    Nvml() {
        wchar_t sys[MAX_PATH]{};
        GetSystemDirectoryW(sys, MAX_PATH);
        for (const std::wstring& p : {std::wstring(sys) + L"\\nvml.dll", fs::env_or(L"ProgramFiles", L"C:\\Program Files") + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll"})
            if (!dll) dll = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) return;
        auto get = [&](const char* n) { return GetProcAddress(dll, n); };
        auto init = reinterpret_cast<Fn>(get("nvmlInit_v2"));
        count = reinterpret_cast<decltype(count)>(get("nvmlDeviceGetCount_v2"));
        handle = reinterpret_cast<decltype(handle)>(get("nvmlDeviceGetHandleByIndex_v2"));
        name = reinterpret_cast<decltype(name)>(get("nvmlDeviceGetName"));
        temp = reinterpret_cast<decltype(temp)>(get("nvmlDeviceGetTemperature"));
        util = reinterpret_cast<decltype(util)>(get("nvmlDeviceGetUtilizationRates"));
        mem = reinterpret_cast<decltype(mem)>(get("nvmlDeviceGetMemoryInfo"));
        mem2 = reinterpret_cast<decltype(mem2)>(get("nvmlDeviceGetMemoryInfo_v2"));
        fan = reinterpret_cast<decltype(fan)>(get("nvmlDeviceGetFanSpeed"));
        power = reinterpret_cast<decltype(power)>(get("nvmlDeviceGetPowerUsage"));
        ok = init && count && handle && init() == 0;
    }
};

}  // namespace

std::pair<std::uint64_t, std::uint64_t> cpu_times() {
    FILETIME idle{}, kern{}, user{};
    GetSystemTimes(&idle, &kern, &user);
    const std::uint64_t i = ft64(idle);
    return {i, ft64(kern) + ft64(user) - i};   // kernel time includes idle time
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> core_times() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const size_t n = std::max<DWORD>(1, si.dwNumberOfProcessors), sz = 48;   // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
    auto buf = query(8, sz * n);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    for (size_t k = 0; k < n && (k + 1) * sz <= buf.size(); ++k) {
        const auto* p = buf.data() + k * sz;
        const auto idle = at<std::uint64_t>(p, 0), kern = at<std::uint64_t>(p, 8), user = at<std::uint64_t>(p, 16);
        out.emplace_back(idle, kern + user - idle);
    }
    return out;
}

double usage_from(std::pair<std::uint64_t, std::uint64_t> prev, std::pair<std::uint64_t, std::uint64_t> cur) {
    const double di = static_cast<double>(cur.first) - static_cast<double>(prev.first);
    const double db = static_cast<double>(cur.second) - static_cast<double>(prev.second);
    const double tot = di + db;
    return tot > 0 ? std::max(0.0, std::min(100.0, 100.0 * db / tot)) : 0.0;
}

Json memory_status() {
    MEMORYSTATUSEX m{sizeof m};
    GlobalMemoryStatusEx(&m);
    const std::uint64_t used = m.ullTotalPhys - m.ullAvailPhys;
    return {{"total", m.ullTotalPhys}, {"avail", m.ullAvailPhys}, {"used", used},
            {"pct", m.ullTotalPhys ? 100.0 * static_cast<double>(used) / static_cast<double>(m.ullTotalPhys) : 0.0},
            {"commit", m.ullTotalPageFile - m.ullAvailPageFile}, {"commit_limit", m.ullTotalPageFile}};
}

std::vector<Proc> process_snapshot() {
    auto buf = query(5, 1 << 20);
    std::vector<Proc> out;
    size_t off = 0;
    while (off + 0x100 <= buf.size()) {   // SYSTEM_PROCESS_INFORMATION (x64)
        const auto* p = buf.data() + off;
        Proc pr;
        pr.threads = at<std::uint32_t>(p, 0x04);
        pr.mem = at<std::uint64_t>(p, 0x08);
        pr.cpu = at<std::uint64_t>(p, 0x28) + at<std::uint64_t>(p, 0x30);
        const auto len = at<std::uint16_t>(p, 0x38);
        const auto* name = at<const wchar_t*>(p, 0x40);
        pr.pid = static_cast<std::uint32_t>(at<std::uintptr_t>(p, 0x50));
        pr.handles = at<std::uint32_t>(p, 0x60);
        pr.io = at<std::uint64_t>(p, 0xE8) + at<std::uint64_t>(p, 0xF0);
        pr.name = name && len ? std::wstring(name, len / sizeof(wchar_t)) : (pr.pid == 0 ? L"System Idle Process" : L"?");
        out.push_back(std::move(pr));
        const auto next = at<std::uint32_t>(p, 0);
        if (!next) break;
        off += next;
    }
    return out;
}

double uptime_seconds() { return static_cast<double>(GetTickCount64()) / 1000.0; }

// ---------------------------------------------------------------- PDH
struct Counters::Impl {
    PDH_HQUERY q = nullptr;
    std::map<std::string, PDH_HCOUNTER> c;
    int collected = 0;
};

Counters::Counters() : impl_(std::make_unique<Impl>()) {
    if (PdhOpenQueryW(nullptr, 0, &impl_->q) != ERROR_SUCCESS) {
        impl_->q = nullptr;
        return;
    }
    static const std::pair<const char*, const wchar_t*> paths[] = {
        {"disk_read", L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec"},
        {"disk_write", L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec"},
        {"net_down", L"\\Network Interface(*)\\Bytes Received/sec"},
        {"net_up", L"\\Network Interface(*)\\Bytes Sent/sec"},
        {"swap", L"\\Paging File(_Total)\\% Usage"},
        {"disk_busy", L"\\PhysicalDisk(_Total)\\% Disk Time"},
        {"gpu", L"\\GPU Engine(*engtype_3D)\\Utilization Percentage"},
        {"gpu_mem", L"\\GPU Adapter Memory(*)\\Dedicated Usage"},
        {"thermal", L"\\Thermal Zone Information(*)\\High Precision Temperature"}};
    for (auto& [k, p] : paths) {
        PDH_HCOUNTER h = nullptr;
        if (PdhAddEnglishCounterW(impl_->q, p, 0, &h) == ERROR_SUCCESS) impl_->c[k] = h;
    }
}

Counters::~Counters() {
    if (impl_->q) PdhCloseQuery(impl_->q);
}

double thermal_zone_celsius(const std::vector<double>& tenths) {
    double best = std::nan("");
    for (double t : tenths) {
        if (t <= 2000) continue;
        const double c = t / 10 - 273.15;
        if (c > 5 && c < 125 && (std::isnan(best) || c > best)) best = c;
    }
    return std::isnan(best) ? best : std::nearbyint(best);   // (Python round: half to even)
}

Counters::Sample Counters::collect() {
    Sample s;
    if (!impl_->q || PdhCollectQueryData(impl_->q) != ERROR_SUCCESS) return s;
    if (++impl_->collected < 2) return s;   // (rates need two samples)
    for (auto& [key, h] : impl_->c) {
        DWORD size = 0, count = 0;
        if (static_cast<unsigned long>(PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &size, &count, nullptr)) != static_cast<unsigned long>(PDH_MORE_DATA) || !size)
            continue;
        std::vector<std::uint8_t> buf(size);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
        if (PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) continue;
        std::vector<double> vals;
        for (DWORD i = 0; i < count; ++i) {
            if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
            const double v = items[i].FmtValue.doubleValue;
            vals.push_back(v);
            if (key == "gpu" && items[i].szName) {   // "pid_1234_luid_..._engtype_3D"
                const std::wstring n = items[i].szName;
                if (n.rfind(L"pid_", 0) == 0) s.gpu_by_pid[static_cast<std::uint32_t>(_wtoi(n.c_str() + 4))] += v;
            }
        }
        if (vals.empty()) continue;
        if (key == "thermal") {
            const double c = thermal_zone_celsius(vals);
            if (!std::isnan(c)) s.rates["cpu_temp"] = c;
            continue;
        }
        double sum = 0;
        for (double v : vals) sum += v;
        s.rates[key] = std::max(0.0, key == "gpu" ? std::min(100.0, sum) : sum);
    }
    return s;
}

// ---------------------------------------------------------------- the graphics card's driver
Json gpu_sensors() {
    static Nvml nv;
    static std::mutex mu;
    std::lock_guard g(mu);
    Json out = Json::array();
    if (!nv.ok) return out;
    unsigned n = 0;
    if (nv.count(&n) != 0) return out;
    for (unsigned i = 0; i < n; ++i) {
        void* dev = nullptr;
        if (nv.handle(i, &dev) != 0) continue;
        char name[96]{};
        unsigned t = 0, u[2]{}, f = 0, p = 0;
        unsigned long long m[3]{};
        Json d = {{"name", nv.name && nv.name(dev, name, sizeof name) == 0 ? std::string(name) : std::string("NVIDIA graphics")},
                  {"temp", nv.temp && nv.temp(dev, 0, &t) == 0 ? Json(t) : Json(nullptr)},
                  {"load", nv.util && nv.util(dev, u) == 0 ? Json(u[0]) : Json(nullptr)},
                  {"mem_used", nullptr},
                  {"mem_total", nullptr},
                  {"fan", nv.fan && nv.fan(dev, &f) == 0 ? Json(f) : Json(nullptr)},
                  {"power", nv.power && nv.power(dev, &p) == 0 ? Json(std::round(p / 100.0) / 10.0) : Json(nullptr)}};
        struct Mem2 { unsigned version; unsigned long long total, reserved, free, used; } m2{};
        m2.version = static_cast<unsigned>(sizeof(Mem2)) | (2u << 24);   // nvmlMemory_v2
        if (nv.mem2 && nv.mem2(dev, &m2) == 0) {   // as nvidia-smi prints it (the reserve is not "used")
            d["mem_total"] = static_cast<double>(m2.total / (1024 * 1024));
            d["mem_used"] = static_cast<double>(m2.used / (1024 * 1024));
        } else if (nv.mem && nv.mem(dev, m) == 0) {   // older drivers: {total, free, used}, bytes -> MiB
            d["mem_total"] = static_cast<double>(m[0] / (1024 * 1024));
            d["mem_used"] = static_cast<double>(m[2] / (1024 * 1024));
        }
        out.push_back(std::move(d));
    }
    return out;
}

// ---------------------------------------------------------------- the system summary
std::string tidy_cpu_name(const std::string& name) {
    static const std::regex junk(R"(\((R|TM|tm|r)\)|\bCPU\b|@.*$|\b\d+-Core Processor\b|\bProcessor\b)");
    const std::string cut = std::regex_replace(name, junk, "");
    std::string out, word;
    for (char ch : cut + " ") {
        if (std::isspace(static_cast<unsigned char>(ch))) {
            if (!word.empty()) out += (out.empty() ? "" : " ") + word;
            word.clear();
        } else {
            word += ch;
        }
    }
    return out;
}

Json system_specs() {
    Json s = Json::object();
    const std::wstring cpu_name = reg_text(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    if (!cpu_name.empty()) s["cpu"] = tidy_cpu_name(utf8(cpu_name));
    {   // cores and threads
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<std::uint8_t> buf(len);
        int cores = 0, threads = 0;
        if (len && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data()), &len))
            for (size_t off = 0; off < len;) {
                auto* e = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
                ++cores;
                for (WORD g = 0; g < e->Processor.GroupCount; ++g) threads += static_cast<int>(__popcnt64(e->Processor.GroupMask[g].Mask));
                off += e->Size;
            }
        s["cores"] = cores ? Json(cores) : Json(nullptr);
        s["threads"] = threads;
    }
    {   // the processors' rated speed
        struct PPI {
            ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
        };
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        std::vector<PPI> ppi(si.dwNumberOfProcessors);
        if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, ppi.data(), static_cast<ULONG>(ppi.size() * sizeof(PPI))) == 0 && !ppi.empty() && ppi[0].MaxMhz)
            s["base_ghz"] = ppi[0].MaxMhz / 1000.0;
    }
    {   // graphics cards (hardware ones)
        Json gpus = Json::array();
        winrt::com_ptr<IDXGIFactory1> f;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), f.put_void())))
            for (UINT i = 0;; ++i) {
                winrt::com_ptr<IDXGIAdapter1> a;
                if (f->EnumAdapters1(i, a.put()) != S_OK) break;
                DXGI_ADAPTER_DESC1 d{};
                a->GetDesc1(&d);
                if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
                const std::string n = utf8(d.Description);
                if (std::find(gpus.begin(), gpus.end(), n) == gpus.end()) gpus.push_back(n);
            }
        s["gpus"] = gpus;
    }
    Smbios bios;
    {   // memory modules (SMBIOS type 17) and the model (type 1)
        static const std::map<int, const char*> kinds = {{20, "DDR"}, {21, "DDR2"}, {24, "DDR3"}, {26, "DDR4"}, {30, "LPDDR4"}, {34, "DDR5"}, {35, "LPDDR5"}};
        int modules = 0, speed = 0, type = -1;
        std::uint64_t total = 0;
        for (auto& t : bios.tables) {
            if (t.type == 17 && t.len >= 0x15) {
                std::uint64_t mb = at<std::uint16_t>(t.p, 0x0C);
                if (mb == 0 || mb == 0xFFFF) continue;   // (an empty slot)
                if (mb == 0x7FFF && t.len >= 0x20) mb = at<std::uint32_t>(t.p, 0x1C);
                else if (mb & 0x8000) mb = (mb & 0x7FFF) / 1024;   // (in KB)
                ++modules;
                total += mb << 20;
                if (type < 0) type = t.p[0x12];
                int sp = t.len >= 0x22 ? at<std::uint16_t>(t.p, 0x20) : 0;
                if (!sp) sp = at<std::uint16_t>(t.p, 0x15);
                speed = std::max(speed, sp);
            }
            if (t.type == 1 && t.len >= 0x08) {
                std::string model;
                for (const std::string& x : {t.str(0x04), t.str(0x05)}) {
                    std::string l = x;
                    std::transform(l.begin(), l.end(), l.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (!x.empty() && l.find("o.e.m") == std::string::npos && l.find("default string") == std::string::npos &&
                        l.find("system product") == std::string::npos)
                        model += (model.empty() ? "" : " ") + x;
                }
                if (!model.empty()) s["model"] = model;
            }
        }
        if (modules) {
            std::string desc;
            auto it = kinds.find(type);
            for (const std::string& x : {std::string(it == kinds.end() ? "" : it->second), speed ? std::to_string(speed) + " MT/s" : std::string(),
                                         std::to_string(modules) + " module" + (modules != 1 ? "s" : "")})
                if (!x.empty()) desc += (desc.empty() ? "" : " ") + x;
            s["ram_desc"] = desc;
            s["ram_total"] = total;
        }
    }
    {   // Windows
        const wchar_t* nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        std::string name = utf8(reg_text(HKEY_LOCAL_MACHINE, nt, L"ProductName"));
        const std::string build = utf8(reg_text(HKEY_LOCAL_MACHINE, nt, L"CurrentBuildNumber"));
        if (std::atoi(build.c_str()) >= 22000)
            if (auto p = name.find("Windows 10"); p != std::string::npos) name.replace(p, 10, "Windows 11");   // (Windows 11 still says 10 here)
        if (!name.empty()) {
            s["os"] = name;
            s["build"] = build;
        }
    }
    {   // each drive letter's disk: its kind and model
        Json disks = Json::object();
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i))) continue;
            const std::wstring letter = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":";
            const UINT dt = GetDriveTypeW((letter + L"\\").c_str());
            if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) continue;
            HANDLE v = CreateFileW((L"\\\\.\\" + letter).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (v == INVALID_HANDLE_VALUE) continue;
            VOLUME_DISK_EXTENTS ext{};
            DWORD got = 0;
            const bool has = DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext, sizeof ext, &got, nullptr) && ext.NumberOfDiskExtents;
            CloseHandle(v);
            if (!has) continue;
            HANDLE d = CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(ext.Extents[0].DiskNumber)).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (d == INVALID_HANDLE_VALUE) continue;
            STORAGE_PROPERTY_QUERY q{StorageDeviceProperty, PropertyStandardQuery};
            std::vector<std::uint8_t> buf(4096);
            std::string model, bus;
            if (DeviceIoControl(d, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
                auto* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf.data());
                auto str = [&](DWORD off) { return off && off < got ? trim(reinterpret_cast<const char*>(buf.data() + off)) : std::string(); };
                model = str(desc->ProductIdOffset);
                bus = desc->BusType == BusTypeNvme ? "NVME" : desc->BusType == BusTypeUsb ? "USB" : desc->BusType == BusTypeSata ? "SATA" : "";
            }
            q.PropertyId = StorageDeviceSeekPenaltyProperty;
            DEVICE_SEEK_PENALTY_DESCRIPTOR sp{};
            const bool known = DeviceIoControl(d, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &sp, sizeof sp, &got, nullptr) && got >= sizeof sp;
            CloseHandle(d);
            std::string kind;
            if (bus == "NVME") kind = "NVMe SSD";
            else if (known && !sp.IncursSeekPenalty) kind = "SSD";
            else if (known && sp.IncursSeekPenalty) kind = "HDD";
            else if (bus == "USB") kind = "USB";
            disks[utf8(letter)] = {{"kind", kind}, {"model", model}};
        }
        s["disks"] = disks;
    }
    return s;
}

// ---------------------------------------------------------------- battery, power plan, network
Json battery_status() {
    SYSTEM_POWER_STATUS st{};
    if (!GetSystemPowerStatus(&st)) return nullptr;
    if ((st.BatteryFlag & 128) || st.BatteryFlag == 255 || st.BatteryLifePercent > 100) return nullptr;
    return {{"pct", st.BatteryLifePercent}, {"plugged", st.ACLineStatus == 1}, {"charging", (st.BatteryFlag & 8) != 0},
            {"secs_left", st.BatteryLifeTime == 0xFFFFFFFF ? Json(nullptr) : Json(st.BatteryLifeTime)}};
}

namespace {
std::string guid_text(const GUID& g) {
    wchar_t buf[64];
    StringFromGUID2(g, buf, 64);
    std::string s = utf8(std::wstring(buf).substr(1, 36));
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
}  // namespace

Json power_plans() {
    Json plans = Json::object();
    for (ULONG i = 0;; ++i) {
        GUID g;
        DWORD size = sizeof g;
        if (PowerEnumerate(nullptr, nullptr, nullptr, ACCESS_SCHEME, i, reinterpret_cast<UCHAR*>(&g), &size) != ERROR_SUCCESS) break;
        DWORD n = 0;
        PowerReadFriendlyName(nullptr, &g, nullptr, nullptr, nullptr, &n);
        std::vector<std::uint8_t> buf(n + 2);
        if (PowerReadFriendlyName(nullptr, &g, nullptr, nullptr, buf.data(), &n) == ERROR_SUCCESS)
            plans[guid_text(g)] = utf8(reinterpret_cast<const wchar_t*>(buf.data()));
    }
    GUID* active = nullptr;
    std::string act;
    if (PowerGetActiveScheme(nullptr, &active) == ERROR_SUCCESS && active) {
        act = guid_text(*active);
        LocalFree(active);
    }
    return {{"active", act}, {"name", plans.contains(act) ? plans[act] : Json("")}, {"plans", plans}};
}

bool set_power_plan(const std::string& guid) {
    GUID g;
    if (FAILED(CLSIDFromString(wide("{" + guid + "}").c_str(), &g))) return false;
    return PowerSetActiveScheme(nullptr, &g) == ERROR_SUCCESS;
}

Json network() {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    inet_pton(AF_INET, "10.254.254.254", &dst.sin_addr);   // (only a route is looked up; nothing is sent)
    DWORD index = 0;
    if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&dst), &index) != NO_ERROR) return {{"name", ""}, {"ip", ""}};
    ULONG size = 32 * 1024;
    std::vector<std::uint8_t> buf(size);
    auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size);
    }
    if (rc != NO_ERROR) a = nullptr;   // (nothing was written: don't walk the buffer)
    for (; a; a = a->Next) {
        if (a->IfIndex != index) continue;
        std::string ip;
        for (auto* u = a->FirstUnicastAddress; u && ip.empty(); u = u->Next)
            if (u->Address.lpSockaddr->sa_family == AF_INET) {
                char t[32]{};
                inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, t, sizeof t);
                ip = t;
            }
        return {{"name", utf8(a->FriendlyName)}, {"ip", ip}};
    }
    return {{"name", ""}, {"ip", ""}};
}

std::wstring process_path(std::uint32_t pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = MAX_PATH * 2;
    const bool ok = QueryFullProcessImageNameW(h, 0, buf, &n);
    CloseHandle(h);
    return ok ? std::wstring(buf, n) : L"";
}

void Tracker::update(const std::vector<Proc>& snap, double t, unsigned ncpu) {
    if (!ncpu) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        ncpu = std::max<DWORD>(1, si.dwNumberOfProcessors);
    }
    const double dt = t - prev_t_;
    rows_.clear();
    for (auto& p : snap) {
        if (p.pid == 0) continue;
        double pc = 0, io = 0;
        if (!prev_.empty() && dt > 0) {
            auto it = prev_.find(p.pid);
            if (it != prev_.end() && it->second.first == p.name) {   // the same process (the PID not reused)
                pc = std::max(0.0, std::min(100.0, 100.0 * static_cast<double>(p.cpu - std::min(p.cpu, it->second.second.first)) / (dt * 1e7 * ncpu)));
                io = static_cast<double>(p.io - std::min(p.io, it->second.second.second)) / dt;
            }
        }
        rows_.push_back({p.pid, p.name, pc, io, p.mem, p.threads});
    }
    prev_.clear();
    for (auto& p : snap) prev_[p.pid] = {p.name, {p.cpu, p.io}};
    prev_t_ = t;
    processes_ = static_cast<std::uint32_t>(rows_.size());
}

}  // namespace orbit::monitor
