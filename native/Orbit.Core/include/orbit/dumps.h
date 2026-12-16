#pragma once
// What caused each blue screen (native/INSIGHTS_ENGINE_PLAN.md, extra 1): Windows' kernel dump files
// (Windows\Minidump\*.dmp and MEMORY.DMP) read as BlueScreenView does. Every dump gives its stop code,
// parameters and time; a small (triage) dump also lists the loaded drivers and the crashing thread's
// stack, and the driver it stopped in is the first one (not the kernel or the HAL) found at:
//   the address the stop code names (for the codes that carry one), then the stack's return addresses.
// Every offset is checked against the file before it is used; anything that doesn't add up gives
// "can't tell" rather than a guess. Reading the dump folder needs administrator rights.
#include <cstdint>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::dumps {

// One dump file's bytes -> {ok, why (when not ok), code, params [4], time (unix or null), kind
// ("small" | "kernel" | "full" | "other"), drivers (count), driver {name, base, size} or null,
// by ("parameter" | "stack")}.
Json parse(const std::string& bytes);

// Every dump in Windows\Minidump plus MEMORY.DMP, newest first, each parse()d with "path" and "size";
// a driver's file adds "company", "version" and "file". {"dumps": [...], "needs_admin": bool}.
Json read_all(const std::wstring& windows_dir = L"");

// The dump that matches a blue screen: the same stop code, written within 15 minutes of it (or the dump
// the event named). Null when none matches.
Json match(const Json& dumps, long long code, double when, const std::string& named_path);

}  // namespace orbit::dumps
