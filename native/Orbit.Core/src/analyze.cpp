#include "orbit/analyze.h"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>

#include "orbit/winutil.h"

namespace orbit::analyze {
namespace {

using clock_t_ = std::chrono::steady_clock;

// A min-heap of the largest items seen (keeps the top n).
template <class T, class Less>
void keep_top(std::vector<T>& heap, T item, size_t n, Less less) {
    auto greater = [&](const T& a, const T& b) { return less(b, a); };
    if (heap.size() < n) {
        heap.push_back(std::move(item));
        std::push_heap(heap.begin(), heap.end(), greater);
    } else if (less(heap.front(), item)) {
        std::pop_heap(heap.begin(), heap.end(), greater);
        heap.back() = std::move(item);
        std::push_heap(heap.begin(), heap.end(), greater);
    }
}
const auto file_less = [](const File& a, const File& b) { return a.size < b.size; };
const auto big_less = [](const Big& a, const Big& b) { return a.size < b.size; };

// Nodes made by several threads at once: a fixed table of chunks, so an index stays valid while
// others add (a vector would move them).
class NodeStore {
public:
    NodeStore() : chunks_(kMaxChunks) {}
    std::uint32_t add(Node n) {
        std::lock_guard g(mu_);
        const std::uint32_t i = count_;
        const size_t c = i / kChunk;
        if (c >= kMaxChunks) throw std::runtime_error("too many folders");
        if (!chunks_[c]) chunks_[c] = std::make_unique<Node[]>(kChunk);
        chunks_[c][i % kChunk] = std::move(n);
        ++count_;
        return i;
    }
    Node& operator[](std::uint32_t i) { return chunks_[i / kChunk][i % kChunk]; }
    std::uint32_t size() {
        std::lock_guard g(mu_);
        return count_;
    }

private:
    static constexpr size_t kChunk = 4096, kMaxChunks = 1 << 16;
    std::mutex mu_;
    std::vector<std::unique_ptr<Node[]>> chunks_;
    std::uint32_t count_ = 0;
};

const char* const kTypeNames[] = {"Videos", "Pictures", "Music", "Documents", "Archives", "Disk images", "Programs",
                                  "Code and builds", "Game and app data", "Databases and logs", "System", "Other"};
constexpr std::uint8_t kOther = 11;
std::uint8_t type_id(std::wstring_view name);

struct Totals {   // one worker's share, merged at the end
    std::vector<Big> largest;
    TypeStat types[12];
    struct Link {
        std::uint64_t id, size, alloc;
        std::uint32_t node;
        std::uint8_t type;
    };
    std::vector<Link> ids;
};

void count_file(Totals& t, Node& node, std::uint32_t idx, std::wstring_view name, std::uint64_t size, std::uint64_t alloc,
                std::vector<File>& heap) {
    node.size += size;
    node.alloc += alloc;
    ++node.nfiles;
    if (heap.size() < kKeepFiles || heap.front().size < size) keep_top(heap, File{size, std::wstring(name)}, kKeepFiles, file_less);
    if (t.largest.size() < 200 || t.largest.front().size < size) keep_top(t.largest, Big{size, idx, std::wstring(name)}, 200, big_less);
    auto& ty = t.types[type_id(name)];
    ++ty.files;
    ty.size += size;
}

// Sizes up the tree (children always come after their parent), kids biggest first, the totals.
void finish(Tree& t, std::vector<Totals>& parts) {
    for (size_t i = t.nodes.size(); i-- > 1;) {
        Node& n = t.nodes[i];
        n.all_files += n.nfiles;
        if (n.parent < t.nodes.size()) {
            t.nodes[n.parent].size += n.size;
            t.nodes[n.parent].alloc += n.alloc;
            t.nodes[n.parent].all_files += n.all_files;
        }
    }
    if (!t.nodes.empty()) t.nodes[0].all_files += t.nodes[0].nfiles;
    for (auto& n : t.nodes)
        std::sort(n.kids.begin(), n.kids.end(), [&](std::uint32_t a, std::uint32_t b) {
            return t.nodes[a].size != t.nodes[b].size ? t.nodes[a].size > t.nodes[b].size : t.nodes[a].name < t.nodes[b].name;
        });
    std::vector<Big> all;
    for (auto& p : parts) {
        for (auto& b : p.largest) keep_top(all, std::move(b), 200, big_less);
        for (size_t k = 0; k < std::size(kTypeNames); ++k)
            if (p.types[k].files) {
                t.types[kTypeNames[k]].files += p.types[k].files;
                t.types[kTypeNames[k]].size += p.types[k].size;
            }
    }
    std::sort(all.begin(), all.end(), [](const Big& a, const Big& b) { return a.size > b.size; });
    t.largest = std::move(all);
    if (!t.nodes.empty()) {
        t.size = t.nodes[0].size;
        t.alloc = t.nodes[0].alloc;
        t.files = t.nodes[0].all_files;
    }
}

}  // namespace

namespace {
std::uint8_t type_id(std::wstring_view name) {
    static const std::unordered_map<std::wstring, std::uint8_t> kinds = [] {
        std::unordered_map<std::wstring, std::uint8_t> m;
        auto add = [&](std::uint8_t kind, std::initializer_list<const wchar_t*> exts) {
            for (auto e : exts) m[e] = kind;
        };
        add(0, {L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"webm", L"m4v", L"flv", L"mpg", L"mpeg", L"ts", L"m2ts", L"vob", L"3gp"});
        add(1, {L"jpg", L"jpeg", L"png", L"gif", L"bmp", L"tif", L"tiff", L"webp", L"heic", L"heif", L"raw", L"cr2", L"cr3",
                L"nef", L"arw", L"dng", L"psd", L"svg", L"ico", L"avif", L"jxl"});
        add(2, {L"mp3", L"flac", L"wav", L"aac", L"m4a", L"ogg", L"opus", L"wma", L"aiff", L"alac", L"mid", L"midi"});
        add(3, {L"pdf", L"doc", L"docx", L"xls", L"xlsx", L"ppt", L"pptx", L"odt", L"ods", L"odp", L"txt", L"rtf", L"md",
                L"epub", L"csv", L"one", L"pst", L"ost"});
        add(4, {L"zip", L"7z", L"rar", L"tar", L"gz", L"tgz", L"bz2", L"xz", L"zst", L"cab", L"lz", L"lzma"});
        add(5, {L"iso", L"img", L"vhd", L"vhdx", L"vmdk", L"vdi", L"qcow2", L"wim", L"esd", L"avhdx"});
        add(6, {L"exe", L"dll", L"msi", L"msix", L"appx", L"msixbundle", L"appxbundle", L"sys", L"ocx", L"mui", L"cpl", L"drv",
                L"node", L"so", L"msp"});
        add(7, {L"obj", L"pdb", L"lib", L"ilk", L"pch", L"ipch", L"o", L"a", L"class", L"jar", L"pyc", L"pyd", L"wasm", L"idb",
                L"tlog", L"winmd"});
        add(8, {L"pak", L"bundle", L"assets", L"ucas", L"utoc", L"vpk", L"bsa", L"ba2", L"forge", L"arc", L"rpf", L"bin", L"dat",
                L"blob", L"chunk", L"bk2", L"wem", L"bnk", L"pck", L"sb", L"cache"});
        add(9, {L"db", L"sqlite", L"sqlite3", L"mdf", L"ldf", L"edb", L"log", L"etl", L"evtx", L"jrs", L"chk"});
        add(10, {L"tmp", L"dmp", L"manifest", L"cat", L"mum", L"psf"});
        return m;
    }();
    if (!name.empty() && name[0] == L'$') return 10;
    if (name.size() == 12) {
        wchar_t low[13]{};
        for (size_t i = 0; i < 12; ++i) low[i] = static_cast<wchar_t>(std::towlower(name[i]));
        const std::wstring_view l(low, 12);
        if (l == L"hiberfil.sys" || l == L"pagefile.sys" || l == L"swapfile.sys") return 10;
    }
    const auto dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || name.size() - dot - 1 > 12) return kOther;
    thread_local std::wstring ext;
    ext.assign(name.substr(dot + 1));
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    auto it = kinds.find(ext);
    return it == kinds.end() ? kOther : it->second;
}
}  // namespace

