#pragma once
// Purge (rebuildable project leftovers: node_modules, build output, caches...) and Installers (setup
// files lying in Downloads, Desktop and Documents): pdu_core's find_project_artifacts / remove_tree
// and find_installers. Read-only scans; remove_tree deletes a folder for good.
#include <atomic>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "orbit/json.h"

namespace orbit::purge {

struct Cancelled : std::runtime_error {   // ScanCancelled
    Cancelled() : std::runtime_error("cancelled") {}
};

std::vector<std::wstring> purge_roots();
// [{project, path, name, kind, size, newest, complete, recent, keep}], biggest projects first.
Json find_project_artifacts(const std::vector<std::wstring>& roots, const std::atomic<bool>* cancel = nullptr,
                            const std::function<void(const std::wstring&, size_t)>& progress = nullptr, int max_depth = 6);
// Delete a folder for good (read-only files included). Throws std::runtime_error.
void remove_tree(const std::wstring& path);

std::vector<std::pair<std::wstring, std::string>> installer_roots();
// [{path, name, kind, size, where, age_days}], biggest first.
Json find_installers(const std::atomic<bool>* cancel = nullptr, int max_depth = 2);
std::string installer_kind(const std::wstring& path, const std::wstring& name);   // "" when not an installer

}  // namespace orbit::purge
