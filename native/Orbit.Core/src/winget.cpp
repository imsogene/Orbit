// Port of pdu_core.parse_winget_table / vkey / make_row. Text is handled as code points (Python str):
// column offsets, \s, \S, strip() and splitlines() all follow Python's rules (pytext).
#include "orbit/winget.h"

#include <algorithm>

#include "orbit/pytext.h"

namespace orbit {
namespace {

using py::isspace;

// re.fullmatch(r"\s*-{5,}\s*", line)
bool is_rule(const std::u32string& line) {
    size_t i = 0;
    while (i < line.size() && isspace(line[i])) ++i;
    size_t dashes = 0;
    while (i < line.size() && line[i] == U'-') {
        ++i;
        ++dashes;
    }
    while (i < line.size() && isspace(line[i])) ++i;
    return dashes >= 5 && i == line.size();
}

// The start of every match of r"\S+(?: \S+)*": runs of words separated by single spaces.
std::vector<size_t> column_starts(const std::u32string& header) {
    std::vector<size_t> cols;
    size_t i = 0;
    while (i < header.size()) {
        if (isspace(header[i])) {
            ++i;
            continue;
        }
        cols.push_back(i);
        while (i < header.size() && !isspace(header[i])) ++i;              // \S+
        while (i + 1 < header.size() && header[i] == U' ' && !isspace(header[i + 1])) {   // ( \S+)*
            ++i;
            while (i < header.size() && !isspace(header[i])) ++i;
        }
    }
    return cols;
}

std::u32string slice(const std::u32string& s, size_t a, size_t b) {
    if (a >= s.size()) return {};
    return s.substr(a, (std::min)(b, s.size()) - a);
}

// re.sub(r"^[<>~]\s*", "", s)
std::u32string drop_marker(const std::u32string& s) {
    if (s.empty() || (s[0] != U'<' && s[0] != U'>' && s[0] != U'~')) return s;
    size_t i = 1;
    while (i < s.size() && isspace(s[i])) ++i;
    return s.substr(i);
}

}  // namespace

WingetTable parse_winget_table(std::string_view text, size_t min_cols) {
    WingetTable out;
    const auto lines = py::splitlines(py::to_u32(text));   // (also splits on the \r of winget's spinner)
    int table_no = 0;
    size_t i = 0;
    while (i < lines.size()) {
        if (i > 0 && is_rule(lines[i])) {
            const auto cols = column_starts(lines[i - 1]);
            if (cols.size() >= min_cols) {
                out.saw_table = true;
                size_t j = i + 1;
                while (j < lines.size() && !py::strip(lines[j]).empty()) {
                    const auto& line = lines[j];
                    // A real row lines up with the header; a summary sentence such as
                    // "3 upgrades available." does not, and ends the table.
                    bool misaligned = line.size() <= cols[1];
                    for (size_t c = 1; c < cols.size() && !misaligned; ++c) {
                        if (line.size() > cols[c] && line[cols[c] - 1] != U' ') misaligned = true;
                    }
                    if (misaligned) break;
                    std::vector<std::u32string> f;
                    for (size_t c = 0; c < cols.size(); ++c) {
                        const size_t end = c + 1 < cols.size() ? cols[c + 1] : std::u32string::npos;
                        f.push_back(py::strip(slice(line, cols[c], end)));
                    }
                    if (f.size() >= min_cols && !f[1].empty()) {
                        WingetItem it;
                        it.name = py::to_utf8(f[0]);
                        it.id = py::to_utf8(f[1]);
                        it.installed = py::to_utf8(drop_marker(f[2]));
                        it.available = f.size() > 3 ? py::to_utf8(f[3]) : "";
                        it.source = f.size() > 4 ? py::to_utf8(f[4]) : "";
                        it.explicit_ = table_no >= 1;
                        it.truncated = f[0].find(U'\u2026') != std::u32string::npos ||
                                       f[1].find(U'\u2026') != std::u32string::npos;
                        out.items.push_back(std::move(it));
                    }
                    ++j;
                }
                ++table_no;
                i = j;
                continue;
            }
        }
        ++i;
    }
    return out;
}

bool operator<(const VersionKey& a, const VersionKey& b) {
    const size_t n = (std::min)(a.parts.size(), b.parts.size());
    for (size_t k = 0; k < n; ++k) {
        const auto& x = a.parts[k];
        const auto& y = b.parts[k];
        if (x.size() != y.size()) return x.size() < y.size();   // (no leading zeros: longer is bigger)
        if (x != y) return x < y;
    }
    return a.parts.size() < b.parts.size();
}

VersionKey vkey(std::string_view version, size_t n) {
    const auto text = py::to_u32(version);
    const auto head = text.substr(0, text.find(U'-'));           // (v or "").split("-")[0]
    VersionKey k;
    size_t i = 0;
    while (i < head.size() && k.parts.size() < n) {
        if (py::digit_value(head[i]) < 0) {
            ++i;
            continue;
        }
        std::string digits;                                       // int(p): any decimal digits
        while (i < head.size() && py::digit_value(head[i]) >= 0) {
            digits.push_back(static_cast<char>('0' + py::digit_value(head[i])));
            ++i;
        }
        const size_t nz = digits.find_first_not_of('0');
        k.parts.push_back(nz == std::string::npos ? "0" : digits.substr(nz));
    }
    while (k.parts.size() < n) k.parts.push_back("0");
    return k;
}

Json to_json(const WingetItem& it) {
    Json j = Json::object();
    j["name"] = it.name;
    j["id"] = it.id;
    j["installed"] = it.installed;
    j["available"] = it.available;
    j["source"] = it.source;
    j["explicit"] = it.explicit_;
    j["truncated"] = it.truncated;
    return j;
}

Json make_row(const std::string& name, const std::string& installed, const std::string& latest,
              const std::string& status, const std::string& winget_id, const std::string& note, const std::string& url,
              std::optional<bool> selectable, const std::vector<std::string>& cmd) {
    const bool sel = selectable.value_or(!winget_id.empty() && status == "update");
    Json j = Json::object();
    j["name"] = name;
    j["id"] = winget_id;
    j["installed"] = installed.empty() ? "-" : installed;
    j["latest"] = latest.empty() ? "-" : latest;
    j["status"] = status;
    j["note"] = note;
    j["url"] = url;
    j["selectable"] = sel;
    j["cmd"] = cmd.empty() ? Json() : Json(cmd);
    return j;
}

}  // namespace orbit