std::string file_type(const std::wstring& name) { return kTypeNames[type_id(name)]; }

std::wstring path_of(const Tree& t, std::uint32_t node) {
    std::vector<const std::wstring*> parts;
    for (std::uint32_t n = node; n < t.nodes.size() && n != 0; n = t.nodes[n].parent) parts.push_back(&t.nodes[n].name);
    std::wstring p = t.root;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!p.empty() && p.back() != L'\\') p += L'\\';
        p += **it;
    }
    return p;
}

// ------------------------------------------------------------------------------------------- walk
std::shared_ptr<Tree> walk(const std::wstring& root, const std::atomic<bool>* cancel, const Progress& progress, unsigned threads) {
    const auto started = clock_t_::now();
    if (!threads) threads = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
    NodeStore store;
    Node top;
    top.name = root;
    store.add(std::move(top));

    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::pair<std::uint32_t, std::wstring>> queue = {{0, root}};
    unsigned busy = 0;
    bool stop = false;
    std::atomic<std::uint64_t> files{0}, bytes{0};
    std::wstring current;
    std::mutex cur_mu;
    std::vector<Totals> parts(threads);
    auto stopped = [&] { return cancel && cancel->load(); };

    auto work = [&](Totals& mine) {
        std::vector<BYTE> buf(64 * 1024);
        std::vector<File> heap;
        unsigned since = 0;
        for (;;) {
            std::pair<std::uint32_t, std::wstring> job;
            {
                std::unique_lock lk(mu);
                cv.wait(lk, [&] { return stop || !queue.empty() || busy == 0; });
                if (stop || (queue.empty() && busy == 0)) {
                    cv.notify_all();
                    return;
                }
                job = std::move(queue.front());
                queue.pop_front();
                ++busy;
            }
            const std::uint32_t idx = job.first;
            const std::wstring& dir = job.second;
            if (++since >= 32) {
                since = 0;
                std::lock_guard g(cur_mu);
                current = dir;
            }
            std::wstring open = dir.rfind(L"\\\\", 0) == 0 ? dir : L"\\\\?\\" + dir;
            HANDLE h = CreateFileW(open.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            std::vector<Node> kids;
            std::vector<std::wstring> kid_paths;
            Node& node = store[idx];
            heap.clear();
            if (h == INVALID_HANDLE_VALUE) {
                node.denied = true;
            } else {
                FILE_INFO_BY_HANDLE_CLASS cls = FileIdBothDirectoryRestartInfo;
                while (!stopped() && GetFileInformationByHandleEx(h, cls, buf.data(), static_cast<DWORD>(buf.size()))) {
                    cls = FileIdBothDirectoryInfo;
                    auto* e = reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(buf.data());
                    for (;;) {
                        const std::wstring_view name(e->FileName, e->FileNameLength / sizeof(wchar_t));
                        if (name != L"." && name != L"..") {
                            const DWORD attr = e->FileAttributes;
                            const bool link = (attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
                                              (e->EaSize == IO_REPARSE_TAG_SYMLINK || e->EaSize == IO_REPARSE_TAG_MOUNT_POINT);
                            if (!link) {
                                if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                                    Node k;
                                    k.name = name;
                                    k.parent = idx;
                                    kid_paths.push_back(dir + (dir.back() == L'\\' ? L"" : L"\\") + std::wstring(name));
                                    kids.push_back(std::move(k));
                                } else {
                                    const auto size = static_cast<std::uint64_t>(e->EndOfFile.QuadPart);
                                    const auto alloc = static_cast<std::uint64_t>(e->AllocationSize.QuadPart);
                                    count_file(mine, node, idx, name, size, alloc, heap);
                                    mine.ids.push_back({static_cast<std::uint64_t>(e->FileId.QuadPart), size, alloc, idx, type_id(name)});
                                    files.fetch_add(1, std::memory_order_relaxed);
                                    bytes.fetch_add(size, std::memory_order_relaxed);
                                }
                            }
                        }
                        if (!e->NextEntryOffset) break;
                        e = reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(reinterpret_cast<BYTE*>(e) + e->NextEntryOffset);
                    }
                }
                CloseHandle(h);
            }
            std::sort(heap.begin(), heap.end(), [](const File& a, const File& b) { return a.size > b.size; });
            node.files = std::move(heap);
            heap = {};
            std::vector<std::uint32_t> made;
            for (auto& k : kids) made.push_back(store.add(std::move(k)));
            node.kids = made;
            {
                std::lock_guard lk(mu);
                for (size_t i = 0; i < made.size(); ++i) queue.emplace_back(made[i], std::move(kid_paths[i]));
                --busy;
                if (stopped()) stop = true;
            }
            cv.notify_all();
        }
    };
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < threads; ++i) pool.emplace_back(work, std::ref(parts[i]));
    for (;;) {
        bool done;
        {
            std::unique_lock lk(mu);
            done = cv.wait_for(lk, std::chrono::milliseconds(150), [&] { return stop || (queue.empty() && busy == 0); });
        }
        if (progress) {
            std::wstring cur;
            {
                std::lock_guard g(cur_mu);
                cur = current;
            }
            progress(files.load(), bytes.load(), cur);
        }
        if (done) break;
        if (stopped()) {
            std::lock_guard lk(mu);
            stop = true;
            cv.notify_all();
        }
    }
    {
        std::lock_guard lk(mu);
        stop = true;
    }
    cv.notify_all();
    for (auto& t : pool) t.join();
    if (stopped()) throw Cancelled();

    auto tree = std::make_shared<Tree>();
    tree->root = root;
    tree->method = "walk";
    const std::uint32_t n = store.size();
    tree->nodes.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) tree->nodes.push_back(std::move(store[i]));

    // a file reached through several hard links counts once (at the first place it was found)
    std::vector<Totals::Link> ids;
    for (auto& p : parts) {
        ids.insert(ids.end(), p.ids.begin(), p.ids.end());
        p.ids = {};
    }
    std::sort(ids.begin(), ids.end(), [](const Totals::Link& a, const Totals::Link& b) {
        return a.id != b.id ? a.id < b.id : a.node < b.node;
    });
    for (size_t i = 1; i < ids.size(); ++i)
        if (ids[i].id == ids[i - 1].id && ids[i].id != 0) {
            Node& nd = tree->nodes[ids[i].node];
            nd.size -= ids[i].size;
            nd.alloc -= ids[i].alloc;
            if (nd.nfiles) --nd.nfiles;
            auto& ty = parts[0].types[ids[i].type];
            if (ty.files) --ty.files;
            ty.size -= std::min(ty.size, ids[i].size);
            ++tree->hardlinks;
            tree->hardlink_bytes += ids[i].size;
        }
    finish(*tree, parts);
    tree->seconds = std::chrono::duration<double>(clock_t_::now() - started).count();
    if (progress) progress(tree->files, tree->size, root);
    return tree;
}

