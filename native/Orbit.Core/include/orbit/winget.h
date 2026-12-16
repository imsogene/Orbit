#pragma once
// winget's text output, read the way the Python app read it (pdu_core.parse_winget_table, vkey,
// make_row). Columns are found from the header line, so other display languages work too.
#include <string>
#include <string_view>
#include <vector>

#include "orbit/json.h"

namespace orbit {

struct WingetItem {
    std::string name, id, installed, available, source;
    bool explicit_ = false;    // from the second table on (winget's "explicit targeting" list)
    bool truncated = false;    // winget cut the name or id short (it ends in …)
};

struct WingetTable {
    std::vector<WingetItem> items;
    bool saw_table = false;    // a table header was found at all
};

// `winget upgrade` / `list` output (min_cols 4), or `search` (min_cols 3: its version lands in
// "installed"). text: UTF-8.
WingetTable parse_winget_table(std::string_view text, size_t min_cols = 4);

// vkey: '8.0.11-rc.1' -> (8, 0, 11, 0): the first n runs of digits before any '-', padded with
// zeros. Each part is kept as decimal digits without leading zeros, so huge numbers compare right.
struct VersionKey {
    std::vector<std::string> parts;
    friend bool operator==(const VersionKey&, const VersionKey&) = default;
    friend bool operator<(const VersionKey& a, const VersionKey& b);
};
VersionKey vkey(std::string_view version, size_t n = 4);

Json to_json(const WingetItem& item);
// make_row: one line in a software tab (status: update | ok | eol | info | unknown | manual).
Json make_row(const std::string& name, const std::string& installed = "", const std::string& latest = "",
              const std::string& status = "info", const std::string& winget_id = "", const std::string& note = "",
              const std::string& url = "", std::optional<bool> selectable = std::nullopt,
              const std::vector<std::string>& cmd = {});

}  // namespace orbit
