#pragma once
// Reading zip files (Python's zipfile, for Intel's driver catalog and packages): stored and deflated
// entries, CRC-checked. No zip64, no encryption (both refused with an error).
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace orbit::zip {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Raw DEFLATE data (RFC 1951) -> its bytes. Throws Error when damaged or past limit bytes.
std::string inflate(std::string_view data, size_t limit = size_t(1) << 30);

std::uint32_t crc32(std::string_view data);

struct Entry {
    std::string name;            // as stored ('/' separators)
    std::uint16_t method = 0;    // 0 stored, 8 deflated
    std::uint16_t flags = 0;
    std::uint32_t crc = 0;
    std::uint64_t packed = 0, size = 0;
    std::uint64_t offset = 0;    // of its local header
};

// The central directory. Throws Error when it isn't a zip.
std::vector<Entry> entries(std::string_view zip);
// One entry's bytes, checked against its CRC. Throws Error.
std::string read(std::string_view zip, const Entry& e);
std::string read(std::string_view zip, const std::string& name);   // Error when missing

// Unpack everything into folder (created). Refuses, before writing anything, an entry whose path
// would land outside the folder. Throws Error.
void extract(std::string_view zip, const std::wstring& folder);

}  // namespace orbit::zip