// ------------------------------------------------------------------------------------------- MFT
namespace {

std::uint16_t rd16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t rd32(const std::uint8_t* p) { return rd16(p) | static_cast<std::uint32_t>(rd16(p + 2)) << 16; }
std::uint64_t rd64(const std::uint8_t* p) { return rd32(p) | static_cast<std::uint64_t>(rd32(p + 4)) << 32; }

struct Run {
    std::int64_t lcn;   // -1: sparse
    std::uint64_t clusters;
};

std::vector<Run> data_runs(const std::uint8_t* p, const std::uint8_t* end) {
    std::vector<Run> runs;
    std::int64_t lcn = 0;
    while (p < end && *p) {
        const int ls = *p & 0x0F, os = *p >> 4;
        ++p;
        if (ls == 0 || ls > 8 || os > 8 || p + ls + os > end) throw std::runtime_error("the MFT's map is damaged");
        std::uint64_t len = 0;
        for (int i = 0; i < ls; ++i) len |= static_cast<std::uint64_t>(p[i]) << (8 * i);
        p += ls;
        if (os) {
            std::int64_t off = 0;
            for (int i = 0; i < os; ++i) off |= static_cast<std::int64_t>(p[i]) << (8 * i);
            if (p[os - 1] & 0x80) off |= ~std::int64_t(0) << (8 * os);   // sign-extend
            p += os;
            lcn += off;
            runs.push_back({lcn, len});
        } else {
            runs.push_back({-1, len});
        }
    }
    return runs;
}

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

}  // namespace

