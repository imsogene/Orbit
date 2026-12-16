#pragma once
// Problem reports in %APPDATA%\ProDriverUpdater\crash.log, in the Python app's format:
//   ---- 2026-12-16 02:30:00  version 2.0.0  during <where>
//   <text>
// The file is kept under 512 KB (the newest half is kept when it grows past that).
#include <filesystem>
#include <string>

namespace orbit {

std::filesystem::path crash_log_path(const wchar_t* name = L"crash.log");
void write_crash_log(const std::string& where, const std::string& text);   // never throws

// Records crashes nobody caught: C++ exceptions that reach std::terminate and native crashes
// (access violations and the like), with the exception code and the module + offset it happened in.
void install_crash_handlers();

}  // namespace orbit
