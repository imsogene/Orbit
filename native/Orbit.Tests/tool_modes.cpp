// Command-line modes for tools/parity/check_live.py (it compares the port with the Python app on this
// PC's own files and winget output, without keeping any of it):
//   Orbit.Tests.exe --load-settings <file>        the settings as loaded, as Python's json.dumps writes them
//   Orbit.Tests.exe --load-history <file>
//   Orbit.Tests.exe --parse-winget <file> <cols>  a UTF-8 text file of winget output
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "orbit/history.h"
#include "orbit/settings.h"
#include "orbit/winget.h"

int run_tool_mode(int argc, wchar_t** argv, bool& handled) {
    handled = false;
    if (argc < 3) return 0;
    const std::wstring mode = argv[1];
    std::string out;
    if (mode == L"--load-settings") {
        out = orbit::dump_json_like_python(orbit::load_settings_from(argv[2]));
    } else if (mode == L"--load-history") {
        out = orbit::dump_json_like_python(orbit::load_history_from(argv[2]));
    } else if (mode == L"--parse-winget" && argc >= 4) {
        std::ifstream in(argv[2], std::ios::binary);
        const std::string text(std::istreambuf_iterator<char>(in), {});
        const auto r = orbit::parse_winget_table(text, static_cast<size_t>(std::stoi(argv[3])));
        orbit::Json items = orbit::Json::array();
        for (const auto& it : r.items) items.push_back(orbit::to_json(it));
        out = orbit::dump_json_like_python(orbit::Json::array({items, r.saw_table}));
    } else {
        return 0;
    }
    handled = true;
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
