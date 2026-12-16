// Port of pdu_core's history functions. As in Python, history.json is read with encoding="utf-8"
// (not "utf-8-sig"), so a file starting with a byte order mark reads as no history.
#include "orbit/history.h"

#include <windows.h>

#include <fstream>
#include <iterator>
#include <mutex>

#include "orbit/app_info.h"
#include "orbit/pytext.h"
#include "orbit/settings.h"

namespace orbit {
namespace {

std::mutex g_history_lock;

double num(const Json& v) {
    if (v.is_number_unsigned()) return static_cast<double>(v.get<std::uint64_t>());
    if (v.is_number_integer()) return static_cast<double>(v.get<std::int64_t>());
    return v.get<double>();
}

}  // namespace

std::filesystem::path history_path() {
    const auto base = settings_path();
    return base ? base->parent_path() / L"history.json" : std::filesystem::path();
}

Json sanitize_history(std::string_view bytes) {
    Json out = Json::array();
    if (!py::valid_utf8(bytes)) return out;
    const auto data = parse_json_like_python(bytes);
    if (!data || !data->is_array()) return out;
    for (const auto& h : *data) {
        if (!h.is_object()) continue;
        const auto t = h.find("t");
        const auto title = h.find("title");
        if (t == h.end() || !t->is_number() || !std::isfinite(num(*t))) continue;
        if (title == h.end() || !title->is_string()) continue;
        Json e = Json::object();
        e["t"] = num(*t);
        e["title"] = py::truncate(title->get_ref<const std::string&>(), 300);
        const auto detail = h.find("detail");
        e["detail"] = py::truncate(detail == h.end() ? std::string() : py::str(*detail), 600);
        const auto kind = h.find("kind");
        e["kind"] = py::truncate(kind == h.end() ? std::string("other") : py::str(*kind), 20);
        const auto undo = h.find("undo");
        e["undo"] = (undo != h.end() && undo->is_object()) ? *undo : Json();
        const auto undone = h.find("undone");
        e["undone"] = undone != h.end() && py::truthy(*undone);
        out.push_back(std::move(e));
    }
    if (out.size() > kHistoryMax) {
        out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(out.size() - kHistoryMax));
    }
    return out;
}

Json load_history_from(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return Json::array();
    const std::string bytes(std::istreambuf_iterator<char>(in), {});
    return sanitize_history(bytes);
}

Json load_history() {
    const auto p = history_path();
    return p.empty() ? Json::array() : load_history_from(p);
}

bool save_history_to(const std::filesystem::path& file, const Json& items) {
    Json keep = items;
    if (keep.is_array() && keep.size() > kHistoryMax) {
        keep.erase(keep.begin(), keep.begin() + static_cast<std::ptrdiff_t>(keep.size() - kHistoryMax));
    }
    return save_settings_to(file, keep);   // (the same safe write: temporary file, then swapped in)
}

void add_history(const std::string& title, const std::string& detail, const std::string& kind, const Json& undo) {
    std::lock_guard lock(g_history_lock);
    const auto p = history_path();
    if (p.empty()) return;
    Json items = load_history_from(p);
    Json e = Json::object();
    e["t"] = unix_now();
    e["title"] = title;
    e["detail"] = detail;
    e["kind"] = kind;
    e["undo"] = undo.is_object() ? undo : Json();
    e["undone"] = false;
    items.push_back(std::move(e));
    save_history_to(p, items);
}

void mark_history_undone(double t) {
    std::lock_guard lock(g_history_lock);
    const auto p = history_path();
    if (p.empty()) return;
    Json items = load_history_from(p);
    for (auto& h : items) {
        if (h["t"].get<double>() == t) h["undone"] = true;
    }
    save_history_to(p, items);
}

}  // namespace orbit
