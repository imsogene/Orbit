#include "orbit/dumps.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "orbit/fs.h"
#include "orbit/winutil.h"

namespace orbit::dumps {
namespace {

using fs::utf8;
using fs::wide;

struct View {
    const std::string& b;
    bool has(size_t at, size_t n) const { return at <= b.size() && n <= b.size() - at; }
    std::uint32_t u32(size_t at) const {
        std::uint32_t v = 0;
        if (has(at, 4)) std::memcpy(&v, b.data() + at, 4);
        return v;
    }
    std::uint64_t u64(size_t at) const {
        std::uint64_t v = 0;
        if (has(at, 8)) std::memcpy(&v, b.data() + at, 8);
        return v;
    }
};

// DUMP_HEADER64 (the first 0x2000 bytes of a 64-bit kernel dump)
constexpr size_t kBugCheck = 0x38, kParams = 0x40, kDumpType = 0xF98, kSystemTime = 0xFA8, kHeaderSize = 0x2000;
// TRIAGE_DUMP64, right after the header in a small dump (offsets in it count from the file's start)
constexpr size_t kCallStackOffset = 0x28, kSizeOfCallStack = 0x2C, kDriverListOffset = 0x30, kDriverCount = 0x34, kStringPoolOffset = 0x38,
                 kStringPoolSize = 0x3C, kTopOfStack = 0x48;
// DUMP_DRIVER_ENTRY64: the name's offset, then the loader entry (DllBase at 0x30, SizeOfImage at 0x40)
constexpr size_t kEntryLdr = 8, kLdrDllBase = 0x30, kLdrSizeOfImage = 0x40;

struct Driver {
    std::wstring name;
    std::uint64_t base = 0;
    std::uint32_t size = 0;
};

bool kernel_itself(const std::wstring& name) {
    const std::wstring n = fs::py_lower(name);
    return n == L"ntoskrnl.exe" || n == L"ntkrnlmp.exe" || n == L"ntkrnlpa.exe" || n == L"ntkrpamp.exe" || n == L"hal.dll";
}

// The driver list, its entry size found by checking that every entry makes sense (it differs between
// Windows versions); empty when no size fits.
std::vector<Driver> drivers(const View& v) {
    const size_t list = v.u32(kHeaderSize + kDriverListOffset), count = v.u32(kHeaderSize + kDriverCount);
    const size_t pool = v.u32(kHeaderSize + kStringPoolOffset), pool_size = v.u32(kHeaderSize + kStringPoolSize);
    if (!count || count > 4096 || !v.has(pool, pool_size)) return {};
    for (size_t stride = 0x80; stride <= 0x140; stride += 8) {
        if (!v.has(list, stride * count)) break;
        std::vector<Driver> out;
        for (size_t i = 0; i < count; ++i) {
            const size_t e = list + i * stride;
            const size_t name_at = v.u32(e);
            if (name_at < pool || name_at + 4 > pool + pool_size) break;
            const size_t len = v.u32(name_at);
            if (len == 0 || len > 260 || name_at + 4 + len * 2 > pool + pool_size) break;
            const std::uint64_t base = v.u64(e + kEntryLdr + kLdrDllBase);
            const std::uint32_t size = v.u32(e + kEntryLdr + kLdrSizeOfImage);
            if (base < 0xFFFF800000000000ull || size == 0 || size > (512u << 20)) break;
            Driver d;
            d.name.assign(reinterpret_cast<const wchar_t*>(v.b.data() + name_at + 4), len);
            d.base = base;
            d.size = size;
            out.push_back(std::move(d));
        }
        if (out.size() == count) return out;
    }
    return {};
}

const Driver* owner(const std::vector<Driver>& ds, std::uint64_t addr) {
    for (auto& d : ds)
        if (addr >= d.base && addr - d.base < d.size) return &d;
    return nullptr;
}

// The parameter that holds the address the stop happened at, for the stop codes that name one.
int address_param(std::uint32_t code) {
    switch (code) {
        case 0x1E: case 0x3B: case 0x7E: case 0x8E: case 0x116: case 0x1000007E: case 0x1000008E: return 1;   // (second)
        case 0x0A: case 0xD1: return 3;                                                                      // (fourth)
        case 0x50: return 2;                                                                                 // (third)
        default: return -1;
    }
}

}  // namespace

Json parse(const std::string& bytes) {
    View v{bytes};
    if (!v.has(0, kHeaderSize) || std::memcmp(bytes.data(), "PAGE", 4) != 0)
        return {{"ok", false}, {"why", "not a Windows kernel dump"}};
    if (std::memcmp(bytes.data() + 4, "DU64", 4) != 0) return {{"ok", false}, {"why", "a 32-bit dump"}};
    const std::uint32_t code = v.u32(kBugCheck);
    Json params = Json::array();
    for (int i = 0; i < 4; ++i) params.push_back(v.u64(kParams + 8 * static_cast<size_t>(i)));
    const std::uint32_t type = v.u32(kDumpType);
    const std::uint64_t ft = v.u64(kSystemTime);
    Json r = {{"ok", true},
              {"code", code},
              {"params", params},
              {"time", ft > 116444736000000000ull ? Json(static_cast<double>(ft - 116444736000000000ull) / 1e7) : Json(nullptr)},
              {"kind", type == 4 ? "small" : type == 2 || type == 6 ? "kernel" : type == 1 || type == 5 ? "full" : "other"},
              {"drivers", 0},
              {"driver", nullptr},
              {"by", nullptr}};
    if (type != 4) return r;   // (only a small dump lists its drivers and stack at known places)
    auto ds = drivers(v);
    r["drivers"] = ds.size();
    if (ds.empty()) return r;
    const Driver* hit = nullptr;
    if (int p = address_param(code); p >= 0) {
        hit = owner(ds, v.u64(kParams + 8 * static_cast<size_t>(p)));
        if (hit && kernel_itself(hit->name)) hit = nullptr;
        if (hit) r["by"] = "parameter";
    }
    if (!hit) {
        const size_t at = v.u32(kHeaderSize + kCallStackOffset), size = v.u32(kHeaderSize + kSizeOfCallStack);
        if (v.u64(kHeaderSize + kTopOfStack) && v.has(at, size))
            for (size_t off = 0; off + 8 <= size && !hit; off += 8) {
                const Driver* d = owner(ds, v.u64(at + off));
                if (d && !kernel_itself(d->name)) hit = d;
            }
        if (hit) r["by"] = "stack";
    }
    if (hit) r["driver"] = {{"name", utf8(hit->name)}, {"base", hit->base}, {"size", hit->size}};
    return r;
}

Json read_all(const std::wstring& windows_dir) {
    std::wstring win = windows_dir;
    if (win.empty()) {
        wchar_t w[MAX_PATH]{};
        GetWindowsDirectoryW(w, MAX_PATH);
        win = w;
    }
    Json out = Json::array();
    bool denied = false;
    std::vector<std::wstring> files;
    const std::wstring mini = fs::join(win, L"Minidump");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(fs::join(mini, L"*.dmp").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        denied = GetLastError() == ERROR_ACCESS_DENIED;
    } else {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back(fs::join(mini, fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    const std::wstring memory = fs::join(win, L"MEMORY.DMP");
    if (GetFileAttributesW(memory.c_str()) != INVALID_FILE_ATTRIBUTES) files.push_back(memory);
    for (auto& f : files) {
        std::ifstream in(std::filesystem::path(f), std::ios::binary);
        if (!in) {
            denied = true;
            continue;
        }
        std::error_code ec;
        const auto size = std::filesystem::file_size(f, ec);
        const bool small = !ec && size <= (64u << 20);
        std::string bytes(small ? static_cast<size_t>(size) : 0x3000, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<size_t>(in.gcount()));
        Json r = parse(bytes);
        r["path"] = utf8(f);
        r["size"] = ec ? 0 : size;
        if (r["driver"].is_object()) {
            const std::wstring file = fs::join({win, L"System32", L"drivers", wide(r["driver"]["name"].get<std::string>())});
            if (fs::isfile(file)) {
                r["driver"]["file"] = utf8(file);
                r["driver"]["company"] = utf8(win::file_version_string(file, L"CompanyName"));
                r["driver"]["version"] = utf8(win::file_version_string(file, L"FileVersion"));
            }
        }
        out.push_back(std::move(r));
    }
    std::stable_sort(out.begin(), out.end(), [](const Json& a, const Json& b) {
        auto t = [](const Json& x) { return x.contains("time") && x["time"].is_number() ? x["time"].get<double>() : 0.0; };
        return t(a) > t(b);
    });
    return {{"dumps", out}, {"needs_admin", denied}};
}

Json match(const Json& dumps, long long code, double when, const std::string& named_path) {
    const std::wstring named = fs::py_lower(wide(named_path));
    const Json* best = nullptr;
    for (auto& d : dumps) {   // the dump the event named, or one with the same stop code written near that time; a small one first
        if (!d.value("ok", false) || d["code"].get<long long>() != code) continue;
        const bool by_name = !named.empty() && fs::py_lower(wide(d.value("path", std::string()))) == named;
        const bool by_time = d["time"].is_number() && when && std::abs(d["time"].get<double>() - when) <= 900;
        if (!by_name && !by_time) continue;
        if (!best || (d["kind"] == "small" && (*best)["kind"] != "small")) best = &d;
    }
    return best ? *best : Json(nullptr);
}

}  // namespace orbit::dumps
