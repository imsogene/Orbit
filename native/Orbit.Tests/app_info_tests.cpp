#include "test.h"

#include <cstdlib>
#include <string>

#include "orbit/app_info.h"

namespace {

// Sets an environment variable for the length of one test, then puts the old value back.
struct ScopedEnv {
    std::wstring name;
    std::wstring old;
    bool had = false;
    ScopedEnv(const wchar_t* n, const wchar_t* value) : name(n) {
        wchar_t* v = nullptr;
        size_t len = 0;
        if (_wdupenv_s(&v, &len, n) == 0 && v != nullptr) {
            had = true;
            old = v;
            std::free(v);
        }
        _wputenv_s(n, value);
    }
    ~ScopedEnv() { _wputenv_s(name.c_str(), had ? old.c_str() : L""); }
};

}  // namespace

TEST(app_name_and_version) {
    CHECK(orbit::kAppName == L"Orbit");
    CHECK(!orbit::kAppVersion.empty());
}

TEST(settings_path_uses_override_variable) {
    ScopedEnv e(L"DRIVER_UPDATER_SETTINGS", L"C:\\temp\\orbit-test\\settings.json");
    auto p = orbit::settings_path();
    CHECK(p.has_value());
    CHECK_EQ(p->wstring(), std::wstring(L"C:\\temp\\orbit-test\\settings.json"));
}

TEST(settings_path_defaults_to_appdata) {
    ScopedEnv clear(L"DRIVER_UPDATER_SETTINGS", L"");
    ScopedEnv appdata(L"APPDATA", L"C:\\Users\\someone\\AppData\\Roaming");
    auto p = orbit::settings_path();
    CHECK(p.has_value());
    CHECK_EQ(p->wstring(), std::wstring(L"C:\\Users\\someone\\AppData\\Roaming\\ProDriverUpdater\\settings.json"));
}

TEST(settings_path_empty_without_appdata) {
    ScopedEnv clear(L"DRIVER_UPDATER_SETTINGS", L"");
    ScopedEnv appdata(L"APPDATA", L"");
    CHECK(!orbit::settings_path().has_value());
}
