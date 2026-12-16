#include "orbit/json.h"

#include <cmath>
#include <cstdio>

#include "orbit/pytext.h"

namespace orbit {
namespace {

// The NaN / Infinity / -Infinity literals outside strings, replaced with null (same length not
// needed: the text is only parsed).
std::string without_nonfinite_literals(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool in_string = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            out.push_back(c);
            if (c == '\\' && i + 1 < text.size()) {
                out.push_back(text[++i]);
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
            out.push_back(c);
            continue;
        }
        auto starts = [&](std::string_view w) { return text.substr(i, w.size()) == w; };
        if (starts("-Infinity")) {
            out += "null";
            i += 8;
        } else if (starts("Infinity")) {
            out += "null";
            i += 7;
        } else if (starts("NaN")) {
            out += "null";
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

void dump_string(std::string& out, const std::string& s) {
    // Python's json.dumps with ensure_ascii: only ' '..'~' as they are (but " and \); the usual short
    // escapes; everything else \u00XX / \uXXXX, astral characters as a surrogate pair, hex in lower case.
    out.push_back('"');
    char buf[16];
    for (char32_t c : py::to_u32(s)) {
        switch (c) {
            case U'"': out += "\\\""; continue;
            case U'\\': out += "\\\\"; continue;
            case U'\n': out += "\\n"; continue;
            case U'\r': out += "\\r"; continue;
            case U'\t': out += "\\t"; continue;
            case U'\b': out += "\\b"; continue;
            case U'\f': out += "\\f"; continue;
            default: break;
        }
        if (c >= 0x20 && c <= 0x7E) {
            out.push_back(static_cast<char>(c));
        } else if (c <= 0xFFFF) {
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            const char32_t v = c - 0x10000;
            std::snprintf(buf, sizeof buf, "\\u%04x\\u%04x", static_cast<unsigned>(0xD800 + (v >> 10)),
                          static_cast<unsigned>(0xDC00 + (v & 0x3FF)));
            out += buf;
        }
    }
    out.push_back('"');
}

void dump(std::string& out, const Json& j) {
    switch (j.type()) {
        case Json::value_t::null: out += "null"; break;
        case Json::value_t::boolean: out += j.get<bool>() ? "true" : "false"; break;
        case Json::value_t::number_integer: out += std::to_string(j.get<std::int64_t>()); break;
        case Json::value_t::number_unsigned: out += std::to_string(j.get<std::uint64_t>()); break;
        case Json::value_t::number_float: {
            const double d = j.get<double>();
            if (std::isnan(d)) out += "NaN";
            else if (std::isinf(d)) out += d > 0 ? "Infinity" : "-Infinity";
            else out += py::float_repr(d);
            break;
        }
        case Json::value_t::string: dump_string(out, j.get_ref<const std::string&>()); break;
        case Json::value_t::array: {
            out.push_back('[');
            bool first = true;
            for (const auto& x : j) {
                if (!first) out += ", ";
                first = false;
                dump(out, x);
            }
            out.push_back(']');
            break;
        }
        case Json::value_t::object: {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, x] : j.items()) {
                if (!first) out += ", ";
                first = false;
                dump_string(out, k);
                out += ": ";
                dump(out, x);
            }
            out.push_back('}');
            break;
        }
        default: out += "null"; break;
    }
}

}  // namespace

std::optional<Json> parse_json_like_python(std::string_view text) {
    // json.loads refuses a leading byte order mark (nlohmann would skip it).
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") {
        return std::nullopt;
    }
    Json j = Json::parse(text, nullptr, false);
    if (j.is_discarded()) {
        j = Json::parse(without_nonfinite_literals(text), nullptr, false);
        if (j.is_discarded()) {
            return std::nullopt;
        }
    }
    return j;
}

std::string dump_json_like_python(const Json& j) {
    std::string out;
    dump(out, j);
    return out;
}

bool json_identical(const Json& a, const Json& b) {
    if (a.type() != b.type()) {
        // (an integer that fits either signed or unsigned is the same integer)
        if (a.is_number_integer() && b.is_number_integer()) {
            return a == b;
        }
        return false;
    }
    switch (a.type()) {
        case Json::value_t::array: {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (!json_identical(a[i], b[i])) return false;
            return true;
        }
        case Json::value_t::object: {
            if (a.size() != b.size()) return false;
            auto ib = b.items().begin();
            for (const auto& [k, x] : a.items()) {
                if (ib.key() != k || !json_identical(x, ib.value())) return false;   // same keys, same order
                ++ib;
            }
            return true;
        }
        case Json::value_t::number_float: {
            const double x = a.get<double>(), y = b.get<double>();
            return (std::isnan(x) && std::isnan(y)) || (x == y && std::signbit(x) == std::signbit(y));
        }
        default:
            return a == b;
    }
}

}  // namespace orbit
