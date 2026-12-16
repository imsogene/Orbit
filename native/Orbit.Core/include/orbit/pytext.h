#pragma once
// Text handled exactly the way the Python app handled it (Python 3.14): string lengths count code
// points, whitespace / line breaks / digits are Python's Unicode classes, UTF-8 errors are replaced
// the way bytes.decode("utf-8", "replace") does. Generated tables: src/py_unicode_tables.inc.
#include <string>
#include <string_view>
#include <vector>

#include "orbit/json.h"

namespace orbit::py {

// bytes.decode("utf-8", "replace"): each maximal invalid sequence becomes one U+FFFD.
std::u32string decode_utf8_replace(std::string_view bytes);
// Strict UTF-8 check (what open(..., encoding="utf-8") needs to read a file without error).
bool valid_utf8(std::string_view bytes);
std::u32string to_u32(std::string_view utf8);   // valid UTF-8 in (invalid sequences become U+FFFD)
std::string to_utf8(std::u32string_view text);   // lone surrogates are written as U+FFFD

bool isspace(char32_t c);          // str.isspace() and re's \s
bool is_line_break(char32_t c);    // what str.splitlines() splits on
bool isprintable(char32_t c);      // str.isprintable()
int digit_value(char32_t c);       // re's \d (category Nd): its value 0..9, or -1

std::u32string strip(std::u32string_view s);                       // str.strip()
std::vector<std::u32string> splitlines(std::u32string_view s);      // str.splitlines() (no ends)
std::string truncate(std::string_view utf8, size_t n);             // s[:n] for a UTF-8 string
size_t length(std::string_view utf8);                               // len(s)

std::u32string lower(std::u32string_view s);                       // str.lower() (Unicode, can grow)
std::string lower(std::string_view utf8);
// Does c match the ASCII character p under re.IGNORECASE? (letters also match their other case and
// Python's extra Unicode equivalents: i/İ/ı, k/K (Kelvin), s/ſ)
bool re_ieq(char32_t c, char p);
// re.search(literal, text, re.I) for a plain ASCII literal (no special characters).
bool re_contains_ci(std::u32string_view text, std::string_view literal);
bool re_startswith_ci(std::u32string_view text, std::string_view literal);

// Python's repr() of a float (shortest round-trip: 1.0, 0.1, 1e+16, 1.5e-05, nan, inf).
std::string float_repr(double v);
// Python's str() / repr() of a value json.load produced (None, True, 1, 1.5, 'text', [..], {..}).
std::string str(const Json& v);
std::string repr(const Json& v);
std::string repr(std::string_view utf8_text);
// Python truthiness of a json.load value (0, 0.0, "", [], {}, None and False are false).
bool truthy(const Json& v);

}  // namespace orbit::py
