#pragma once
// Shared by clean_engine.cpp (places, options, the actions) and clean_catalogue.cpp (the categories).
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "orbit/clean_engine.h"
#include "orbit/json.h"

namespace orbit::clean::detail {

// ---- SQLite (Windows' own winsqlite3) -------------------------------------------------------------
struct Db {
    void* h = nullptr;   // sqlite3*
    std::string error;
    Db() = default;
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;
    ~Db();
    bool open(const std::wstring& path, bool write);
    bool has_table(const std::string& name);
    std::optional<std::int64_t> count(const std::string& sql);   // nullopt: couldn't read (in use)
    bool exec(const std::string& sql);
    std::vector<std::pair<std::string, std::int64_t>> group_count(const std::string& sql);
    std::int64_t changes();
};
std::string sql_quote(const std::string& s);   // 'it''s'

// ---- registry ---------------------------------------------------------------------------------------
// Opens a key given as "HKCU\..." or "HKLM\..." (after map_key). Null when missing.
HKEY open_key(const std::wstring& key, REGSAM access);
std::int64_t value_count(const std::wstring& key);
std::int64_t subkey_count(const std::wstring& key);
bool value_exists(const std::wstring& key, const std::wstring& name);

// ---- files ------------------------------------------------------------------------------------------
// Files (never links) in dir matching a wildcard pattern ("*.log"), optionally in subfolders.
std::vector<std::wstring> match_files(const std::wstring& dir, const std::wstring& pattern, bool subfolders,
                                      const std::atomic<bool>* cancel = nullptr);
std::int64_t file_size(const std::wstring& path);   // -1 when missing
bool real_dir(const std::wstring& path);            // a folder, not a link or junction
std::vector<std::wstring> subdirs(const std::wstring& dir);   // real folders in dir, sorted

// The measuring half of a "files" item: bytes and files under paths (skipping excluded ones),
// files older than min_age only. Null when there's nothing to clean.
Json files_item(const std::string& label, const std::vector<std::wstring>& paths, const std::wstring& root,
                double min_age, bool rmdir, const Options& o);

// The running scan's Stop flag (set by clean::scan for its thread): measuring walks give up when set.
extern thread_local const std::atomic<bool>* t_cancel;
inline bool cancelled() { return t_cancel && t_cancel->load(); }

std::wstring u16(const std::string& s);
std::string u8(const std::wstring& s);
std::wstring lower(const std::wstring& s);
std::vector<std::string> running();   // lower-case exe names (empty in test places)

}  // namespace orbit::clean::detail
