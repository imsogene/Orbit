#include "orbit/app_info.h"

#include <cstdlib>
#include <string>

namespace orbit {
namespace {

std::optional<std::wstring> env(const wchar_t* name) {
    wchar_t* value = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&value, &len, name) != 0 || value == nullptr) {
        return std::nullopt;
    }
    std::wstring out(value);
    std::free(value);
    if (out.empty()) {
        return std::nullopt;  // Python's os.environ.get(...) or "" treats empty as unset here
    }
    return out;
}

}  // namespace

std::optional<std::filesystem::path> settings_path() {
    if (auto base = env(L"DRIVER_UPDATER_SETTINGS")) {
        return std::filesystem::path(*base);
    }
    if (auto appdata = env(L"APPDATA")) {
        return std::filesystem::path(*appdata) / L"ProDriverUpdater" / L"settings.json";
    }
    return std::nullopt;
}

}  // namespace orbit
