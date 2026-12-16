// Port of pdu_core's junk finder (JUNK_* constants, junk_index .. scan_junk, junk_context). Read-only.
#include "orbit/junk.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <unordered_map>

#include "orbit/cleaner.h"
#include "orbit/fs.h"
#include "orbit/pytext.h"
#include "orbit/settings.h"

#pragma comment(lib, "bcrypt.lib")

namespace orbit::junk {
namespace {

using fs::utf8;
using std::wstring;

constexpr std::uint64_t kLargeMin = 500ull * 1024 * 1024;     // "large" = 500 MB or more
constexpr double kLargeAge = 180 * 86400.0;                    // ...and not touched for 6 months
constexpr double kInstallerAge = 60 * 86400.0;                 // installers older than 60 days
constexpr std::uint64_t kInstallerMin = 1024 * 1024;
constexpr std::uint64_t kCacheMin = 256 * 1024;                // ignore cache folders under 256 KB
constexpr std::uint64_t kNodeMin = 20ull * 1024 * 1024;        // node_modules folders worth mentioning
constexpr std::uint64_t kDupMin = 1024 * 1024;                 // duplicates: files of 1 MB or more...
constexpr std::uint64_t kDupMax = 2ull * 1024 * 1024 * 1024;   // ...and at most 2 GB
constexpr DWORD kOfflineAttrs = 0x1000 | 0x40000 | 0x400000;  // cloud-only placeholder files

const std::set<wstring> kDataDirs = {L"steamapps", L"steamlibrary", L"xboxgames", L"windowsapps", L"epic games", L"riot games",
                                     L"gog games", L"gog galaxy", L"origin games", L"ea games", L"battle.net",
                                     L"ubisoft game launcher", L"wsl", L"docker", L".vagrant.d", L"virtualbox vms", L"hyper-v"};
const std::set<wstring> kOtherRootSkip = {L"program files", L"program files (x86)", L"windows", L"programdata", L"recovery",
                                          L"$windows.~bt", L"$windows.~ws", L"msocache"};
const std::set<wstring> kPrune = {L"system volume information", L"$recycle.bin"};
const std::set<wstring> kRootSkip = {L"windows", L"recovery", L"system volume information", L"$recycle.bin", L"program files",
                                     L"program files (x86)", L"programdata", L"users", L"windows.old", L"perflogs", L"boot",
                                     L"documents and settings", L"$windows.~bt", L"$windows.~ws", L"$winreagent", L"config.msi",
                                     L"msocache", L"efi"};
const std::set<wstring> kInstallerExt = {L".msi", L".msix", L".msixbundle", L".appx", L".appxbundle", L".exe"};
const std::set<std::string> kInstallerStop = {"setup", "install", "installer", "installers", "offline", "full", "web", "stub",
                                              "latest", "release", "final", "windows", "win", "win32", "win64", "amd64", "x64",
                                              "x86", "msi", "exe", "for", "and", "the", "en", "us", "x32", "64bit", "32bit",
                                              "universal", "stable", "client"};
const std::set<wstring> kLargeSafeExt = {L".tmp", L".dmp", L".mdmp", L".hdmp", L".log", L".etl", L".chk", L".old"};
const std::map<wstring, std::string> kLargeNotes = {
    {L".iso", "disc image - fine to delete if you no longer need to install from it"},
    {L".img", "disk image - check before deleting"},
    {L".vhd", "virtual hard disk - may hold a whole virtual machine"},
    {L".vhdx", "virtual hard disk - may hold a whole virtual machine"},
    {L".vmdk", "virtual machine disk - may hold a whole virtual machine"},
    {L".vdi", "virtual machine disk - may hold a whole virtual machine"},
    {L".ova", "virtual machine export - check before deleting"},
    {L".pst", "Outlook mail archive - may be your only copy of old email"},
    {L".ost", "Outlook offline mail cache"},
    {L".wim", "Windows image file - check before deleting"},
    {L".zip", "archive - may be a backup"}, {L".7z", "archive - may be a backup"}, {L".rar", "archive - may be a backup"},
    {L".bak", "backup file - may be your only backup"},
    {L".mp4", "video"}, {L".mkv", "video"}, {L".mov", "video"}, {L".avi", "video"},
};
const std::set<wstring> kSkipNames = {L"pagefile.sys", L"hiberfil.sys", L"swapfile.sys", L"dumpstack.log.tmp"};
const std::set<wstring> kStdProfile = {L"desktop", L"documents", L"downloads", L"music", L"pictures", L"videos", L"appdata",
                                       L"links", L"favorites", L"contacts", L"saved games", L"searches", L"3d objects",
                                       L"application data", L"cookies", L"local settings", L"my documents", L"nethood",
                                       L"printhood", L"recent", L"sendto", L"start menu", L"templates", L"ntuser.dat"};
const std::set<wstring> kSkipAny = {
    L"microsoft", L"microsoft shared", L"windows", L"windowsapps", L"common files", L"packages", L"temp", L"tmp", L"programs",
    L"package cache", L"d3dscache", L"crashdumps", L"history", L"comms", L"connecteddevicesplatform", L"publishers",
    L"placeholdertilelogofolder", L"tempstate", L"virtualstore", L"application data", L"nvidia", L"nvidia corporation",
    L"intel", L"amd", L"realtek", L"qualcomm", L"synaptics", L"dolby", L"windows nt", L"windows defender", L"windows mail",
    L"windows media player", L"windows photo viewer", L"windows portable devices", L"windows security",
    L"windowspowershell", L"internet explorer", L"modifiablewindowsapps", L"reference assemblies", L"msbuild", L"dotnet",
    L"uninstall information", L"ssh", L"usoprivate", L"usoshared", L"desktop.ini", L"onedrive", L"diagnostics", L"speech",
    L"elevateddiagnostics", L"clipchamp", L"oracle", L"mozilla", L"google"};
const std::set<std::string> kNameStop = {"microsoft", "windows", "inc", "corporation", "corp", "ltd", "llc", "software", "the"};

// Python's float // (float_floor_div), so day counts round exactly as Python's.
double floordiv(double vx, double wx) {
    double mod = std::fmod(vx, wx);
    double div = (vx - mod) / wx;
    if (mod != 0.0) {
        if ((wx < 0) != (mod < 0)) div -= 1.0;
    }
    if (div != 0.0) {
        double fl = std::floor(div);
        if (div - fl > 0.5) fl += 1.0;
        return fl;
    }
    return std::copysign(0.0, vx / wx);
}

std::int64_t py_int(double v) {
    return static_cast<std::int64_t>(std::trunc(v));
}

std::string with_commas(std::int64_t v) {
    std::string d = std::to_string(v < 0 ? -v : v), out;
    for (size_t i = 0; i < d.size(); ++i) {
        if (i && (d.size() - i) % 3 == 0) out.push_back(',');
        out.push_back(d[i]);
    }
    return (v < 0 ? "-" : "") + out;
}

wstring lower(const wstring& s) {
    return fs::py_lower(s);
}

// _jnorm: lower-case, then only a-z and 0-9
std::string jnorm(const std::string& text) {
    std::string out;
    for (char32_t c : py::lower(py::to_u32(text)))
        if ((c >= U'a' && c <= U'z') || (c >= U'0' && c <= U'9')) out.push_back(static_cast<char>(c));
    return out;
}

wstring jkey(const wstring& path) {
    return fs::normcase(fs::abspath(path));
}

bool reparse(const fs::Entry& e) {
    return e.is_symlink() || e.is_reparse();
}

bool starts_under(const wstring& k, const wstring& root) {
    return k == root || k.rfind(root + L"\\", 0) == 0;
}

struct Index {
    std::vector<std::pair<std::string, std::string>> names;   // (normalised name, as shown), first seen kept
    std::vector<wstring> locs;
};

Index make_index(const Json& programs) {
    Index idx;
    std::set<std::string> seen;
    for (const auto& e : programs) {
        for (const std::string raw : {e.value("name", std::string()), e.value("publisher", std::string())}) {
            const std::string n = jnorm(raw);
            if (n.size() >= 3 && !kNameStop.count(n) && seen.insert(n).second) idx.names.push_back({n, raw});
        }
        const std::string loc = e.value("location", std::string());
        if (!loc.empty()) idx.locs.push_back(jkey(fs::wide(loc)));
    }
    return idx;
}

std::optional<std::string> known_program(const wstring& name, const wstring& path, const Index& idx) {
    const std::string n = jnorm(utf8(name));
    if (!path.empty()) {
        const wstring k = jkey(path);
        for (const auto& loc : idx.locs)
            if (loc == k || loc.rfind(k + L"\\", 0) == 0 || k.rfind(loc + L"\\", 0) == 0) return std::string("an installed program");
    }
    if (n.size() < 3) return std::nullopt;
    for (const auto& [cand, raw] : idx.names) {
        if (n == cand) return raw;
        if (n.size() >= 4 && cand.find(n) != std::string::npos) return raw;
        if (cand.size() >= 4 && n.find(cand) != std::string::npos) return raw;
    }
    return std::nullopt;
}

bool version_like(const std::string& w) {   // re.fullmatch(r"v?\d[\d.]*", w)
    size_t i = 0;
    if (i < w.size() && w[i] == 'v') ++i;
    if (i >= w.size() || !(w[i] >= '0' && w[i] <= '9')) return false;
    for (++i; i < w.size(); ++i)
        if (!((w[i] >= '0' && w[i] <= '9') || w[i] == '.')) return false;
    return true;
}

std::optional<std::string> installer_match(const wstring& stem, const Index& idx) {
    // words: re.split(r"[^A-Za-z0-9]+", stem)
    std::vector<std::string> words;
    std::string cur;
    for (wchar_t c : stem) {
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9')) {
            cur.push_back(static_cast<char>(c));
        } else if (!cur.empty()) {
            words.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) words.push_back(cur);
    for (auto w : words) {
        for (auto& c : w) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (w.size() < 4 || kInstallerStop.count(w) || version_like(w)) continue;
        for (const auto& [cand, raw] : idx.names)
            if (w == cand || cand.find(w) != std::string::npos || (cand.size() >= 4 && w.find(cand) != std::string::npos)) return raw;
    }
    return std::nullopt;
}

struct DirInfo {
    std::uint64_t total = 0;
    std::int64_t files = 0;
    bool has_exec = false, only_junk = false;
};

DirInfo dir_info(const wstring& path, const std::atomic<bool>* cancel) {
    static const std::set<wstring> junk_ext = {L".log", L".tmp", L".cache", L".dmp", L".etl", L".old", L".bak"};
    DirInfo r;
    bool only_junk = true;
    std::vector<wstring> stack{path};
    while (!stack.empty()) {
        if (cancel && cancel->load()) break;
        const wstring d = stack.back();
        stack.pop_back();
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(d);
        } catch (const fs::OsError&) {
            continue;
        }
        for (const auto& e : entries) {
            if (reparse(e)) continue;
            if (e.is_dir()) {
                stack.push_back(e.path);
            } else {
                r.total += e.size;
                r.files += 1;
                const wstring ext = lower(fs::splitext(e.name).second);
                if (ext == L".exe" || ext == L".dll" || ext == L".sys") r.has_exec = true;
                if (!junk_ext.count(ext)) only_junk = false;
            }
        }
    }
    r.only_junk = only_junk && r.files > 0;
    return r;
}

std::optional<wstring> steam_folder() {
    HKEY k = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &k) != ERROR_SUCCESS) return std::nullopt;
    wchar_t buf[2048]{};
    DWORD size = sizeof buf - sizeof(wchar_t), type = 0;
    const LONG rc = ::RegQueryValueExW(k, L"SteamPath", nullptr, &type, reinterpret_cast<BYTE*>(buf), &size);
    ::RegCloseKey(k);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return std::nullopt;
    const wstring path = fs::normpath(wstring(buf, wcsnlen(buf, size / sizeof(wchar_t))));
    if (fs::isdir(path)) return path;
    return std::nullopt;
}

