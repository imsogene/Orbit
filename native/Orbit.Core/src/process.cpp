#include "orbit/process.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

#include "orbit/pytext.h"

namespace orbit {
namespace {

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    void reset(HANDLE v = nullptr) {
        if (h && h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
        h = v;
    }
};

void drain(HANDLE pipe, std::string& into) {
    char buf[8192];
    DWORD got = 0;
    while (::ReadFile(pipe, buf, sizeof buf, &got, nullptr) && got > 0) {
        into.append(buf, got);
    }
}

}  // namespace

std::string list2cmdline(const std::vector<std::string>& args) {
    // CPython's subprocess.list2cmdline, character for character.
    std::string result;
    for (const auto& arg : args) {
        std::string bs_buf;
        if (!result.empty()) result.push_back(' ');
        const bool needquote = arg.find(' ') != std::string::npos || arg.find('\t') != std::string::npos || arg.empty();
        if (needquote) result.push_back('"');
        for (char c : arg) {
            if (c == '\\') {
                bs_buf.push_back(c);
            } else if (c == '"') {
                result.append(bs_buf.size() * 2, '\\');
                bs_buf.clear();
                result += "\\\"";
            } else {
                if (!bs_buf.empty()) {
                    result += bs_buf;
                    bs_buf.clear();
                }
                result.push_back(c);
            }
        }
        if (!bs_buf.empty()) result += bs_buf;
        if (needquote) {
            result += bs_buf;
            result.push_back('"');
        }
    }
    return result;
}

std::string decode_output(std::string_view bytes) {
    const std::u32string text = py::decode_utf8_replace(bytes);
    std::u32string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == U'\r') {
            out.push_back(U'\n');
            if (i + 1 < text.size() && text[i + 1] == U'\n') ++i;
        } else {
            out.push_back(text[i]);
        }
    }
    return py::to_utf8(out);
}

CommandResult run_cmd(const std::vector<std::string>& args, std::chrono::milliseconds timeout) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!::CreatePipe(&out_r, &out_w, &sa, 0) || !::CreatePipe(&err_r, &err_w, &sa, 0)) {
        throw CommandNotFound("couldn't create pipes");
    }
    Handle hout_r(out_r), hout_w(out_w), herr_r(err_r), herr_w(err_w);
    ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);   // (only the child's ends are inherited)
    ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    Handle nul(::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul.h;
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    std::wstring cmdline = widen(list2cmdline(args));
    PROCESS_INFORMATION pi{};
    // (no application name: Windows looks the program up the same way Python's subprocess does)
    if (!::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                          nullptr, nullptr, &si, &pi)) {
        const DWORD e = ::GetLastError();
        throw CommandNotFound("couldn't start " + (args.empty() ? std::string("(nothing)") : args[0]) +
                              " (error " + std::to_string(e) + ")");
    }
    Handle process(pi.hProcess), thread(pi.hThread);
    hout_w.reset();   // the child has its copies; ours must close or the reads never end
    herr_w.reset();

    // As Python's subprocess.run: the timeout covers both the program ending and its output pipes
    // closing (a child it started may keep them open). On a timeout the program is stopped and any
    // read still blocked is cancelled.
    CommandResult r;
    std::atomic<int> readers_done{0};
    std::thread out_reader([&] { drain(out_r, r.out); ++readers_done; });
    std::thread err_reader([&] { drain(err_r, r.err); ++readers_done; });
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto left_ms = [&] {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        return static_cast<DWORD>((std::max)(std::chrono::milliseconds(0), left).count());
    };
    bool timed_out = ::WaitForSingleObject(pi.hProcess, left_ms()) != WAIT_OBJECT_0;
    while (!timed_out && readers_done.load() < 2) {
        if (left_ms() == 0) {
            timed_out = true;
            break;
        }
        ::Sleep(5);
    }
    if (timed_out) {
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 5000);
        for (int i = 0; i < 400 && readers_done.load() < 2; ++i) {   // (up to about 2 s)
            ::CancelSynchronousIo(out_reader.native_handle());
            ::CancelSynchronousIo(err_reader.native_handle());
            ::Sleep(5);
        }
        out_reader.join();
        err_reader.join();
        throw CommandTimeout((args.empty() ? std::string() : args[0]) + " timed out");
    }
    out_reader.join();
    err_reader.join();
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    r.exit_code = code;
    r.out = decode_output(r.out);
    r.err = decode_output(r.err);
    return r;
}

std::uint32_t run_streaming(const std::vector<std::string>& args, const std::function<void(const std::string&)>& on_line,
                            const std::atomic<bool>* cancel, std::chrono::milliseconds timeout) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_r = nullptr, out_w = nullptr;
    if (!::CreatePipe(&out_r, &out_w, &sa, 0)) throw CommandNotFound("couldn't create pipes");
    Handle hout_r(out_r), hout_w(out_w);
    ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    Handle nul(::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul.h;
    si.hStdOutput = out_w;
    si.hStdError = out_w;
    std::wstring cmdline = widen(list2cmdline(args));
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                          nullptr, nullptr, &si, &pi)) {
        const DWORD e = ::GetLastError();
        throw CommandNotFound("couldn't start " + (args.empty() ? std::string("(nothing)") : args[0]) +
                              " (error " + std::to_string(e) + ")");
    }
    Handle process(pi.hProcess), thread(pi.hThread);
    hout_w.reset();

    std::atomic<bool> done{false};
    std::string pending;
    std::mutex mu;
    std::vector<std::string> lines;   // handed over from the reader to this thread
    std::thread reader([&] {
        char buf[4096];
        DWORD got = 0;
        while (::ReadFile(out_r, buf, sizeof buf, &got, nullptr) && got) {
            pending.append(buf, got);
            size_t start = 0;
            for (size_t i = 0; i < pending.size(); ++i) {
                if (pending[i] == '\n' || pending[i] == '\r') {
                    std::string line = decode_output(std::string_view(pending).substr(start, i - start));
                    {
                        std::lock_guard lock(mu);
                        lines.push_back(std::move(line));
                    }
                    start = i + 1;
                }
            }
            pending.erase(0, start);
        }
        if (!pending.empty()) {
            std::lock_guard lock(mu);
            lines.push_back(decode_output(pending));
        }
        done = true;
    });
    auto flush = [&] {
        std::vector<std::string> take;
        {
            std::lock_guard lock(mu);
            take.swap(lines);
        }
        for (auto& l : take) on_line(l);
    };
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool stopped = false, timed_out = false;
    while (!done.load()) {
        flush();
        if (cancel && cancel->load()) {
            stopped = true;
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            timed_out = true;
            break;
        }
        ::Sleep(50);
    }
    if (stopped || timed_out) {
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 5000);
        for (int i = 0; i < 400 && !done.load(); ++i) {
            ::CancelSynchronousIo(reader.native_handle());
            ::Sleep(5);
        }
    }
    reader.join();
    flush();
    if (timed_out) throw CommandTimeout((args.empty() ? std::string() : args[0]) + " timed out");
    ::WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    return code;
}

}  // namespace orbit
