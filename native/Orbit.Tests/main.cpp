#include "test.h"

int run_tool_mode(int argc, wchar_t** argv, bool& handled);

int wmain(int argc, wchar_t** argv) {
    bool handled = false;
    const int tool = run_tool_mode(argc, argv, handled);
    if (handled) return tool;

    int ran = 0;
    for (auto& t : orbit_test::registry()) {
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
