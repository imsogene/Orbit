#pragma once
// Small Windows helpers shared by the Apps engines.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace orbit::win {

// This thread joins COM's multithreaded apartment once and stays (a thread already in an apartment
// keeps it). Call before any COM use on a worker thread.
void com_thread();

std::string sha1_hex(const std::string& bytes);   // lower-case hex
// A file's hash in lower-case hex ("SHA1", "SHA256", "SHA512"); "" when it can't be read.
std::string file_hash_hex(const std::wstring& path, const wchar_t* algorithm);

// The registry, with the test prefix rule the engines share: prefix "" = the real key; else
// HKCU\<prefix>\<sub> for HKCU and HKCU\<prefix>\HKLM\<sub> for HKLM.
struct RegValue {
    std::uint32_t type = 0;
    std::vector<std::uint8_t> data;
};
std::wstring reg_path(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix);   // "HKCU\\..."
std::vector<std::pair<std::wstring, RegValue>> reg_values(const std::wstring& hive, const std::wstring& sub,
                                                          const std::wstring& prefix);
std::vector<std::wstring> reg_subkeys(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix);
std::optional<RegValue> reg_get(const std::wstring& hive, const std::wstring& sub, const std::wstring& name,
                                const std::wstring& prefix);
bool reg_key_exists(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix);
// Writes (creating the key); returns the Win32 error (0 = done).
long reg_set(const std::wstring& hive, const std::wstring& sub, const std::wstring& name, std::uint32_t type,
             const std::vector<std::uint8_t>& data, const std::wstring& prefix);
long reg_delete_value(const std::wstring& hive, const std::wstring& sub, const std::wstring& name,
                      const std::wstring& prefix);
std::wstring reg_string(const RegValue& v);   // REG_SZ / REG_EXPAND_SZ text (unexpanded), else ""

// One value as a .reg file that `reg import` puts back (UTF-16 with BOM, like regedit's exports).
bool write_reg_file(const std::wstring& file, const std::wstring& key_path_long, const std::wstring& name,
                    const RegValue& v);
// "HKCU\\X" -> "HKEY_CURRENT_USER\\X" (and HKLM).
std::wstring long_hive(const std::wstring& key);

// Backups\ beside the settings (temp\Backups without a settings folder), created if needed, and a
// file name there: "<yyyymmdd-hhmmss-ms>_<safe name><ext>".
std::wstring backup_file(const std::wstring& name, const std::wstring& ext);

// A file's version-resource string ("CompanyName", "ProductVersion", "FileVersion") or "".
std::wstring file_version_string(const std::wstring& path, const wchar_t* field);
// The fixed file version (major, minor, build, revision), if the file has one.
std::optional<std::vector<std::uint32_t>> file_version(const std::wstring& path);

bool is_admin();

// An icon as size x size 32-bit BGRA, premultiplied (empty when it can't be read): from an .exe /
// .dll / .ico (index: position, or -resource id) or a picture file (.png &c, scaled to fit).
std::vector<std::uint8_t> icon_bgra(const std::wstring& path, int index, int size);

}  // namespace orbit::win
