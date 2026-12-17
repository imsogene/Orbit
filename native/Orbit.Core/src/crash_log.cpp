#include "orbit/crash_log.h"

#include <windows.h>
#include <psapi.h>

#include <cstdio>
#include <ctime>
#include <exception>
#include <fstream>
#include <iterator>

#include "orbit/app_info.h"
#include "orbit/pytext.h"

#pragma comment(lib, "psapi.lib")

namespace orbit {
namespace {

constexpr std::uintmax_t kLimit = 512 * 1024;

std::string narrow(std::wstring_view w) {
    std::u32string u;
    for (size_t i = 0; i < w.size(); ++i) {
        char32_t c = w[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            ++i;
        }
        u.push_back(c);
    }
    return py::to_utf8(u);
}

LONG WINAPI on_crash(EXCEPTION_POINTERS* info) {
    char text[512];
    const auto* rec = info ? info->ExceptionRecord : nullptr;
    const void* addr = rec ? rec->ExceptionAddress : nullptr;
    HMODULE mod = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (addr && ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     static_cast<LPCWSTR>(addr), &mod)) {
        ::GetModuleFileNameW(mod, name, MAX_PATH);
    }
    const auto offset = mod ? static_cast<const char*>(addr) - reinterpret_cast<const char*>(mod) : 0;
    std::snprintf(text, sizeof text, "Native crash: exception 0x%08lX at %s+0x%llX",
                  rec ? static_cast<unsigned long>(rec->ExceptionCode) : 0ul,
                  narrow(std::filesystem::path(name).filename().wstring()).c_str(),
                  static_cast<unsigned long long>(offset));
    write_crash_log("the program", text);
    return EXCEPTION_CONTINUE_SEARCH;   // (Windows Error Reporting still gets it)
}

// Heap corruption and fail-fast stops end the program before the unhandled-exception filter runs,
// so these are caught first (a vectored handler) and recorded with the calls that led there, as
// module+offset (Orbit.Tests --symbolize turns those into names with the build's .pdb).
LONG WINAPI on_fatal(EXCEPTION_POINTERS* info) {
    const auto* rec = info ? info->ExceptionRecord : nullptr;
    if (!rec || (rec->ExceptionCode != 0xC0000374 && rec->ExceptionCode != 0xC0000409)) return EXCEPTION_CONTINUE_SEARCH;
    static char text[4096];
    int n = std::snprintf(text, sizeof text, "Native crash: exception 0x%08lX (%s); calls:", static_cast<unsigned long>(rec->ExceptionCode),
                          rec->ExceptionCode == 0xC0000374 ? "heap corruption" : "fail-fast");
    void* frames[48];
    const USHORT got = ::RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    for (USHORT i = 0; i < got && n > 0 && n < static_cast<int>(sizeof text) - 120; ++i) {
        HMODULE mod = nullptr;
        wchar_t name[MAX_PATH] = L"?";
        if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 static_cast<LPCWSTR>(frames[i]), &mod))
            ::GetModuleFileNameW(mod, name, MAX_PATH);
        const wchar_t* base = name;
        for (const wchar_t* c = name; *c; ++c)
            if (*c == L'\\') base = c + 1;
        const auto offset = mod ? static_cast<const char*>(frames[i]) - reinterpret_cast<const char*>(mod) : 0;
        n += std::snprintf(text + n, sizeof text - n, "\n  %ls+0x%llX", base, static_cast<unsigned long long>(offset));
    }
    write_crash_log("the program", text);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

std::filesystem::path crash_log_path(const wchar_t* name) {
    const auto base = settings_path();
    if (base) return base->parent_path() / name;
    wchar_t tmp[MAX_PATH + 1]{};
    ::GetTempPathW(MAX_PATH + 1, tmp);
    return std::filesystem::path(tmp) / name;
}

void write_crash_log(const std::string& where, const std::string& text) {
    try {
        const auto path = crash_log_path();
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (std::filesystem::is_regular_file(path, ec) && std::filesystem::file_size(path, ec) > kLimit) {
            std::string tail;
            {
                std::ifstream in(path, std::ios::binary);
                in.seekg(-static_cast<std::streamoff>(kLimit / 2), std::ios::end);
                tail.assign(std::istreambuf_iterator<char>(in), {});
            }
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out.write(tail.data(), static_cast<std::streamsize>(tail.size()));
        }
        std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char stamp[32];
        std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
        std::string entry = std::string("---- ") + stamp + "  version " + narrow(kAppVersion) + "  during " + where +
                            "\n" + text + "\n";
        // Python wrote this file in text mode, so its line ends are \r\n.
        std::string crlf;
        crlf.reserve(entry.size() + 16);
        for (char c : entry) {
            if (c == '\n') crlf.push_back('\r');
            crlf.push_back(c);
        }
        std::ofstream out(path, std::ios::binary | std::ios::app);
        out.write(crlf.data(), static_cast<std::streamsize>(crlf.size()));
    } catch (...) {
    }
}

void install_crash_handlers() {
    ::SetUnhandledExceptionFilter(on_crash);
    ::AddVectoredExceptionHandler(1, on_fatal);
    std::set_terminate([] {
        std::string what = "std::terminate (an exception nobody caught)";
        if (auto e = std::current_exception()) {
            try {
                std::rethrow_exception(e);
            } catch (const std::exception& ex) {
                what += ": ";
                what += ex.what();
            } catch (...) {
            }
        }
        write_crash_log("the program", what);
        std::abort();
    });
}

}  // namespace orbit
