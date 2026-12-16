#include "orbit/zip.h"

#include <windows.h>

#include <array>
#include <filesystem>
#include <fstream>

namespace orbit::zip {
namespace {

// ---- inflate (after Mark Adler's puff.c: canonical Huffman codes decoded a bit at a time) ----
struct Bits {
    const std::uint8_t* p;
    size_t n, pos = 0;
    std::uint32_t buf = 0;
    int cnt = 0;
    std::uint32_t need(int k) {
        while (cnt < k) {
            if (pos >= n) throw Error("the compressed data ends too soon");
            buf |= std::uint32_t(p[pos++]) << cnt;
            cnt += 8;
        }
        std::uint32_t v = buf & ((1u << k) - 1);
        buf >>= k;
        cnt -= k;
        return v;
    }
};

struct Huffman {
    std::array<std::uint16_t, 16> count{};
    std::array<std::uint16_t, 288> symbol{};
};

// Returns 0 when complete, > 0 when incomplete (allowed only for a single-code distance table), < 0 when over-subscribed.
int build(Huffman& h, const std::uint16_t* length, int n) {
    h.count.fill(0);
    for (int s = 0; s < n; ++s) ++h.count[length[s]];
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len < 16; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    std::array<std::uint16_t, 16> offs{};
    for (int len = 1; len < 15; ++len) offs[len + 1] = static_cast<std::uint16_t>(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s)
        if (length[s] != 0) h.symbol[offs[length[s]]++] = static_cast<std::uint16_t>(s);
    return left;
}

int decode(Bits& b, const Huffman& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; ++len) {
        code |= static_cast<int>(b.need(1));
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    throw Error("the compressed data is damaged (bad code)");
}

constexpr std::uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::uint16_t kDistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                         193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void codes(Bits& b, std::string& out, const Huffman& lens, const Huffman& dists, size_t limit) {
    for (;;) {
        int sym = decode(b, lens);
        if (sym < 256) {
            if (out.size() >= limit) throw Error("the unpacked data is too large");
            out.push_back(static_cast<char>(sym));
        } else if (sym == 256) {
            return;
        } else {
            sym -= 257;
            if (sym >= 29) throw Error("the compressed data is damaged (bad length)");
            size_t len = kLenBase[sym] + b.need(kLenExtra[sym]);
            int ds = decode(b, dists);
            if (ds >= 30) throw Error("the compressed data is damaged (bad distance)");
            size_t dist = kDistBase[ds] + b.need(kDistExtra[ds]);
            if (dist > out.size()) throw Error("the compressed data is damaged (distance too far back)");
            if (out.size() + len > limit) throw Error("the unpacked data is too large");
            size_t from = out.size() - dist;
            for (size_t i = 0; i < len; ++i) out.push_back(out[from + i]);
        }
    }
}

void fixed_block(Bits& b, std::string& out, size_t limit) {
    static const auto tables = [] {
        std::pair<Huffman, Huffman> t;
        std::uint16_t len[288];
        int s = 0;
        for (; s < 144; ++s) len[s] = 8;
        for (; s < 256; ++s) len[s] = 9;
        for (; s < 280; ++s) len[s] = 7;
        for (; s < 288; ++s) len[s] = 8;
        build(t.first, len, 288);
        for (s = 0; s < 30; ++s) len[s] = 5;
        build(t.second, len, 30);
        return t;
    }();
    codes(b, out, tables.first, tables.second, limit);
}

void dynamic_block(Bits& b, std::string& out, size_t limit) {
    static constexpr std::uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int nlen = static_cast<int>(b.need(5)) + 257;
    int ndist = static_cast<int>(b.need(5)) + 1;
    int ncode = static_cast<int>(b.need(4)) + 4;
    if (nlen > 286 || ndist > 30) throw Error("the compressed data is damaged (bad counts)");
    std::uint16_t lengths[320]{};
    for (int i = 0; i < ncode; ++i) lengths[order[i]] = static_cast<std::uint16_t>(b.need(3));
    Huffman lencode, distcode;
    if (build(lencode, lengths, 19) != 0) throw Error("the compressed data is damaged (bad code lengths)");
    int index = 0;
    while (index < nlen + ndist) {
        int sym = decode(b, lencode);
        if (sym < 16) {
            lengths[index++] = static_cast<std::uint16_t>(sym);
            continue;
        }
        std::uint16_t len = 0;
        int repeat;
        if (sym == 16) {
            if (index == 0) throw Error("the compressed data is damaged (repeat with nothing before)");
            len = lengths[index - 1];
            repeat = 3 + static_cast<int>(b.need(2));
        } else if (sym == 17) {
            repeat = 3 + static_cast<int>(b.need(3));
        } else {
            repeat = 11 + static_cast<int>(b.need(7));
        }
        if (index + repeat > nlen + ndist) throw Error("the compressed data is damaged (too many lengths)");
        while (repeat--) lengths[index++] = len;
    }
    if (lengths[256] == 0) throw Error("the compressed data is damaged (no end code)");
    int err = build(lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) throw Error("the compressed data is damaged (bad literal codes)");
    err = build(distcode, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) throw Error("the compressed data is damaged (bad distance codes)");
    codes(b, out, lencode, distcode, limit);
}

std::uint16_t u16(std::string_view s, size_t at) {
    if (at + 2 > s.size()) throw Error("the zip file is cut short");
    return static_cast<std::uint16_t>(std::uint8_t(s[at]) | std::uint8_t(s[at + 1]) << 8);
}
std::uint32_t u32(std::string_view s, size_t at) {
    return u16(s, at) | std::uint32_t(u16(s, at + 2)) << 16;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

}  // namespace

std::string inflate(std::string_view data, size_t limit) {
    Bits b{reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
    std::string out;
    int last;
    do {
        last = static_cast<int>(b.need(1));
        int type = static_cast<int>(b.need(2));
        if (type == 0) {
            b.buf = 0;
            b.cnt = 0;   // to the next whole byte
            if (b.pos + 4 > b.n) throw Error("the compressed data ends too soon");
            unsigned len = b.p[b.pos] | b.p[b.pos + 1] << 8;
            unsigned nlen = b.p[b.pos + 2] | b.p[b.pos + 3] << 8;
            b.pos += 4;
            if (len != (~nlen & 0xFFFF)) throw Error("the compressed data is damaged (stored length)");
            if (b.pos + len > b.n) throw Error("the compressed data ends too soon");
            if (out.size() + len > limit) throw Error("the unpacked data is too large");
            out.append(reinterpret_cast<const char*>(b.p + b.pos), len);
            b.pos += len;
        } else if (type == 1) {
            fixed_block(b, out, limit);
        } else if (type == 2) {
            dynamic_block(b, out, limit);
        } else {
            throw Error("the compressed data is damaged (block type 3)");
        }
    } while (!last);
    return out;
}

std::uint32_t crc32(std::string_view data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t c = 0xFFFFFFFFu;
    for (char ch : data) c = table[(c ^ std::uint8_t(ch)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::vector<Entry> entries(std::string_view zip) {
    if (zip.size() < 22) throw Error("not a zip file");
    size_t end = std::string_view::npos;
    size_t lowest = zip.size() > 22 + 65535 ? zip.size() - 22 - 65535 : 0;
    for (size_t at = zip.size() - 22 + 1; at-- > lowest;)
        if (u32(zip, at) == 0x06054b50) {
            end = at;
            break;
        }
    if (end == std::string_view::npos) throw Error("not a zip file");
    std::uint16_t count = u16(zip, end + 10);
    std::uint32_t cd_offset = u32(zip, end + 16);
    if (count == 0xFFFF || cd_offset == 0xFFFFFFFFu) throw Error("zip64 files aren't supported");
    std::vector<Entry> out;
    size_t at = cd_offset;
    for (unsigned i = 0; i < count; ++i) {
        if (u32(zip, at) != 0x02014b50) throw Error("the zip's directory is damaged");
        Entry e;
        e.flags = u16(zip, at + 8);
        e.method = u16(zip, at + 10);
        e.crc = u32(zip, at + 16);
        e.packed = u32(zip, at + 20);
        e.size = u32(zip, at + 24);
        std::uint16_t nlen = u16(zip, at + 28), xlen = u16(zip, at + 30), clen = u16(zip, at + 32);
        e.offset = u32(zip, at + 42);
        if (e.packed == 0xFFFFFFFFu || e.size == 0xFFFFFFFFu || e.offset == 0xFFFFFFFFu)
            throw Error("zip64 files aren't supported");
        if (at + 46 + nlen > zip.size()) throw Error("the zip file is cut short");
        e.name.assign(zip.substr(at + 46, nlen));
        out.push_back(std::move(e));
        at += 46 + size_t(nlen) + xlen + clen;
    }
    return out;
}

std::string read(std::string_view zip, const Entry& e) {
    if (e.flags & 1) throw Error("encrypted zip entries aren't supported");
    size_t at = static_cast<size_t>(e.offset);
    if (u32(zip, at) != 0x04034b50) throw Error("the zip entry " + e.name + " is damaged");
    size_t data = at + 30 + u16(zip, at + 26) + u16(zip, at + 28);
    if (data + e.packed > zip.size()) throw Error("the zip file is cut short");
    std::string_view packed = zip.substr(data, static_cast<size_t>(e.packed));
    std::string out;
    if (e.method == 0) {
        out.assign(packed);
    } else if (e.method == 8) {
        out = inflate(packed, static_cast<size_t>(e.size) + 1);
    } else {
        throw Error("the zip entry " + e.name + " uses an unsupported compression method");
    }
    if (out.size() != e.size || crc32(out) != e.crc) throw Error("the zip entry " + e.name + " fails its check");
    return out;
}

std::string read(std::string_view zip, const std::string& name) {
    for (auto& e : entries(zip))
        if (e.name == name) return read(zip, e);
    throw Error("the zip has no " + name);
}

void extract(std::string_view zip, const std::wstring& folder) {
    namespace fs = std::filesystem;
    auto list = entries(zip);
    fs::path root = fs::weakly_canonical(fs::absolute(folder));
    std::vector<std::pair<fs::path, const Entry*>> plan;
    for (auto& e : list) {
        std::wstring rel = widen(e.name);
        fs::path target = fs::weakly_canonical(root / fs::path(rel).relative_path());
        auto r = target.lexically_relative(root);
        if (fs::path(rel).has_root_name() || fs::path(rel).has_root_directory() || r.empty() ||
            r.native().starts_with(L".."))
            throw Error("the package contains an unsafe path");
        plan.emplace_back(target, &e);
    }
    fs::create_directories(root);
    for (auto& [target, e] : plan) {
        if (!e->name.empty() && e->name.back() == '/') {
            fs::create_directories(target);
            continue;
        }
        fs::create_directories(target.parent_path());
        std::string bytes = read(zip, *e);
        std::ofstream f(target, std::ios::binary);
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!f) throw Error("couldn't write " + e->name);
    }
}

}  // namespace orbit::zip