struct CacheTarget {
    wstring path;
    std::string label, verdict, reason, kind;
};

// glob.glob(join(base, magic, literal...)) for one '*' component: base / names matching that are
// folders / the literal folders / the last part (which only has to exist).
std::vector<wstring> glob_under(const wstring& base, const wstring& pattern, const std::vector<wstring>& middle,
                                const wstring& last) {
    std::vector<wstring> out;
    for (const auto& name : fs::glob_names(base, pattern)) {
        wstring p = fs::join(base, name);
        if (!fs::isdir(p)) continue;
        bool ok = true;
        for (const auto& m : middle) {
            p = fs::join(p, m);
            if (!fs::isdir(p)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        const wstring full = fs::join(p, last);
        if (fs::exists(full) || fs::islink(full)) out.push_back(full);
    }
    std::sort(out.begin(), out.end(), fs::py_less);
    return out;
}

std::vector<CacheTarget> cache_targets(const Context& ctx) {
    std::vector<CacheTarget> out;
    const wstring &loc = ctx.local, &roam = ctx.roaming, &user = ctx.user, &pd = ctx.programdata, &win = ctx.windir,
                  &drive = ctx.drive;
    const std::string safe_rebuild = "rebuilt automatically the next time the program needs it";
    const std::string disk_cleanup =
        "left by a Windows upgrade - remove it with Windows' own Disk Cleanup (Clean up system files), not by hand";
    auto add = [&](const wstring& path, const std::string& label, const std::string& verdict = "safe",
                   const std::string& reason = "") {
        if (fs::isdir(path)) out.push_back({path, label, verdict, reason.empty() ? safe_rebuild : reason, "folder"});
    };
    auto add_file = [&](const wstring& path, const std::string& label, const std::string& verdict, const std::string& reason) {
        if (fs::isfile(path)) out.push_back({path, label, verdict, reason, "file"});
    };
    using fs::join;
    // Windows
    add(join(loc, L"Temp"), "Temp files (your account)", "safe", "temporary files; anything still in use is skipped when cleaning");
    add(join(win, L"Temp"), "Windows temp files", "safe",
        "temporary files Windows and installers left behind; anything in use is skipped when cleaning");
    add(join({loc, L"Microsoft", L"Windows", L"INetCache"}), "Internet cache (Windows)");
    add(join({loc, L"Microsoft", L"Windows", L"WER"}), "Windows error reports", "safe", "old crash reports");
    add(join({pd, L"Microsoft", L"Windows", L"WER"}), "Windows error reports (all users)", "safe",
        "old crash reports kept for every account");
    add(join(loc, L"CrashDumps"), "Crash dumps", "safe", "old crash dump files");
    add(join(win, L"Minidump"), "Crash minidumps", "safe",
        "small dump files from old blue-screen crashes; only useful for diagnosing those crashes");
    add(join(win, L"LiveKernelReports"), "Live kernel reports", "safe",
        "diagnostic dumps Windows saved when a driver hung; only useful for diagnosing that");
    add_file(join(win, L"MEMORY.DMP"), "Full memory dump", "safe", "written after a blue-screen crash; only useful for diagnosing that crash");
    add(join({win, L"SoftwareDistribution", L"Download"}), "Windows Update downloads", "safe",
        "update files Windows has already used; it downloads them again if it ever needs them");
    add(join({win, L"ServiceProfiles", L"NetworkService", L"AppData", L"Local", L"Microsoft", L"Windows",
              L"DeliveryOptimization", L"Cache"}),
        "Delivery Optimization cache", "safe", "update pieces Windows shares with other PCs; it clears and refills this on its own");
    add(join({loc, L"Microsoft", L"Windows", L"Explorer"}), "Thumbnail and icon cache", "safe",
        "small preview pictures File Explorer rebuilds as you browse");
    add(join(loc, L"D3DSCache"), "DirectX shader cache");
    // graphics drivers
    add(join({loc, L"NVIDIA", L"DXCache"}), "NVIDIA DirectX shader cache");
    add(join({loc, L"NVIDIA", L"GLCache"}), "NVIDIA OpenGL shader cache");
    add(join({loc, L"AMD", L"DxCache"}), "AMD DirectX shader cache");
    add(join({loc, L"AMD", L"DxcCache"}), "AMD shader compiler cache");
    add(join({loc, L"AMD", L"GLCache"}), "AMD OpenGL shader cache");
    add(join({pd, L"NVIDIA Corporation", L"Downloader"}), "NVIDIA driver downloads", "safe",
        "driver packages the NVIDIA app downloaded; the installed driver doesn't use them");
    for (const char* name : {"NVIDIA", "AMD"}) {
        add(join(drive, fs::wide(name)), std::string(name) + " driver installer files", "safe",
            "files the driver installer unpacked before installing; the installed driver doesn't use them");
    }
    add(join(drive, L"Intel"), "Intel installer files", "unsure",
        "usually files and logs Intel's installers unpacked, but some Intel tools keep data here");
    // browsers
    const std::pair<const char*, wstring> browsers[] = {
        {"Chrome", join({loc, L"Google", L"Chrome", L"User Data"})},
        {"Edge", join({loc, L"Microsoft", L"Edge", L"User Data"})},
        {"Brave", join({loc, L"BraveSoftware", L"Brave-Browser", L"User Data"})},
        {"Vivaldi", join({loc, L"Vivaldi", L"User Data"})}};
    for (const auto& [browser, ud] : browsers) {
        for (const auto& prof : cleaner::chromium_profiles(ud)) {
            for (const wchar_t* sub : {L"Cache", L"Code Cache", L"GPUCache"}) {
                add(join(prof, sub), std::string(browser) + " " + utf8(lower(sub)) + " (" + utf8(fs::basename(prof)) + ")");
            }
        }
    }
    for (const wchar_t* opera : {L"Opera Stable", L"Opera GX Stable"}) {
        wstring short_name = opera;
        short_name = short_name.substr(0, short_name.find(L" Stable"));
        for (const wchar_t* sub : {L"Cache", L"Code Cache", L"GPUCache"}) {
            add(join({loc, L"Opera Software", opera, sub}), utf8(short_name) + " " + utf8(lower(sub)));
        }
    }
    const wstring ffp = join({loc, L"Mozilla", L"Firefox", L"Profiles"});
    if (fs::isdir(ffp)) {
        std::vector<wstring> names;
        try {
            names = fs::listdir(ffp);
        } catch (const fs::OsError&) {
        }
        std::sort(names.begin(), names.end(), fs::py_less);
        for (const auto& name : names) add(join({ffp, name, L"cache2"}), "Firefox cache");
    }
    // apps
    for (const wchar_t* app : {L"discord", L"Slack", L"Code", L"Microsoft Teams"}) {
        for (const wchar_t* sub : {L"Cache", L"Code Cache", L"GPUCache"}) {
            add(join({roam, app, sub}), utf8(app) + " " + utf8(lower(sub)));
        }
    }
    for (const auto& teams : glob_under(join(loc, L"Packages"), L"MSTeams_*",
                                        {L"LocalCache", L"Microsoft", L"MSTeams", L"EBWebView", L"Default"}, L"Cache")) {
        add(teams, "Teams cache");
    }
    add(join({loc, L"Spotify", L"Data"}), "Spotify cache", "safe",
        "songs Spotify cached for streaming; downloaded playlists are kept elsewhere");
    if (const auto steam = steam_folder()) {
        add(join({*steam, L"appcache", L"httpcache"}), "Steam web cache");
        add(join({*steam, L"steamapps", L"shadercache"}), "Steam shader cache", "safe",
            "games rebuild their shaders, which can make the next launch of each game slower");
    }
    for (const wchar_t* sub : {L"Media Cache Files", L"Media Cache"}) {
        add(join({roam, L"Adobe", L"Common", sub}), "Adobe " + utf8(lower(sub)));
    }
    // developer tools
    add(join({loc, L"pip", L"Cache"}), "pip download cache");
    add(join(loc, L"npm-cache"), "npm cache");
    add(join({loc, L"Yarn", L"Cache"}), "Yarn cache");
    add(join({loc, L"pnpm", L"store"}), "pnpm store", "safe",
        "packages pnpm shares between projects; it downloads them again when a project needs them");
    add(join({loc, L"NuGet", L"v3-cache"}), "NuGet cache");
    add(join(loc, L"go-build"), "Go build cache");
    add(join({user, L".gradle", L"caches"}), "Gradle cache");
    add(join({user, L".cargo", L"registry", L"cache"}), "Cargo download cache");
    for (const wchar_t* conda : {L".conda", L"anaconda3", L"miniconda3"}) {
        add(join({user, conda, L"pkgs"}), "Conda package cache (" + utf8(conda) + ")");
    }
    add(join({roam, L"Code", L"CachedExtensionVSIXs"}), "VS Code extension downloads");
    for (const auto& jb : glob_under(join(loc, L"JetBrains"), L"*", {}, L"caches")) {
        add(jb, "JetBrains cache (" + utf8(fs::basename(fs::dirname(jb))) + ")");
    }
    add(join(user, L".cache"), "User .cache folder");
    add(join({user, L".m2", L"repository"}), "Maven library cache", "unsure",
        "libraries Maven downloaded; it fetches them again, but builds without internet would fail");
    add(join({loc, L"Docker", L"wsl"}), "Docker disk", "unsure", "holds your Docker images and containers - clean it up from Docker itself");
    // installers and upgrades
    add(join(pd, L"Package Cache"), "Installer package cache", "unsure",
        "Windows uses these to repair or uninstall programs - removing them can break later repairs");
    add(join(drive, L"Windows.old"), "Previous Windows installation (Windows.old)", "unsure",
        "needed to roll back a Windows upgrade - remove it with Windows' own Disk Cleanup, not by hand");
    for (const wchar_t* name : {L"$Windows.~BT", L"$Windows.~WS", L"$WinREAgent", L"ESD"}) {
        add(join(drive, name), "Windows upgrade leftovers (" + utf8(name) + ")", "unsure", disk_cleanup);
    }
    return out;
}

std::pair<std::int64_t, std::int64_t> bin_size(const wstring& root) {
    SHQUERYRBINFO info{};
    info.cbSize = sizeof info;
    if (::SHQueryRecycleBinW(root.c_str(), &info) == S_OK) return {(std::max)(0LL, info.i64Size), (std::max)(0LL, info.i64NumItems)};
    return {0, 0};
}

// SHA-256 of a file (or of its first `limit` bytes), opened read-only as Python's open(path, "rb").
std::string file_hash(const wstring& path, std::optional<std::uint64_t> limit) {
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw fs::OsError(::GetLastError(), utf8(path));
    struct Close {
        HANDLE h;
        ~Close() { ::CloseHandle(h); }
    } close{f};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    ::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    ::BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    std::vector<unsigned char> buf(1 << 20);
    std::uint64_t left = limit.value_or(UINT64_MAX);
    while (left > 0) {
        DWORD want = static_cast<DWORD>((std::min<std::uint64_t>)(buf.size(), left)), got = 0;
        if (!::ReadFile(f, buf.data(), want, &got, nullptr)) {
            const DWORD e = ::GetLastError();
            ::BCryptDestroyHash(hash);
            ::BCryptCloseAlgorithmProvider(alg, 0);
            throw fs::OsError(e, utf8(path));
        }
        if (got == 0) break;
        ::BCryptHashData(hash, buf.data(), got, 0);
        if (limit) left -= got;
    }
    std::string digest(32, '\0');
    ::BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(digest.data()), 32, 0);
    ::BCryptDestroyHash(hash);
    ::BCryptCloseAlgorithmProvider(alg, 0);
    return digest;
}

using Candidates = std::vector<std::pair<std::uint64_t, std::vector<std::pair<wstring, double>>>>;   // size -> [(path, mtime)], in first-seen order

Json duplicates(const Candidates& cands, const std::set<wstring>& claimed, const std::atomic<bool>& cancel, const Progress& progress) {
    Json items = Json::array();
    std::vector<const std::vector<std::pair<wstring, double>>*> groups;
    for (const auto& [size, g] : cands)
        if (g.size() > 1) groups.push_back(&g);
    for (size_t n = 0; n < groups.size(); ++n) {
        if (cancel.load()) break;
        progress("Comparing possible duplicates... " + with_commas(static_cast<std::int64_t>(n + 1)) + " of " +
                     with_commas(static_cast<std::int64_t>(groups.size())),
                 std::nullopt);
        // (dicts keep their first-seen order: so do these)
        std::vector<std::pair<std::string, std::vector<std::pair<wstring, double>>>> by_head;
        for (const auto& [path, mtime] : *groups[n]) {
            std::string h;
            try {
                h = file_hash(path, 65536);
            } catch (const fs::OsError&) {
                continue;
            }
            auto it = std::find_if(by_head.begin(), by_head.end(), [&](const auto& x) { return x.first == h; });
            if (it == by_head.end()) by_head.push_back({h, {{path, mtime}}});
            else it->second.push_back({path, mtime});
        }
        for (auto& [_h, same_head] : by_head) {
            if (same_head.size() < 2) continue;
            std::vector<std::pair<std::string, std::vector<std::pair<wstring, double>>>> by_full;
            for (const auto& [path, mtime] : same_head) {
                if (cancel.load()) break;
                std::string h;
                try {
                    h = file_hash(path, std::nullopt);
                } catch (const fs::OsError&) {
                    continue;
                }
                auto it = std::find_if(by_full.begin(), by_full.end(), [&](const auto& x) { return x.first == h; });
                if (it == by_full.end()) by_full.push_back({h, {{path, mtime}}});
                else it->second.push_back({path, mtime});
            }
            for (auto& [_f, copies] : by_full) {
                if (copies.size() < 2) continue;
                std::stable_sort(copies.begin(), copies.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
                const wstring orig = copies[0].first;
                for (size_t c = 1; c < copies.size(); ++c) {
                    const wstring& path = copies[c].first;
                    if (claimed.count(jkey(path))) continue;
                    const std::uint64_t size = fs::stat(path).size;   // (as Python: an error here ends the scan)
                    const std::string same = fs::dirname(path) == fs::dirname(orig) ? std::string("the same folder") : utf8(fs::dirname(orig));
                    Json it = Json::object();
                    it["cat"] = "Duplicate";
                    it["path"] = utf8(path);
                    it["size"] = size;
                    it["files"] = 1;
                    it["kind"] = "file";
                    it["verdict"] = "unsure";
                    it["name"] = utf8(fs::basename(path));
                    it["reason"] = "same content as " + utf8(fs::basename(orig)) + " in " + same +
                                   " (the older copy) - check you don't need both";
                    it["where"] = "duplicate";
                    items.push_back(std::move(it));
                }
            }
        }
    }
    return items;
}

Json leftovers(const Context& ctx, const Index& idx, const std::atomic<bool>& cancel, const Progress& progress) {
    Json items = Json::array();
    std::vector<std::pair<wstring, std::string>> spots;
    for (const auto& pf : ctx.pf) spots.push_back({pf, "Program Files"});
    spots.push_back({ctx.local, "AppData\\Local"});
    spots.push_back({fs::join(ctx.local, L"Programs"), "AppData\\Local\\Programs"});
    spots.push_back({ctx.roaming, "AppData\\Roaming"});
    spots.push_back({ctx.programdata, "ProgramData"});
    spots.push_back({ctx.user, "User profile"});
    for (const auto& [base, where] : spots) {
        if (cancel.load()) break;
        std::vector<wstring> names;
        try {
            names = fs::listdir(base);
        } catch (const fs::OsError&) {
            continue;
        }
        std::sort(names.begin(), names.end(), fs::py_less);
        progress("Checking " + where + "...", std::nullopt);
        for (const auto& name : names) {
            if (cancel.load()) break;
            const wstring low = lower(name);
            const wstring path = fs::join(base, name);
            if (!fs::isdir(path) || fs::islink(path)) continue;
            if (kSkipAny.count(low) || low.rfind(L"microsoft", 0) == 0 || low.rfind(L"windows", 0) == 0 || low.rfind(L"onedrive", 0) == 0)
                continue;
            if (where == "User profile" && kStdProfile.count(low)) continue;
            if (where == "AppData\\Local" && low == L"programs") continue;
            if (known_program(name, path, idx)) continue;
            const DirInfo di = dir_info(path, &cancel);
            std::string verdict, why;
            if (where == "Program Files") {
                if (!di.has_exec) {
                    verdict = "safe";
                    why = "no program files inside - only leftovers, and no installed program matches this folder";
                } else {
                    verdict = "unsure";
                    why = "holds program files but no installed program matches it - could be a portable app, a Store/unlisted "
                          "install, or a real leftover";
                }
            } else if (di.files == 0 || di.only_junk) {
                verdict = "safe";
                why = di.files ? "empty or only logs/temp files, and no installed program matches this folder"
                               : "empty folder, and no installed program matches it";
            } else {
                verdict = "unsure";
                why = "no installed program matches this folder, but it holds data that may be settings or save files - back up "
                      "first if in doubt";
            }
            Json it = Json::object();
            it["cat"] = "Leftover folder";
            it["path"] = utf8(path);
            it["size"] = di.total;
            it["files"] = di.files;
            it["name"] = utf8(name);
            it["kind"] = "folder";
            it["verdict"] = verdict;
            it["reason"] = why;
            it["where"] = where;
            items.push_back(std::move(it));
        }
    }
    return items;
}

bool installer_name_hit(const wstring& stem) {   // INSTALLER_NAME_RE.search(stem), re.I
    const auto t = py::to_u32(utf8(stem));
    for (const char* w : {"setup", "install", "installer", "_x64", "x64", "x86", "win64", "win32", "amd64", "offline", "update"})
        if (py::re_contains_ci(t, w)) return true;
    return false;
}

Json walk(const Context& ctx, const Index& idx, const std::set<wstring>& claimed, const std::atomic<bool>& cancel,
          const Progress& progress, double now, std::int64_t& files_seen, Candidates* dups) {
    Json items = Json::array();
    const wstring sysdrive = jkey(ctx.drive);
    std::vector<wstring> roots;
    for (const auto& drv : ctx.drives) {
        const bool own = jkey(drv) == sysdrive;
        if (own) roots.push_back(ctx.user);
        std::vector<wstring> names;
        try {
            names = fs::listdir(drv);
        } catch (const fs::OsError&) {
        }
        std::sort(names.begin(), names.end(), fs::py_less);
        for (const auto& name : names) {
            const wstring full = fs::join(drv, name);
            const wstring low = lower(name);
            const bool skip = own ? kRootSkip.count(low) > 0 : (kOtherRootSkip.count(low) > 0 || kPrune.count(low) > 0);
            if (!skip && fs::isdir(full) && !fs::islink(full)) roots.push_back(full);
        }
    }
    std::vector<wstring> stack(roots.rbegin(), roots.rend());
    const wstring appdata = jkey(fs::dirname(ctx.local));
    const wstring dl = jkey(fs::join(ctx.user, L"Downloads"));
    std::vector<wstring> dup_roots;
    for (const wchar_t* n : {L"Downloads", L"Desktop", L"Documents"}) dup_roots.push_back(jkey(fs::join(ctx.user, n)));
    double last = unix_now();
    std::unordered_map<std::uint64_t, size_t> dup_slot;   // size -> its place in dups (first-seen order)
    while (!stack.empty()) {
        if (cancel.load()) break;
        const wstring d = stack.back();
        stack.pop_back();
        std::vector<fs::Entry> entries;
        try {
            entries = fs::scandir(d);
        } catch (const fs::OsError&) {
            continue;
        }
        const wstring dk = jkey(d);
        const bool dup_here = dups && std::any_of(dup_roots.begin(), dup_roots.end(), [&](const wstring& r) { return starts_under(dk, r); }) &&
                              dk.find(L"\\my games") == wstring::npos && dk.find(L"\\saved games") == wstring::npos &&
                              dk.find(L"\\savegames") == wstring::npos;
        for (const auto& e : entries) {
            if (reparse(e)) continue;
            const wstring low = lower(e.name);
            if (e.is_dir()) {
                const wstring k = jkey(e.path);
                if (kPrune.count(low) || kDataDirs.count(low) || k == appdata || claimed.count(k)) continue;
                if (low == L"node_modules") {   // never walked into: only measured if old
                    const std::int64_t days = py_int(floordiv(now - e.mtime, 86400));
                    if (static_cast<double>(days) * 86400 >= kLargeAge) {
                        const DirInfo di = dir_info(e.path, &cancel);
                        if (di.total >= kNodeMin) {
                            const std::string project = utf8(fs::basename(d));
                            Json it = Json::object();
                            it["cat"] = "Cache / temp";
                            it["path"] = utf8(e.path);
                            it["size"] = di.total;
                            it["files"] = di.files;
                            it["kind"] = "folder";
                            it["verdict"] = "safe";
                            it["name"] = "node_modules (" + project + ")";
                            it["reason"] = "packages a project downloaded, untouched for " + std::to_string(days) +
                                           " days - running npm install in the project brings them back";
                            it["where"] = "untouched " + std::to_string(days) + " days";
                            items.push_back(std::move(it));
                        }
                    }
                    continue;
                }
                stack.push_back(e.path);
                continue;
            }
            files_seen += 1;
            if (unix_now() - last > 0.4) {
                last = unix_now();
                progress(with_commas(files_seen) + " files checked \xC2\xB7 now on " + utf8(d.substr(0, 2)), std::nullopt);
            }
            if (kSkipNames.count(low) || (e.attrs & kOfflineAttrs)) continue;
            const wstring ext = fs::splitext(low).second;
            const std::uint64_t size = e.size;
            const double age = now - e.mtime;
            if (dup_here && size >= kDupMin && size <= kDupMax) {
                const auto [slot, fresh] = dup_slot.try_emplace(size, dups->size());
                if (fresh) dups->push_back({size, {}});
                (*dups)[slot->second].second.push_back({e.path, e.mtime});
            }
            const bool in_dl = starts_under(dk, dl);
            const wstring stem = fs::splitext(e.name).first;
            if (kInstallerExt.count(ext) && size >= kInstallerMin && age >= kInstallerAge &&
                (ext != L".exe" || in_dl || installer_name_hit(stem))) {
                const auto match = installer_match(stem, idx);
                Json it = Json::object();
                it["cat"] = "Old installer";
                it["path"] = utf8(e.path);
                it["size"] = size;
                it["files"] = 1;
                it["kind"] = "file";
                it["verdict"] = match ? "safe" : "unsure";
                it["reason"] = match ? "'" + *match + "' is already installed, so this installer is no longer needed"
                                     : std::string("no installed program matches this installer - keep it if you may need to "
                                                   "reinstall, or it could be a portable app");
                it["name"] = utf8(e.name);
                it["where"] = std::to_string(py_int(floordiv(age, 86400))) + " days old";
                items.push_back(std::move(it));
            } else if (size >= kLargeMin && (std::max)(now - e.mtime, 0.0) >= kLargeAge &&
                       now - (std::max)(e.mtime, e.atime) >= kLargeAge) {
                Json it = Json::object();
                it["cat"] = "Large unused file";
                it["path"] = utf8(e.path);
                it["size"] = size;
                it["files"] = 1;
                it["kind"] = "file";
                if (kLargeSafeExt.count(ext)) {
                    it["verdict"] = "safe";
                    it["reason"] = "log/temp/dump file that Windows or programs recreate when needed";
                } else {
                    const auto note = kLargeNotes.find(ext);
                    it["verdict"] = "unsure";
                    it["reason"] = "not opened in 6+ months - " +
                                   (note != kLargeNotes.end() ? note->second : std::string("only you know whether you still need it"));
                }
                it["name"] = utf8(e.name);
                it["where"] = "untouched " + std::to_string(py_int(floordiv(now - (std::max)(e.mtime, e.atime), 86400))) + " days";
                items.push_back(std::move(it));
            }
        }
    }
    return items;
}

int cat_order(const std::string& cat) {
    static const std::map<std::string, int> order = {{"Cache / temp", 0}, {"Recycle Bin", 1}, {"Old installer", 2},
                                                     {"Leftover folder", 3}, {"Large unused file", 4}, {"Duplicate", 5}};
    const auto it = order.find(cat);
    return it == order.end() ? 9 : it->second;
}

}  // namespace

Context context(const std::vector<std::wstring>& drives) {
    Context c;
    const wstring sd = fs::env_or(L"SystemDrive");
    c.drive = (sd.empty() ? wstring(L"C:") : sd) + L"\\";
    const wstring up = fs::env_or(L"USERPROFILE");
    c.user = up.empty() ? fs::expanduser(L"~") : up;
    c.drives = drives.empty() ? std::vector<wstring>{c.drive} : drives;
    auto or_join = [](const wchar_t* var, const wstring& fallback) {
        const wstring v = fs::env_or(var);
        return v.empty() ? fallback : v;
    };
    c.windir = or_join(L"SystemRoot", fs::join(c.drive, L"Windows"));
    c.local = or_join(L"LOCALAPPDATA", fs::join({c.user, L"AppData", L"Local"}));
    c.roaming = or_join(L"APPDATA", fs::join({c.user, L"AppData", L"Roaming"}));
    c.programdata = or_join(L"ProgramData", fs::join(c.drive, L"ProgramData"));
    for (const wchar_t* var : {L"ProgramFiles", L"ProgramFiles(x86)"}) {
        const wstring v = fs::env_or(var);
        if (!v.empty() && std::find(c.pf.begin(), c.pf.end(), v) == c.pf.end()) c.pf.push_back(v);
    }
    return c;
}

std::string verdict_text(const std::string& v) {
    return v == "safe" ? "Safe to remove" : "Unsure to delete";
}

Result scan(const Context& ctx, const Json& programs, const std::atomic<bool>& cancel, const Progress& progress,
            std::optional<double> now_in, const std::function<void(const Json&)>& partial) {
    const double now = now_in.value_or(unix_now());
    const Index idx = make_index(programs);
    Result r;
    Json& items = r.items;
    std::set<wstring> claimed{jkey(fs::dirname(ctx.local))};
    const bool sys_chosen = std::any_of(ctx.drives.begin(), ctx.drives.end(), [&](const wstring& d) { return jkey(d) == jkey(ctx.drive); });
    int n = 0;
    auto publish = [&] {
        for (auto& it : items)
            if (!it.contains("id")) it["id"] = "j" + std::to_string(n++);
        if (partial) partial(items);
    };
    if (sys_chosen) {
        progress("Looking for cache and temp clutter...", 0.05);
        for (const auto& t : cache_targets(ctx)) {
            if (cancel.load()) break;
            std::uint64_t size = 0;
            std::int64_t files = 0;
            if (t.kind == "file") {
                try {
                    size = fs::stat(t.path).size;
                    files = 1;
                } catch (const fs::OsError&) {
                    continue;
                }
            } else {
                const DirInfo di = dir_info(t.path, &cancel);
                size = di.total;
                files = di.files;
            }
            claimed.insert(jkey(t.path));
            if (size >= kCacheMin || t.verdict == "unsure") {
                Json it = Json::object();
                it["cat"] = "Cache / temp";
                it["path"] = utf8(t.path);
                it["size"] = size;
                it["files"] = files;
                it["kind"] = t.kind;
                it["verdict"] = t.verdict;
                it["reason"] = t.reason;
                it["where"] = t.label;
                it["name"] = t.label;
                items.push_back(std::move(it));
            }
        }
    }
    for (const auto& drv : ctx.drives) {
        const auto [size, count] = bin_size(drv);
        if (size >= static_cast<std::int64_t>(kCacheMin)) {
            Json it = Json::object();
            it["cat"] = "Recycle Bin";
            it["path"] = utf8(fs::join(drv, L"$Recycle.Bin"));
            it["size"] = size;
            it["files"] = count;
            it["kind"] = "recycle";
            it["verdict"] = "safe";
            it["name"] = "Recycle Bin (" + utf8(drv.substr(0, 2)) + ")";
            it["reason"] = with_commas(count) + " file(s) you already deleted; emptying the Recycle Bin removes them for good";
            it["where"] = utf8(drv.substr(0, 2));
            items.push_back(std::move(it));
        }
    }
    publish();
    if (sys_chosen && !cancel.load()) {
        progress("Cross-checking leftover folders against installed programs...", 0.2);
        const Json left = leftovers(ctx, idx, cancel, progress);
        for (const auto& it : left) {
            items.push_back(it);
            claimed.insert(jkey(fs::wide(it["path"].get<std::string>())));
        }
        publish();
    }
    progress("Scanning your files for old installers and large unused files...", 0.35);
    Candidates dups;
    const Json walked = walk(ctx, idx, claimed, cancel, progress, now, r.files, sys_chosen ? &dups : nullptr);
    for (const auto& it : walked) items.push_back(it);
    publish();
    if (!dups.empty() && !cancel.load()) {
        progress("Comparing possible duplicates...", 0.9);
        std::set<wstring> taken;
        for (const auto& it : items) taken.insert(jkey(fs::wide(it["path"].get<std::string>())));
        for (const auto& it : duplicates(dups, taken, cancel, progress)) items.push_back(it);
    }
    r.cancelled = cancel.load();
    std::stable_sort(items.begin(), items.end(), [](const Json& a, const Json& b) {
        const int ca = cat_order(a["cat"].get<std::string>()), cb = cat_order(b["cat"].get<std::string>());
        if (ca != cb) return ca < cb;
        return a["size"].get<std::int64_t>() > b["size"].get<std::int64_t>();
    });
    publish();
    return r;
}

}  // namespace orbit::junk
