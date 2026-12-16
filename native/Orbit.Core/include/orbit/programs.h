#pragma once
// Installed programs from the registry's Uninstall keys (pdu_core.read_installed_programs): every
// uninstallable program, without Windows updates and hidden components, sorted by name. Each is a
// JSON object with the Python app's keys: id, name, version, publisher, date, size_kb, uninstall,
// quiet, guid (or null), no_remove, risky, hive, view, subkey, location, site, icon.
#include "orbit/json.h"

namespace orbit::programs {

Json read_installed_programs();

}  // namespace orbit::programs
