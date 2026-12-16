// Command-line modes for tools/parity/check_live.py (it compares the port with the Python app on this
// PC's own files and winget output, without keeping any of it):
//   Orbit.Tests.exe --load-settings <file>        the settings as loaded, as Python's json.dumps writes them
//   Orbit.Tests.exe --load-history <file>
//   Orbit.Tests.exe --parse-winget <file> <cols>  a UTF-8 text file of winget output
#include <cstdio>
#include <fstream>
#include <iterator>
#include <atomic>
#include <string>
#include <vector>

#include "orbit/clean_engine.h"
#include "orbit/cleaner.h"
#include <chrono>
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/junk.h"
#include "orbit/programs.h"
#include "orbit/purge.h"
#include "orbit/settings.h"
#include "orbit/winget.h"

namespace {

orbit::Json fs_op(const std::wstring& op, const orbit::Json& args) {
    auto a = [&](size_t i) { return orbit::fs::wide(args.at(i).get<std::string>()); };
    auto s = [](const std::wstring& w) { return orbit::Json(orbit::fs::utf8(w)); };
    if (op == L"normcase") return s(orbit::fs::normcase(a(0)));
    if (op == L"normpath") return s(orbit::fs::normpath(a(0)));
    if (op == L"split") { auto [h, t] = orbit::fs::split(a(0)); return orbit::Json::array({s(h), s(t)}); }
    if (op == L"splitext") { auto [h, t] = orbit::fs::splitext(a(0)); return orbit::Json::array({s(h), s(t)}); }
    if (op == L"join") return s(orbit::fs::join(a(0), a(1)));
    if (op == L"isabs") return orbit::fs::isabs(a(0));
    if (op == L"abspath") return s(orbit::fs::abspath(a(0)));
    if (op == L"realpath") return s(orbit::fs::realpath(a(0)));
    if (op == L"expandvars") return s(orbit::fs::expandvars(a(0)));
    if (op == L"expanduser") return s(orbit::fs::expanduser(a(0)));
    if (op == L"lower") return s(orbit::fs::py_lower(a(0)));
    if (op == L"isdir") return orbit::fs::isdir(a(0));
    if (op == L"isfile") return orbit::fs::isfile(a(0));
    if (op == L"exists") return orbit::fs::exists(a(0));
    if (op == L"islink") return orbit::fs::islink(a(0));
    if (op == L"isjunction") return orbit::fs::isjunction(a(0));
    if (op == L"gettempdir") return s(orbit::fs::gettempdir());
    if (op == L"installer_kind") return orbit::Json(orbit::purge::installer_kind(a(0), orbit::fs::basename(a(0))));
    if (op == L"scandir") {
        orbit::Json r = orbit::Json::array();
        for (const auto& e : orbit::fs::scandir(a(0)))
            r.push_back(orbit::Json::array({s(e.name), s(e.path), e.is_symlink(), e.is_junction(), e.is_dir(),
                                            static_cast<std::uint64_t>(e.attrs), e.size, e.mtime, e.atime}));
        return r;
    }
    return "unknown op";
}

}  // namespace

