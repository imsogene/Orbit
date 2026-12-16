#pragma once
// Analyze: where a drive's space went (native/OPTIMIZE_ENGINE_PLAN.md §1), better than
// pdu_core.analyze_tree:
//   - several threads walk the folders at once, each folder read in one call that gives every
//     file's size, size on disk and file ID;
//   - a file with several hard links counts once (WinSxS and System32 share most of their files);
//   - on an NTFS drive, run as administrator, the Master File Table is read directly instead
//     (a whole drive in seconds), with the walk as the fallback.
// Like Python: links and junctions are not followed; each folder keeps its 40 largest files.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace orbit::analyze {

inline constexpr size_t kKeepFiles = 40;

struct File {
    std::uint64_t size = 0;      // as the file reports it
    std::wstring name;
};

struct Node {
    std::wstring name;
    std::uint32_t parent = UINT32_MAX;   // UINT32_MAX: the root
    std::uint64_t size = 0;              // everything under it (bytes, as files report them)
    std::uint64_t alloc = 0;             // the same, on disk (clusters actually used)
    std::uint64_t nfiles = 0;            // files directly in it
    std::uint64_t all_files = 0;         // files under it
    bool denied = false;                 // couldn't be read
    std::vector<std::uint32_t> kids;     // biggest first, once the scan is done
    std::vector<File> files;             // its largest files, biggest first (at most kKeepFiles)
};

struct Big {
    std::uint64_t size = 0;
    std::uint32_t node = 0;              // the folder it's in
    std::wstring name;
};

struct TypeStat {
    std::uint64_t files = 0, size = 0;
};

struct Tree {
    std::wstring root;                   // "C:\\"
    std::vector<Node> nodes;             // nodes[0] is the root
    std::uint64_t files = 0, size = 0, alloc = 0;
    std::uint64_t hardlinks = 0;         // extra links not counted again
    std::uint64_t hardlink_bytes = 0;
    std::vector<Big> largest;            // the largest files anywhere, biggest first (at most 200)
    std::map<std::string, TypeStat> types;   // file_type() -> totals
    std::string method;                  // "walk" | "mft"
    double seconds = 0;
};

// progress(files, bytes, the folder being read)
using Progress = std::function<void(std::uint64_t, std::uint64_t, const std::wstring&)>;

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("Stopped") {}
};

// The whole tree under root. try_mft: read the Master File Table when root is an NTFS drive's root
// and this process may (administrator); otherwise, or when that fails, walk. Throws Cancelled.
std::shared_ptr<Tree> scan(const std::wstring& root, const std::atomic<bool>* cancel, const Progress& progress,
                           bool try_mft = true);
std::shared_ptr<Tree> walk(const std::wstring& root, const std::atomic<bool>* cancel, const Progress& progress,
                           unsigned threads = 0);
// Throws std::runtime_error when the MFT can't be read (not NTFS, not administrator, ...).
std::shared_ptr<Tree> read_mft(const std::wstring& drive_root, const std::atomic<bool>* cancel, const Progress& progress);

std::wstring path_of(const Tree& t, std::uint32_t node);
// "Videos", "Pictures", "Music", "Documents", "Archives", "Disk images", "Programs", "Code",
// "Games and data" ..., or "Other", from the file name's extension.
std::string file_type(const std::wstring& name);

// After a folder or file went to the Recycle Bin: take its size off the folders above it.
void remove_node(Tree& t, std::uint32_t node);
void remove_file(Tree& t, std::uint32_t node, const std::wstring& name);

// ---- the MFT record parser (pure, for tests) ----
struct MftRecord {
    bool in_use = false, directory = false, base = true;
    std::uint64_t base_ref = 0;          // the base record of an extension record
    std::uint32_t reparse_tag = 0;
    std::uint64_t size = 0, alloc = 0;   // the unnamed data stream (has_data)
    bool has_data = false;
    struct Name {
        std::uint64_t parent = 0;        // record number
        std::wstring name;
    };
    std::vector<Name> names;             // Win32 / POSIX names (not the short DOS ones)
    std::vector<std::uint64_t> list_refs;   // records an attribute list points to (when not resident here)
};
// One FILE record (its update-sequence fixups applied in place). False when it isn't a valid record.
bool parse_mft_record(std::uint8_t* rec, std::uint32_t size, std::uint32_t sector, MftRecord& out);

}  // namespace orbit::analyze
