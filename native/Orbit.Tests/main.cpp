#include <windows.h>

#include <string>

#include "test.h"

int run_tool_mode(int argc, wchar_t** argv, bool& handled);

int wmain(int argc, wchar_t** argv) {
    bool handled = false;
    const int tool = run_tool_mode(argc, argv, handled);
    if (handled) return tool;

    // ORBIT_TEST_ONLY=<name part>: run only the tests whose names contain it
    char only[128]{};
    const bool some = ::GetEnvironmentVariableA("ORBIT_TEST_ONLY", only, sizeof only) > 0;
    int ran = 0;
    for (auto& t : orbit_test::registry()) {
        if (some && std::string(t.name).find(only) == std::string::npos) continue;
        const int before = orbit_test::failures();
        try {
            t.body();
        } catch (const std::exception& e) {
            orbit_test::fail(t.name, 0, std::string("threw: ") + e.what());
        } catch (...) {
            orbit_test::fail(t.name, 0, "threw an unknown exception");
        }
        ++ran;
        std::cout << (orbit_test::failures() == before ? "  ok    " : "  FAIL  ") << t.name << "\n";
    }
    std::cout << ran << " tests, " << orbit_test::failures() << " failures\n";
    return orbit_test::failures();
}