int run_tool_mode(int argc, wchar_t** argv, bool& handled) {
    handled = false;
    if (argc < 2) return 0;
    const std::wstring mode = argv[1];
    const bool no_args = mode == L"--temp-roots" || mode == L"--programs" || mode == L"--purge-roots" ||
                         mode == L"--installers" || mode == L"--purge" || mode == L"--clean-scan-times";
    if (!no_args && argc < 3) return 0;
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
    } else if (mode == L"--fs-batch") {
        // --fs-batch <file>: a JSON list of [op, [args...]]; prints the list of results ("error: ..." on OSError)
        std::ifstream in(argv[2], std::ios::binary);
        const auto calls = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        orbit::Json results = orbit::Json::array();
        for (const auto& c : calls) {
            try {
                results.push_back(fs_op(orbit::fs::wide(c[0].get<std::string>()), c[1]));
            } catch (const orbit::fs::OsError&) {
                results.push_back("error");
            }
        }
        out = orbit::dump_json_like_python(results);
    } else if (mode == L"--clean-items") {
        out = orbit::dump_json_like_python(orbit::cleaner::clean_items(orbit::fs::utf8(argv[2])));
    } else if (mode == L"--clean-item" && argc >= 4) {
        std::ifstream in(argv[3], std::ios::binary);
        const auto item = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        out = orbit::dump_json_like_python(orbit::cleaner::clean_item(orbit::fs::utf8(argv[2]), item));
    } else if (mode == L"--walk-clean" && argc >= 5) {
        orbit::Json st = orbit::cleaner::empty_stats();
        orbit::cleaner::walk_clean(argv[2], std::wstring(argv[3]) == L"1", std::stod(argv[4]), st);
        out = orbit::dump_json_like_python(st);
    } else if (mode == L"--clean-scan-times") {   // read-only: how long each Cleanup category takes to scan here
        const orbit::clean::Options o;
        for (const auto& c : orbit::clean::catalogue(o)) {
            const auto t0 = std::chrono::steady_clock::now();
            const orbit::Json items = orbit::clean::scan(c.id, o);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            long long bytes = 0;
            for (const auto& it : items) bytes += it.value("bytes", 0LL);
            out += c.id + "\t" + std::to_string(ms) + " ms\t" + std::to_string(items.size()) + " items\t" + std::to_string(bytes / 1048576) + " MB\n";
        }
    } else if (mode == L"--temp-roots") {
        orbit::Json r = orbit::Json::array();
        for (const auto& p : orbit::cleaner::temp_roots()) r.push_back(orbit::fs::utf8(p));
        out = orbit::dump_json_like_python(r);
    } else if (mode == L"--programs") {
        out = orbit::dump_json_like_python(orbit::programs::read_installed_programs());
    } else if (mode == L"--junk" && argc >= 4) {
        // --junk <programs.json> <now>
        std::ifstream in(argv[2], std::ios::binary);
        const auto progs = orbit::Json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        std::atomic<bool> cancel{false};
        const auto r = orbit::junk::scan(orbit::junk::context(), progs, cancel, [](const std::string&, std::optional<double>) {},
                                         std::stod(argv[3]));
        orbit::Json j = orbit::Json::array({r.items, orbit::Json{{"files", r.files}, {"cancelled", r.cancelled}}});
        out = orbit::dump_json_like_python(j);
    } else if (mode == L"--purge") {
        std::vector<std::wstring> roots;
        for (int i = 2; i < argc; ++i) roots.push_back(argv[i]);
        out = orbit::dump_json_like_python(orbit::purge::find_project_artifacts(roots));
    } else if (mode == L"--purge-roots") {
        orbit::Json r = orbit::Json::array();
        for (const auto& p : orbit::purge::purge_roots()) r.push_back(orbit::fs::utf8(p));
        out = orbit::dump_json_like_python(r);
    } else if (mode == L"--installers") {
        out = orbit::dump_json_like_python(orbit::purge::find_installers());
    } else if (mode == L"--remove-tree") {
        try {
            orbit::purge::remove_tree(argv[2]);
            out = "\"ok\"";
        } catch (const std::exception& e) {
            out = orbit::dump_json_like_python(orbit::Json(std::string("error: ") + e.what()));
        }
    } else if (mode == L"--recycle") {
        try {
            orbit::cleaner::recycle(argv[2]);
            out = "\"ok\"";
        } catch (const std::exception& e) {
            out = orbit::dump_json_like_python(orbit::Json(std::string("error: ") + e.what()));
        }
    } else if (mode == L"--recycle-list") {
        out = orbit::dump_json_like_python(orbit::cleaner::recycle_bin_entries(argv[2]));
    } else if (mode == L"--restore") {
        const auto [ok, msg] = orbit::cleaner::restore_from_recycle(argv[2]);
        out = orbit::dump_json_like_python(orbit::Json::array({ok, msg}));
    } else {
        return 0;
    }
    handled = true;
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