bool parse_mft_record(std::uint8_t* rec, std::uint32_t size, std::uint32_t /*sector*/, MftRecord& out) {
    out = MftRecord{};
    if (size < 48 || std::memcmp(rec, "FILE", 4) != 0) return false;
    const std::uint16_t usa_ofs = rd16(rec + 4), usa_count = rd16(rec + 6);
    if (usa_count == 0 || usa_ofs + usa_count * 2u > size || (usa_count - 1u) * 512u > size) return false;
    const std::uint16_t usn = rd16(rec + usa_ofs);
    for (std::uint32_t i = 1; i < usa_count; ++i) {   // each 512-byte stride ends with the sequence number
        std::uint8_t* end = rec + i * 512 - 2;
        if (rd16(end) != usn) return false;
        end[0] = rec[usa_ofs + i * 2];
        end[1] = rec[usa_ofs + i * 2 + 1];
    }
    const std::uint16_t flags = rd16(rec + 22);
    out.in_use = flags & 1;
    out.directory = (flags & 2) != 0;
    const std::uint64_t base = rd64(rec + 32) & 0xFFFFFFFFFFFFull;
    out.base = base == 0;
    out.base_ref = base;
    if (!out.in_use) return true;
    std::uint32_t at = rd16(rec + 20);
    const std::uint32_t used = std::min(rd32(rec + 24), size);
    while (at + 16 <= used) {
        const std::uint8_t* a = rec + at;
        const std::uint32_t type = rd32(a);
        if (type == 0xFFFFFFFF) break;
        const std::uint32_t len = rd32(a + 4);
        if (len < 16 || at + len > used) return false;
        const bool nonres = a[8] != 0;
        const std::uint8_t name_len = a[9];
        if (!nonres && len >= 24) {
            const std::uint32_t vlen = rd32(a + 16);
            const std::uint16_t voff = rd16(a + 20);
            const std::uint8_t* v = a + voff;
            const bool fits = voff + vlen <= len;
            if (type == 0x30 && fits && vlen >= 66) {   // $FILE_NAME
                const std::uint8_t n = v[64], ns = v[65];
                if (ns != 2 && 66u + n * 2u <= vlen) {   // (2: the short DOS name only)
                    MftRecord::Name nm;
                    nm.parent = rd64(v) & 0xFFFFFFFFFFFFull;
                    nm.name.assign(reinterpret_cast<const wchar_t*>(v + 66), n);
                    out.names.push_back(std::move(nm));
                }
            } else if (type == 0x80 && name_len == 0 && fits) {   // the unnamed $DATA, kept in the record
                out.has_data = true;
                out.size = vlen;
                out.alloc = 0;
            } else if (type == 0xC0 && fits && vlen >= 4) {   // $REPARSE_POINT
                out.reparse_tag = rd32(v);
            }
        } else if (nonres && len >= 64) {
            if (type == 0x80 && name_len == 0 && rd64(a + 16) == 0) {   // the unnamed $DATA's first piece holds the sizes
                const std::uint16_t aflags = rd16(a + 12);
                out.has_data = true;
                out.size = rd64(a + 48);
                out.alloc = (aflags & 0x8001) && len >= 72 ? rd64(a + 64) : rd64(a + 40);
            }
        }
        at += len;
    }
    return true;
}

