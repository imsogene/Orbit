#pragma once
// JSON for Orbit: nlohmann/json 3.11.3 (third_party/nlohmann, MIT licence). ordered_json keeps an
// object's keys in file order, like Python's dict, which the Python app's "first N entries" rules
// depend on.
#include <optional>
#include <string>
#include <string_view>

#include "../../../third_party/nlohmann/json.hpp"

namespace orbit {
using Json = nlohmann::ordered_json;

// Parses JSON text the way Python's json.loads does, as far as nlohmann allows: also accepts the
// NaN / Infinity / -Infinity literals Python writes (they become null here; Python keeps them as
// non-finite floats, which every rule that checks a number rejects anyway). Returns nullopt for
// text Python would reject too (and for lone surrogate escapes, which Python accepts: the one
// known difference).
std::optional<Json> parse_json_like_python(std::string_view text);

// Same JSON the way Python's json.dumps writes it with its default separators (", " and ": "),
// ensure_ascii (non-ASCII as \uXXXX) and Python's float formatting (1.0, 1e+16). Byte for byte what
// the Python app writes, so files stay identical whichever app saved them.
std::string dump_json_like_python(const Json& j);

// Strict equality: like ==, but an integer never equals a float (Python's 1 and 1.0 are written
// differently, so the parity tests tell them apart).
bool json_identical(const Json& a, const Json& b);
}  // namespace orbit
