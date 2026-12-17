// The C++ port against the Python app itself: parity/cases.json holds inputs and what Python 3.14's
// pdu_core returned for them (tools/parity/gen_parity.py; build.ps1 regenerates it). Every result
// must be identical: same values, same types (1 is not 1.0), same key order, same text.
#include "test.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "orbit/json.h"
#include "orbit/process.h"
#include "orbit/pytext.h"
#include "orbit/settings.h"
#include "orbit/history.h"
#include "orbit/winget.h"

namespace fs = std::filesystem;
using orbit::Json;

namespace {

const Json& cases() {
    static const Json data = [] {
        const auto path = fs::path(__FILE__).parent_path() / L"parity" / L"cases.json";
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::printf("    parity/cases.json is missing: run build.ps1 (it makes it with Python 3.14)\n");
            return Json();
        }
        return Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    }();
    return data;
}

std::string from_hex(const std::string& hex) {
    std::string out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return out;
}

std::string input_bytes(const Json& c) {
    return c.contains("hex") ? from_hex(c["hex"].get<std::string>()) : c["text"].get<std::string>();
}

std::string shorten(std::string s, size_t n = 160) {
    if (s.size() > n) s = s.substr(0, n) + "...";
    return s;
}

// Counts the cases that differ, prints the first few.
struct Tally {
    const char* what;
    int total = 0, bad = 0;
    void check(bool same, const std::string& input, const std::string& expected, const std::string& got) {
        ++total;
        if (same) return;
        if (++bad <= 4) {
            std::printf("    %s differs\n      input:    %s\n      python:   %s\n      c++:      %s\n", what,
                        shorten(input).c_str(), shorten(expected, 400).c_str(), shorten(got, 400).c_str());
        }
    }
    ~Tally() {
        std::printf("    %-13s %d cases, %d differ\n", what, total, bad);
        CHECK(total > 0);
        CHECK_EQ(bad, 0);
    }
};

}  // namespace

TEST(parity_settings) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    const double now = all["now"].get<double>();
    Tally t{"settings"};
    for (const auto& c : all["settings"]) {
        const Json expected = Json::parse(c["expected"].get<std::string>());
        Json got;
        std::string input = "(missing file)";
        if (c.contains("missing")) {
            got = orbit::load_settings_from(fs::path(L"Z:\\no\\such\\folder\\settings.json"), now);
        } else {
            input = input_bytes(c);
            got = orbit::sanitize_settings(input, now);
        }
        // Same values and types, and written out as the very same text Python's json.dumps makes.
        const std::string text = orbit::dump_json_like_python(got);
        t.check(orbit::json_identical(got, expected) && text == c["expected"].get<std::string>(),
                c["note"].get<std::string>() + ": " + input, c["expected"].get<std::string>(), text);
    }
}

TEST(parity_history) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"history"};
    for (const auto& c : all["history"]) {
        const std::string input = input_bytes(c);
        const Json got = orbit::sanitize_history(input);
        const std::string text = orbit::dump_json_like_python(got);
        t.check(text == c["expected"].get<std::string>(), input, c["expected"].get<std::string>(), text);
    }
}

TEST(parity_winget_table) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"winget"};
    for (const auto& c : all["winget"]) {
        const auto r = orbit::parse_winget_table(c["text"].get<std::string>(), c["min_cols"].get<size_t>());
        Json items = Json::array();
        for (const auto& it : r.items) items.push_back(orbit::to_json(it));
        const bool same = orbit::json_identical(items, c["items"]) && r.saw_table == c["saw"].get<bool>();
        t.check(same, c["text"].dump(), c["items"].dump() + " saw=" + c["saw"].dump(),
                items.dump() + " saw=" + (r.saw_table ? "true" : "false"));
    }
}

TEST(parity_vkey) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"vkey"};
    for (const auto& c : all["vkey"]) {
        const auto k = orbit::vkey(c["v"].get<std::string>(), c["n"].get<size_t>());
        t.check(Json(k.parts) == c["expected"], c["v"].get<std::string>(), c["expected"].dump(), Json(k.parts).dump());
    }
}

TEST(parity_list2cmdline) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"list2cmdline"};
    for (const auto& c : all["list2cmdline"]) {
        const auto got = orbit::list2cmdline(c["args"].get<std::vector<std::string>>());
        t.check(got == c["expected"].get<std::string>(), c["args"].dump(), c["expected"].get<std::string>(), got);
    }
}

TEST(parity_decode_output) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"decode"};
    for (const auto& c : all["decode"]) {
        const auto got = orbit::decode_output(from_hex(c["bytes"].get<std::string>()));
        t.check(got == c["expected"].get<std::string>(), c["bytes"].get<std::string>(), Json(c["expected"]).dump(), Json(got).dump());
    }
}

TEST(parity_float_repr) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally t{"float_repr"};
    for (const auto& c : all["float_repr"]) {
        const std::string hex = c["hex"].get<std::string>();
        double v = 0;
        if (hex == "inf") v = INFINITY;
        else if (hex == "-inf") v = -INFINITY;
        else v = std::strtod(hex.c_str(), nullptr);   // (strtod reads C99 hex floats such as 0x1.8p+1)
        const auto got = orbit::py::float_repr(v);
        t.check(got == c["expected"].get<std::string>(), hex, c["expected"].get<std::string>(), got);
    }
}

TEST(parity_str_and_dumps) {
    const Json& all = cases();
    if (all.is_null()) {
        CHECK(false);
        return;
    }
    Tally s{"str"};
    for (const auto& c : all["str"]) {
        const auto v = orbit::parse_json_like_python(c["json"].get<std::string>());
        const auto got = v ? orbit::py::str(*v) : std::string("(didn't parse)");
        s.check(got == c["expected"].get<std::string>(), c["json"].get<std::string>(), c["expected"].get<std::string>(), got);
    }
    Tally d{"dumps"};
    for (const auto& c : all["dumps"]) {
        const auto v = orbit::parse_json_like_python(c["json"].get<std::string>());
        const auto got = v ? orbit::dump_json_like_python(*v) : std::string("(didn't parse)");
        d.check(got == c["expected"].get<std::string>(), c["json"].get<std::string>(), c["expected"].get<std::string>(), got);
    }
}

// C++ only: the PC the welcome film was shown on is kept (a short string), anything else is dropped.
TEST(settings_keep_animations) {
    const double now = 1.8e9;
    for (const char* v : {"windows", "on", "off"}) {
        const Json kept = orbit::sanitize_settings(std::string(R"({"animations": ")") + v + "\"}", now);
        CHECK(kept.contains("animations") && kept["animations"] == v);
    }
    CHECK(!orbit::sanitize_settings(R"({"animations": "fast"})", now).contains("animations"));
    CHECK(!orbit::sanitize_settings(R"({"animations": true})", now).contains("animations"));
}

TEST(settings_keep_welcome_pc) {
    const double now = 1.8e9;
    const Json kept = orbit::sanitize_settings(R"({"welcome_pc": "8f1c2a7e-1234-4cde-9abc-0123456789ab"})", now);
    CHECK(kept.contains("welcome_pc") && kept["welcome_pc"] == "8f1c2a7e-1234-4cde-9abc-0123456789ab");
    CHECK(!orbit::sanitize_settings(R"({"welcome_pc": 5})", now).contains("welcome_pc"));
    CHECK(!orbit::sanitize_settings("{\"welcome_pc\": \"" + std::string(65, 'x') + "\"}", now).contains("welcome_pc"));
}