std::shared_ptr<Tree> read_mft(const std::wstring& drive_root, const std::atomic<bool>* cancel, const Progress& progress) {
    const auto started = clock_t_::now();
    if (drive_root.size() < 2 || drive_root[1] != L':') throw std::runtime_error("not a drive");
    const std::wstring letter = drive_root.substr(0, 2);
    Handle vol;
    vol.h = CreateFileW((L"\\\\.\\" + letter).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (vol.h == INVALID_HANDLE_VALUE) throw std::runtime_error("the drive can't be read directly (needs administrator)");
    NTFS_VOLUME_DATA_BUFFER nv{};
    DWORD got = 0;
    if (!DeviceIoControl(vol.h, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &nv, sizeof nv, &got, nullptr))
        throw std::runtime_error("not an NTFS drive");
    const std::uint32_t cluster = nv.BytesPerCluster, recsize = nv.BytesPerFileRecordSegment, sector = nv.BytesPerSector;
    if (!cluster || !recsize || recsize % 512 || cluster % 512) throw std::runtime_error("unexpected NTFS layout");

    auto read_at = [&](std::uint64_t offset, std::uint8_t* buf, std::uint32_t len) {
        LARGE_INTEGER li;
        li.QuadPart = static_cast<LONGLONG>(offset);
        DWORD n = 0;
        if (!SetFilePointerEx(vol.h, li, nullptr, FILE_BEGIN) || !ReadFile(vol.h, buf, len, &n, nullptr) || n != len)
            throw std::runtime_error("couldn't read the MFT");
    };
    // record 0 is the MFT's own: where its pieces are
    const std::uint32_t first_len = std::max(recsize, cluster);
    auto* first = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, first_len, MEM_COMMIT, PAGE_READWRITE));
    std::unique_ptr<void, void (*)(void*)> first_free(first, [](void* p) { VirtualFree(p, 0, MEM_RELEASE); });
    read_at(static_cast<std::uint64_t>(nv.MftStartLcn.QuadPart) * cluster, first, first_len);
    std::vector<Run> runs;
    {
        std::vector<std::uint8_t> rec(first, first + recsize);
        MftRecord r;
        if (!parse_mft_record(rec.data(), recsize, sector, r) || !r.in_use) throw std::runtime_error("the MFT's first record is damaged");
        std::uint32_t at = rd16(rec.data() + 20);
        const std::uint32_t used = std::min(rd32(rec.data() + 24), recsize);
        while (at + 16 <= used) {
            const std::uint8_t* a = rec.data() + at;
            const std::uint32_t type = rd32(a), len = rd32(a + 4);
            if (type == 0xFFFFFFFF || len < 16 || at + len > used) break;
            if (type == 0x20) throw std::runtime_error("the MFT is in too many pieces");
            if (type == 0x80 && a[8] && a[9] == 0) runs = data_runs(a + rd16(a + 32), a + len);
            at += len;
        }
    }
    const std::uint64_t mft_bytes = static_cast<std::uint64_t>(nv.MftValidDataLength.QuadPart);
    std::uint64_t mapped = 0;
    for (auto& r : runs) mapped += r.clusters * cluster;
    if (runs.empty() || mapped < mft_bytes) throw std::runtime_error("the MFT is in too many pieces");
    const std::uint64_t count = mft_bytes / recsize;
    if (count > 0xFFFFFFF0ull) throw std::runtime_error("too many files");

    // what each record holds, compactly
    struct Rec {
        std::uint32_t parent = UINT32_MAX;
        std::uint32_t name_at = 0;
        std::uint16_t name_len = 0;
        std::uint8_t kind = 0;   // 0 nothing, 1 file, 2 folder, 3 link (skipped)
        std::uint8_t extra_links = 0;
        std::uint64_t size = 0, alloc = 0;
    };
    std::vector<Rec> recs(static_cast<size_t>(count));
    std::vector<wchar_t> names;
    names.reserve(static_cast<size_t>(count) * 16);
    std::vector<std::pair<std::uint32_t, MftRecord>> extensions;
    std::uint64_t links = 0, link_bytes = 0;

    const std::uint32_t chunk = 4u << 20;
    auto* buf = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT, PAGE_READWRITE));
    std::unique_ptr<void, void (*)(void*)> buf_free(buf, [](void* p) { VirtualFree(p, 0, MEM_RELEASE); });
    std::uint64_t vbyte = 0;   // position in the MFT
    auto last = clock_t_::now();
    for (auto& r : runs) {
        std::uint64_t run_bytes = r.clusters * cluster, done = 0;
        while (done < run_bytes && vbyte < mft_bytes) {
            if (cancel && cancel->load()) throw Cancelled();
            const std::uint32_t len = static_cast<std::uint32_t>(std::min<std::uint64_t>(chunk, run_bytes - done));
            if (r.lcn < 0)
                std::memset(buf, 0, len);
            else
                read_at(static_cast<std::uint64_t>(r.lcn) * cluster + done, buf, len);
            for (std::uint32_t off = 0; off + recsize <= len && vbyte + off < mft_bytes; off += recsize) {
                const auto no = static_cast<std::uint32_t>((vbyte + off) / recsize);
                MftRecord m;
                if (!parse_mft_record(buf + off, recsize, sector, m) || !m.in_use) continue;
                if (!m.base) {
                    if (m.base_ref < count && (m.has_data || !m.names.empty())) extensions.emplace_back(static_cast<std::uint32_t>(m.base_ref), std::move(m));
                    continue;
                }
                Rec& x = recs[no];
                const bool link = m.reparse_tag == IO_REPARSE_TAG_SYMLINK || m.reparse_tag == IO_REPARSE_TAG_MOUNT_POINT;
                x.kind = link ? 3 : m.directory ? 2 : 1;
                x.size = m.size;
                x.alloc = m.alloc;
                if (!m.names.empty()) {
                    x.parent = static_cast<std::uint32_t>(std::min<std::uint64_t>(m.names[0].parent, UINT32_MAX));
                    x.name_at = static_cast<std::uint32_t>(names.size());
                    x.name_len = static_cast<std::uint16_t>(m.names[0].name.size());
                    names.insert(names.end(), m.names[0].name.begin(), m.names[0].name.end());
                    x.extra_links = static_cast<std::uint8_t>(std::min<size_t>(m.names.size() - 1, 255));
                }
            }
            done += len;
            vbyte += len;
            if (progress && clock_t_::now() - last > std::chrono::milliseconds(150)) {
                last = clock_t_::now();
                progress(vbyte / recsize, 0, L"Reading the drive's file table…");
            }
        }
    }
    for (auto& [b, m] : extensions) {   // pieces kept in extension records
        Rec& x = recs[b];
        const bool had_name = x.name_len != 0;
        if (m.has_data) {
            x.size = m.size;
            x.alloc = m.alloc;
        }
        if (!m.names.empty() && x.name_len == 0) {
            x.parent = static_cast<std::uint32_t>(std::min<std::uint64_t>(m.names[0].parent, UINT32_MAX));
            x.name_at = static_cast<std::uint32_t>(names.size());
            x.name_len = static_cast<std::uint16_t>(m.names[0].name.size());
            names.insert(names.end(), m.names[0].name.begin(), m.names[0].name.end());
        }
        if (!m.names.empty()) x.extra_links = static_cast<std::uint8_t>(std::min<size_t>(x.extra_links + m.names.size() - (had_name ? 0 : 1), 255));
    }

    // folders from the root (record 5) down, so every child comes after its parent
    constexpr std::uint32_t kRoot = 5;
    if (count <= kRoot || recs[kRoot].kind != 2) throw std::runtime_error("the MFT has no root folder");
    std::vector<std::uint32_t> first_kid(recs.size(), UINT32_MAX), next(recs.size(), UINT32_MAX);
    for (std::uint32_t i = static_cast<std::uint32_t>(recs.size()); i-- > 0;)
        if (recs[i].kind && i != kRoot && recs[i].parent < recs.size()) {
            next[i] = first_kid[recs[i].parent];
            first_kid[recs[i].parent] = i;
        }
    auto tree = std::make_shared<Tree>();
    tree->root = drive_root;
    tree->method = "mft";
    std::vector<std::uint32_t> node_of(recs.size(), UINT32_MAX);
    Node top;
    top.name = drive_root;
    tree->nodes.push_back(std::move(top));
    node_of[kRoot] = 0;
    std::vector<Totals> parts(1);
    std::vector<File> heap;
    for (std::uint32_t qi = 0; qi < tree->nodes.size(); ++qi) {   // breadth first: nodes grow as folders are found
        std::uint32_t rec_no = UINT32_MAX;
        if (qi == 0) rec_no = kRoot;
        else rec_no = static_cast<std::uint32_t>(tree->nodes[qi].nfiles);   // (the record number, parked here until now)
        tree->nodes[qi].nfiles = 0;
        heap.clear();
        std::vector<std::uint32_t> kids;
        for (std::uint32_t c = first_kid[rec_no]; c != UINT32_MAX; c = next[c]) {
            const Rec& x = recs[c];
            std::wstring name(names.data() + x.name_at, x.name_len);
            if (x.kind == 2) {
                Node k;
                k.name = std::move(name);
                k.parent = qi;
                k.nfiles = c;
                kids.push_back(static_cast<std::uint32_t>(tree->nodes.size()));
                tree->nodes.push_back(std::move(k));
            } else if (x.kind == 1) {
                count_file(parts[0], tree->nodes[qi], qi, name, x.size, x.alloc, heap);
                if (x.extra_links) {
                    links += x.extra_links;
                    link_bytes += x.size * x.extra_links;
                }
            }
        }
        std::sort(heap.begin(), heap.end(), [](const File& a, const File& b) { return a.size > b.size; });
        tree->nodes[qi].files = heap;
        tree->nodes[qi].kids = std::move(kids);
    }
    tree->hardlinks = links;
    tree->hardlink_bytes = link_bytes;
    finish(*tree, parts);
    tree->seconds = std::chrono::duration<double>(clock_t_::now() - started).count();
    if (progress) progress(tree->files, tree->size, drive_root);
    return tree;
}

