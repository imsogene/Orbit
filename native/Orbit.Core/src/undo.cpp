#include "orbit/undo.h"

#include "orbit/drivers.h"

#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/process.h"
#include "orbit/startup.h"
#include "orbit/tasks.h"

#include <windows.h>

#include <filesystem>
#include <fstream>

namespace orbit {

std::string undo_label(const std::string& kind) {
    static const std::pair<const char*, const char*> labels[] = {
        {"startup", "Switch it back"},
        {"delay", "Put the old start back"},
        {"recycle", "Restore from Recycle Bin"},
        {"recycle_many", "Restore them from the Recycle Bin"},
        {"reg", "Restore the registry key"},
        {"unskip", "Offer that version again"},
        {"plan", "Put the old schedule back"},
        {"power", "Cancel it"},
        {"restore", "Open System Restore"},
        {"driver", "Roll back the driver"},
        {"task", "Put the task back"},
        {"wu_hide", "Offer it again"},
    };
    for (const auto& [k, v] : labels)
        if (kind == k) return v;
    return "Undo";
}

bool undo_supported(const std::string& kind) {
    return kind == "recycle" || kind == "recycle_many" || kind == "reg" || kind == "startup" || kind == "delay" ||
           kind == "task" || kind == "driver" || kind == "wu_hide";
}

namespace {
std::string str_of(const Json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null()) return "None";
    return v.dump();
}
}  // namespace

std::pair<bool, std::string> undo_history_worker(const Json& h) {
    const Json u = h.contains("undo") && h["undo"].is_object() ? h["undo"] : Json::object();
    const std::string kind = u.contains("type") && u["type"].is_string() ? u["type"].get<std::string>() : "";
    if (kind == "recycle") {
        return cleaner::restore_from_recycle(fs::wide(u.contains("path") ? str_of(u["path"]) : ""));
    }
    if (kind == "recycle_many") {
        int back = 0;
        std::vector<std::string> failed;
        if (u.contains("paths") && u["paths"].is_array()) {
            for (const auto& p : u["paths"]) {
                const std::string path = str_of(p);
                auto [ok, msg] = cleaner::restore_from_recycle(fs::wide(path));
                if (ok)
                    ++back;
                else
                    failed.push_back(fs::utf8(fs::basename(fs::wide(path))) + ": " + msg);
            }
        }
        if (!back) return {false, failed.empty() ? "Nothing to put back." : failed[0]};
        std::string msg = "Put back " + std::to_string(back) + " item" + (back != 1 ? "s" : "");
        if (!failed.empty()) msg += "; " + std::to_string(failed.size()) + " couldn't be";
        return {true, msg};
    }
    if (kind == "reg") {   // a .reg backup made before the key was changed
        const std::string file = u.contains("file") ? str_of(u["file"]) : "";
        if (file.empty() || ::GetFileAttributesW(fs::wide(file).c_str()) == INVALID_FILE_ATTRIBUTES) return {false, "The backup file is gone."};
        try {
            const auto r = run_cmd({"reg", "import", file}, std::chrono::seconds(60));
            if (r.exit_code == 0) return {true, "Registry key restored."};
            std::string why = r.err.empty() ? r.out : r.err;
            while (!why.empty() && (why.back() == '\n' || why.back() == '\r' || why.back() == ' ')) why.pop_back();
            return {false, why.substr(0, 300)};
        } catch (const std::exception& e) {
            return {false, e.what()};
        }
    }
    if (kind == "startup" || kind == "delay") {   // a startup entry switched, or its start delayed
        try {
            Json e = startup::find(u.contains("id") ? str_of(u["id"]) : "");
            if (e.is_null()) return {false, "That startup entry no longer exists."};
            if (kind == "startup") {
                startup::set_enabled(e, u.contains("enabled") && u["enabled"].is_boolean() && u["enabled"].get<bool>());
            } else {
                const int secs = u.contains("prev") && u["prev"].is_number_integer() ? u["prev"].get<int>() : 0;
                startup::set_delay(e, secs);
                if (!secs) startup::set_enabled(e, true);
            }
            return {true, "Done."};
        } catch (const std::exception& ex) {
            return {false, std::string(ex.what()) == "admin" ? "That needs administrator rights." : ex.what()};
        }
    }
    if (kind == "task") {   // a scheduled task removed with a leftover, saved as XML first
        const std::wstring file = fs::wide(u.contains("file") ? str_of(u["file"]) : "");
        std::ifstream f(std::filesystem::path(file), std::ios::binary);
        if (!f) return {false, "The backup file is gone."};
        std::string raw((std::istreambuf_iterator<char>(f)), {});
        if (raw.size() < 2) return {false, "The backup file is empty."};
        std::wstring xml(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2);   // (UTF-16 after its BOM)
        try {
            tasks::register_task(fs::wide(u.contains("path") ? str_of(u["path"]) : ""), xml);
            return {true, "Task restored."};
        } catch (const std::exception& ex) {
            return {false, std::string(ex.what()) == "admin" ? "That needs administrator rights." : ex.what()};
        }
    }
    if (kind == "driver") {   // drivers replaced after a backup: put the old ones back (Device Manager's Roll Back)
        return drivers::rollback_drivers(u.contains("backups") ? u["backups"] : Json::array());
    }
    if (kind == "wu_hide") {   // updates hidden in Windows Update: offer them again
        int back = 0;
        std::string why;
        for (const auto& id : u.contains("ids") && u["ids"].is_array() ? u["ids"] : Json::array()) {
            try {
                drivers::wu().set_hidden(str_of(id), false);
                ++back;
            } catch (const std::exception& ex) {
                if (why.empty()) why = std::string(ex.what()) == "admin" ? "That needs administrator rights." : ex.what();
            }
        }
        if (!back) return {false, why.empty() ? "Nothing to offer again." : why};
        return {true, "Windows Update offers " + std::to_string(back) + " update" + (back != 1 ? "s" : "") + " again."};
    }
    return {false, "This change can't be undone from here."};
}

Json last_undoable(const Json& history) {
    if (!history.is_array()) return Json();
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        const Json& x = *it;
        if (!x.contains("undo") || !x["undo"].is_object() || x["undo"].empty()) continue;
        if (x.value("undone", false)) continue;
        if (x["undo"].contains("type") && (x["undo"]["type"] == "restore" || x["undo"]["type"] == "power")) continue;   // (Disarm undoes a schedule)
        return x;
    }
    return Json();
}

}  // namespace orbit
