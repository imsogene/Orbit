#pragma once
// Files and paths, the way the Python app saw them (Python 3.14's os, os.path / ntpath, tempfile and
// glob on Windows): scandir's entries and their stat (from the directory listing itself, without
// following links), what counts as a link (a symlink) or a junction, realpath, normcase (Windows'
// invariant lower-casing), normpath, split / splitext / join, gettempdir, one-level glob, and
// sorting by code point. Paths are UTF-16 (Windows' own); names compare as Python compares str.
//
// Every function that Python lets raise OSError throws OsError here.
#include <windows.h>

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace orbit::fs {

struct OsError : std::runtime_error {
    DWORD winerror;
    OsError(DWORD code, const std::string& what) : std::runtime_error(what), winerror(code) {}
};

// A DirEntry from os.scandir: everything comes from the directory listing (FindFirstFile).
struct Entry {
    std::wstring name;        // as listed
    std::wstring path;        // the folder + '\' + name (no '\' added after '\', '/' or ':')
    DWORD attrs = 0;          // st_file_attributes
    DWORD reparse_tag = 0;    // st_reparse_tag (0 when not a reparse point)
    std::uint64_t size = 0;   // st_size (0 for folders)
    double mtime = 0, atime = 0;   // st_mtime / st_atime, exactly as Python computes them

    bool is_symlink() const;  // DirEntry.is_symlink(): a symbolic link (not a junction)
    bool is_junction() const; // DirEntry.is_junction()
    bool is_dir() const;      // DirEntry.is_dir(follow_symlinks=False): a folder that isn't a symlink
    bool is_reparse() const { return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0; }
};

std::vector<Entry> scandir(const std::wstring& dir);          // throws OsError
std::vector<std::wstring> listdir(const std::wstring& dir);   // throws OsError

// os.stat (follows links): size, times, attributes. Throws OsError.
struct Stat {
    std::uint64_t size = 0;
    double mtime = 0, atime = 0;
    DWORD attrs = 0;
};
Stat stat(const std::wstring& path);

bool exists(const std::wstring& path);      // follows links
bool isdir(const std::wstring& path);       // follows links
bool isfile(const std::wstring& path);      // follows links
bool islink(const std::wstring& path);      // a symbolic link itself
bool isjunction(const std::wstring& path);

// ntpath's string functions
struct Root {
    std::wstring drive, root, tail;
};
Root splitroot(const std::wstring& p);
std::pair<std::wstring, std::wstring> split(const std::wstring& p);
std::wstring basename(const std::wstring& p);
std::wstring dirname(const std::wstring& p);
std::pair<std::wstring, std::wstring> splitext(const std::wstring& p);
std::wstring join(const std::wstring& a, const std::wstring& b);
std::wstring join(std::initializer_list<std::wstring> parts);
std::wstring normpath(const std::wstring& p);
std::wstring normcase(const std::wstring& p);   // '/' -> '\', then LCMapStringEx invariant lower-case
bool isabs(const std::wstring& p);
std::wstring abspath(const std::wstring& p);
std::wstring realpath(const std::wstring& p);   // links and junctions resolved; missing parts kept
std::wstring expanduser(const std::wstring& p);
std::wstring expandvars(const std::wstring& p);

std::optional<std::wstring> getenv(const wchar_t* name);   // nullopt when unset (an empty value is "")
std::wstring env_or(const wchar_t* name, const std::wstring& fallback = L"");   // os.environ.get(name, fallback)
std::wstring gettempdir();                                  // tempfile.gettempdir()

// Names in dir matching a one-level glob pattern ('*' and '?'), compared as Windows compares names
// (normcase); names starting with '.' only when the pattern does. In listing order. Never throws.
std::vector<std::wstring> glob_names(const std::wstring& dir, const std::wstring& pattern);
std::wstring glob_escape(const std::wstring& p);   // glob.escape

// Python's str ordering (by code point; UTF-16 order differs for characters above U+FFFF).
bool py_less(const std::wstring& a, const std::wstring& b);
std::wstring py_lower(const std::wstring& s);     // str.lower()

std::string utf8(const std::wstring& w);           // lone surrogates become U+FFFD
std::wstring wide(const std::string& utf8);
double filetime_to_unix(const FILETIME& ft);       // as Python's st_mtime

}  // namespace orbit::fs
