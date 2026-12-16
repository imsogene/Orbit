#pragma once
// A very small test runner: TEST(name) { CHECK(...); CHECK_EQ(a, b); }. main() runs every test and
// returns the number of failures, so build.ps1 fails when any test fails.
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace orbit_test {

struct Test {
    const char* name;
    std::function<void()> body;
};

inline std::vector<Test>& registry() {
    static std::vector<Test> tests;
    return tests;
}

inline int& failures() {
    static int count = 0;
    return count;
}

struct Register {
    Register(const char* name, std::function<void()> body) { registry().push_back({name, std::move(body)}); }
};

inline void fail(const char* file, int line, const std::string& what) {
    ++failures();
    std::cerr << file << "(" << line << "): FAILED " << what << "\n";
}

}  // namespace orbit_test

#define ORBIT_CAT2(a, b) a##b
#define ORBIT_CAT(a, b) ORBIT_CAT2(a, b)
#define TEST(name)                                                                              \
    static void name();                                                                         \
    static orbit_test::Register ORBIT_CAT(reg_, name)(#name, name);                            \
    static void name()
#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) orbit_test::fail(__FILE__, __LINE__, #cond);                               \
    } while (0)
#define CHECK_EQ(a, b)                                                                          \
    do {                                                                                        \
        if (!((a) == (b))) orbit_test::fail(__FILE__, __LINE__, #a " == " #b);                  \
    } while (0)
