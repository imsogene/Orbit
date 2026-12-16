#include "orbit/pytext.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <system_error>

namespace orbit::py {
namespace {
#include "py_unicode_tables.inc"

constexpr char32_t kReplacement = 0xFFFD;

template <size_t N>
bool in_list(const char32_t (&list)[N], char32_t c) {
    return std::binary_search(std::begin(list), std::end(list), c);
}

bool is_cont(unsigned char b, unsigned char lo = 0x80, unsigned char hi = 0xBF) {
    return b >= lo && b <= hi;
}

}  // namespace

std::u32string decode_utf8_replace(std::string_view bytes) {
    // CPython's UTF-8 decoder with errors="replace": a valid lead byte followed by a valid prefix of
    // continuation bytes that is then cut short is one error (one U+FFFD), and decoding goes on at
    // the byte that broke it; any other bad byte is one error by itself.
    std::u32string out;
    out.reserve(bytes.size());
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    const size_t n = bytes.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char b = p[i];
        if (b < 0x80) {
            out.push_back(b);
            ++i;
            continue;
        }
        int need = 0;
        unsigned char lo = 0x80, hi = 0xBF;   // allowed range of the first continuation byte
        char32_t cp = 0;
        if (b >= 0xC2 && b <= 0xDF) {
            need = 1;
            cp = b & 0x1F;
        } else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            cp = b & 0x0F;
            if (b == 0xE0) lo = 0xA0;
            if (b == 0xED) hi = 0x9F;          // (no surrogates)
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            cp = b & 0x07;
            if (b == 0xF0) lo = 0x90;
            if (b == 0xF4) hi = 0x8F;          // (nothing past U+10FFFF)
        } else {
            out.push_back(kReplacement);        // 0x80..0xC1, 0xF5..0xFF
            ++i;
            continue;
        }
        size_t j = i + 1;
        int got = 0;
        bool ok = true;
        while (got < need) {
            if (j >= n || !is_cont(p[j], got == 0 ? lo : 0x80, got == 0 ? hi : 0xBF)) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (p[j] & 0x3F);
            ++j;
            ++got;
        }
        if (ok) {
            out.push_back(cp);
        } else {
            out.push_back(kReplacement);
        }
        i = j;   // (on an error: at the byte that broke the sequence)
    }
    return out;
}

bool valid_utf8(std::string_view bytes) {
    const auto text = decode_utf8_replace(bytes);
    if (text.find(kReplacement) == std::u32string::npos) {
        return true;
    }
    // A real U+FFFD in the text is fine: check it re-encodes to the same bytes.
    return to_utf8(text) == bytes;
}

std::u32string to_u32(std::string_view utf8) {
    return decode_utf8_replace(utf8);
}

std::string to_utf8(std::u32string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char32_t c : text) {
        if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) {
            c = kReplacement;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

bool isspace(char32_t c) {
    return in_list(kPySpace, c);
}

bool is_line_break(char32_t c) {
    return in_list(kPyLineBreaks, c);
}

bool isprintable(char32_t c) {
    const auto it = std::upper_bound(std::begin(kPyNonPrintable), std::end(kPyNonPrintable), c,
                                     [](char32_t v, const PyRange& r) { return v < r.lo; });
    if (it == std::begin(kPyNonPrintable)) {
        return true;
    }
    const PyRange& r = *std::prev(it);
    return !(c >= r.lo && c <= r.hi);
}

int digit_value(char32_t c) {
    // Every block of decimal digits runs zero..nine from one of kPyDigitZeros.
    const auto it = std::upper_bound(std::begin(kPyDigitZeros), std::end(kPyDigitZeros), c);
    if (it == std::begin(kPyDigitZeros)) {
        return -1;
    }
    const char32_t zero = *std::prev(it);
    return c - zero <= 9 ? static_cast<int>(c - zero) : -1;
}

std::u32string strip(std::u32string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace(s[a])) ++a;
    while (b > a && isspace(s[b - 1])) --b;
    return std::u32string(s.substr(a, b - a));
}

std::vector<std::u32string> splitlines(std::u32string_view s) {
    std::vector<std::u32string> out;
    size_t start = 0, i = 0;
    while (i < s.size()) {
        if (is_line_break(s[i])) {
            out.emplace_back(s.substr(start, i - start));
            if (s[i] == U'\r' && i + 1 < s.size() && s[i + 1] == U'\n') {
                ++i;
            }
            start = ++i;
        } else {
            ++i;
        }
    }
    if (start < s.size()) {
        out.emplace_back(s.substr(start));
    }
    return out;
}

size_t length(std::string_view utf8) {
    return to_u32(utf8).size();
}

std::string truncate(std::string_view utf8, size_t n) {
    const auto t = to_u32(utf8);
    if (t.size() <= n) {
        return std::string(utf8);
    }
    return to_utf8(std::u32string_view(t).substr(0, n));
}

