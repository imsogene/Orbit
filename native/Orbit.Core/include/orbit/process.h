#pragma once
// Running other programs the way the Python app did (pdu_core.run_cmd = subprocess.run with
// capture_output, text=True, encoding="utf-8", errors="replace", CREATE_NO_WINDOW, a timeout):
// the command line is built with Python's subprocess.list2cmdline rules, output is decoded as UTF-8
// with bad bytes replaced, and \r\n and \r become \n.
#include <atomic>
#include <chrono>
#include <functional>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace orbit {

struct CommandResult {
    std::uint32_t exit_code = 0;   // as Python's returncode (e.g. 0xC0000005 is 3221225477)
    std::string out;               // UTF-8
    std::string err;               // UTF-8
};

// The program couldn't be started (Python: OSError / FileNotFoundError).
struct CommandNotFound : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// It ran past the timeout and was stopped (Python: subprocess.TimeoutExpired).
struct CommandTimeout : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// args: UTF-8. Throws CommandNotFound or CommandTimeout.
CommandResult run_cmd(const std::vector<std::string>& args, std::chrono::milliseconds timeout = std::chrono::seconds(120));

// pdu_core.stream_command: run a program, handing each output line (stdout and stderr together,
// "\r" counts as a line end, UTF-8) to on_line as it comes. Stopped when cancel is set or after the
// timeout (then CommandTimeout). Returns the exit code. Throws CommandNotFound.
std::uint32_t run_streaming(const std::vector<std::string>& args, const std::function<void(const std::string&)>& on_line,
                            const std::atomic<bool>* cancel = nullptr,
                            std::chrono::milliseconds timeout = std::chrono::minutes(30));

// subprocess.list2cmdline: the Windows command line for an argument list (UTF-8 in and out).
std::string list2cmdline(const std::vector<std::string>& args);

// The captured bytes as Python's text-mode subprocess returns them: decoded with "replace", then
// "\r\n" -> "\n" and "\r" -> "\n".
std::string decode_output(std::string_view bytes);

}  // namespace orbit