std::shared_ptr<Tree> scan(const std::wstring& root, const std::atomic<bool>* cancel, const Progress& progress, bool try_mft) {
    const bool drive_root = root.size() == 3 && root[1] == L':' && root[2] == L'\\';
    if (try_mft && drive_root && win::is_admin()) {
        try {
            return read_mft(root, cancel, progress);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::exception&) {
            // not NTFS, or the table couldn't be read: walk instead
        }
    }
    return walk(root, cancel, progress);
}

void remove_node(Tree& t, std::uint32_t node) {
    if (node == 0 || node >= t.nodes.size()) return;
    const Node& n = t.nodes[node];
    const std::uint64_t size = n.size, alloc = n.alloc, files = n.all_files;
    for (std::uint32_t p = n.parent; p < t.nodes.size(); p = t.nodes[p].parent) {
        t.nodes[p].size -= std::min(size, t.nodes[p].size);
        t.nodes[p].alloc -= std::min(alloc, t.nodes[p].alloc);
        t.nodes[p].all_files -= std::min(files, t.nodes[p].all_files);
        if (p == 0) break;
    }
    auto& kids = t.nodes[n.parent].kids;
    kids.erase(std::remove(kids.begin(), kids.end(), node), kids.end());
    t.largest.erase(std::remove_if(t.largest.begin(), t.largest.end(),
                                   [&](const Big& b) {
                                       for (std::uint32_t p = b.node; p < t.nodes.size(); p = t.nodes[p].parent) {
                                           if (p == node) return true;
                                           if (p == 0) break;
                                       }
                                       return false;
                                   }),
                    t.largest.end());
    t.size = t.nodes[0].size;
    t.alloc = t.nodes[0].alloc;
    t.files = t.nodes[0].all_files;
}

void remove_file(Tree& t, std::uint32_t node, const std::wstring& name) {
    if (node >= t.nodes.size()) return;
    auto& files = t.nodes[node].files;
    auto it = std::find_if(files.begin(), files.end(), [&](const File& f) { return f.name == name; });
    if (it == files.end()) return;
    const std::uint64_t size = it->size;
    files.erase(it);
    if (t.nodes[node].nfiles) --t.nodes[node].nfiles;
    for (std::uint32_t p = node; p < t.nodes.size(); p = t.nodes[p].parent) {
        t.nodes[p].size -= std::min(size, t.nodes[p].size);
        if (t.nodes[p].all_files) --t.nodes[p].all_files;
        if (p == 0) break;
    }
    t.largest.erase(std::remove_if(t.largest.begin(), t.largest.end(), [&](const Big& b) { return b.node == node && b.name == name; }),
                    t.largest.end());
    t.size = t.nodes[0].size;
    t.files = t.nodes[0].all_files;
}

}  // namespace orbit::analyze