std::u32string lower(std::u32string_view s) {
    std::u32string out;
    out.reserve(s.size());
    for (char32_t c : s) {
        const auto it = std::lower_bound(std::begin(kPyLower), std::end(kPyLower), c,
                                         [](const PyLower& m, char32_t v) { return m.from < v; });
        if (it != std::end(kPyLower) && it->from == c) {
            for (char32_t t : it->to)
                if (t) out.push_back(t);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string lower(std::string_view utf8) {
    return to_utf8(lower(to_u32(utf8)));
}

bool re_ieq(char32_t c, char p) {
    const char32_t pl = (p >= 'A' && p <= 'Z') ? static_cast<char32_t>(p - 'A' + 'a') : static_cast<char32_t>(p);
    if (pl < U'a' || pl > U'z') return c == static_cast<char32_t>(p);
    if (c == pl || c == pl - 32) return true;
    for (const auto& f : kPyReFold)
        if (f.letter == static_cast<char>(pl) && f.other == c) return true;
    return false;
}

bool re_startswith_ci(std::u32string_view text, std::string_view literal) {
    if (text.size() < literal.size()) return false;
    for (size_t i = 0; i < literal.size(); ++i)
        if (!re_ieq(text[i], literal[i])) return false;
    return true;
}

bool re_contains_ci(std::u32string_view text, std::string_view literal) {
    if (literal.empty()) return true;
    for (size_t i = 0; i + literal.size() <= text.size(); ++i)
        if (re_startswith_ci(text.substr(i), literal)) return true;
    return false;
}

std::string float_repr(double v) {
    if (std::isnan(v)) return "nan";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    // The shortest digits that read back as the same double, then laid out the way Python's
    // float.__repr__ does: plain between 1e-4 and 1e16, else d.ddde+XX (at least two exponent digits).
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific);
    std::string sci(buf, res.ptr);                 // e.g. "-1.2345e+03"
    bool neg = false;
    size_t pos = 0;
    if (sci[0] == '-') {
        neg = true;
        pos = 1;
    }
    const size_t e = sci.find('e');
    std::string digits;
    for (size_t k = pos; k < e; ++k) {
        if (sci[k] != '.') digits.push_back(sci[k]);
    }
    const int exp = std::stoi(sci.substr(e + 1));
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    if (digits == "0") {
        return neg ? "-0.0" : "0.0";
    }
    std::string out = neg ? "-" : "";
    const int nd = static_cast<int>(digits.size());
    if (exp >= -4 && exp < 16) {
        if (exp < 0) {
            out += "0.";
            out.append(static_cast<size_t>(-exp - 1), '0');
            out += digits;
        } else if (exp + 1 >= nd) {
            out += digits;
            out.append(static_cast<size_t>(exp + 1 - nd), '0');
            out += ".0";
        } else {
            out += digits.substr(0, static_cast<size_t>(exp + 1));
            out += '.';
            out += digits.substr(static_cast<size_t>(exp + 1));
        }
    } else {
        out += digits[0];
        if (nd > 1) {
            out += '.';
            out += digits.substr(1);
        }
        char eb[16];
        std::snprintf(eb, sizeof eb, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        out += eb;
    }
    return out;
}

std::string repr(std::string_view utf8_text) {
    const auto t = to_u32(utf8_text);
    const bool has_single = t.find(U'\'') != std::u32string::npos;
    const bool has_double = t.find(U'"') != std::u32string::npos;
    const char32_t quote = (has_single && !has_double) ? U'"' : U'\'';
    std::u32string out;
    out.push_back(quote);
    char buf[16];
    for (char32_t c : t) {
        if (c == quote || c == U'\\') {
            out.push_back(U'\\');
            out.push_back(c);
        } else if (c == U'\t') {
            out += U"\\t";
        } else if (c == U'\n') {
            out += U"\\n";
        } else if (c == U'\r') {
            out += U"\\r";
        } else if (c < 0x20 || c == 0x7F) {
            std::snprintf(buf, sizeof buf, "\\x%02x", static_cast<unsigned>(c));
            out += to_u32(buf);
        } else if (c < 0x7F) {
            out.push_back(c);
        } else if (!isprintable(c)) {
            if (c <= 0xFF) std::snprintf(buf, sizeof buf, "\\x%02x", static_cast<unsigned>(c));
            else if (c <= 0xFFFF) std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
            else std::snprintf(buf, sizeof buf, "\\U%08x", static_cast<unsigned>(c));
            out += to_u32(buf);
        } else {
            out.push_back(c);
        }
    }
    out.push_back(quote);
    return to_utf8(out);
}

std::string repr(const Json& v) {
    switch (v.type()) {
        case Json::value_t::string:
            return repr(std::string_view(v.get_ref<const std::string&>()));
        case Json::value_t::array: {
            std::string s = "[";
            bool first = true;
            for (const auto& x : v) {
                if (!first) s += ", ";
                first = false;
                s += repr(x);
            }
            return s + "]";
        }
        case Json::value_t::object: {
            std::string s = "{";
            bool first = true;
            for (const auto& [k, x] : v.items()) {
                if (!first) s += ", ";
                first = false;
                s += repr(std::string_view(k));
                s += ": ";
                s += repr(x);
            }
            return s + "}";
        }
        default:
            return str(v);
    }
}

std::string str(const Json& v) {
    switch (v.type()) {
        case Json::value_t::null:
            return "None";
        case Json::value_t::boolean:
            return v.get<bool>() ? "True" : "False";
        case Json::value_t::number_integer:
            return std::to_string(v.get<std::int64_t>());
        case Json::value_t::number_unsigned:
            return std::to_string(v.get<std::uint64_t>());
        case Json::value_t::number_float:
            return float_repr(v.get<double>());
        case Json::value_t::string:
            return v.get<std::string>();
        default:
            return repr(v);
    }
}

bool truthy(const Json& v) {
    switch (v.type()) {
        case Json::value_t::null:
            return false;
        case Json::value_t::boolean:
            return v.get<bool>();
        case Json::value_t::number_integer:
            return v.get<std::int64_t>() != 0;
        case Json::value_t::number_unsigned:
            return v.get<std::uint64_t>() != 0;
        case Json::value_t::number_float:
            return v.get<double>() != 0.0;   // (nan is true in Python too)
        case Json::value_t::string:
            return !v.get_ref<const std::string&>().empty();   // (nlohmann's empty() is never true for a string)
        case Json::value_t::array:
        case Json::value_t::object:
            return !v.empty();
        default:
            return false;
    }
}

}  // namespace orbit::py
