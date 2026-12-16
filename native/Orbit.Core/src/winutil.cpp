#include "orbit/winutil.h"

#include <windows.h>
#include <objbase.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>

#include "orbit/app_info.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

namespace orbit::win {
namespace {

HKEY open_key(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix, REGSAM access,
              bool create = false) {
    HKEY root = hive == L"HKLM" ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    std::wstring path = sub;
    if (!prefix.empty()) {
        root = HKEY_CURRENT_USER;
        path = prefix + (hive == L"HKLM" ? L"\\HKLM\\" : L"\\") + sub;
    }
    HKEY k = nullptr;
    LONG rc = create ? RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, access | KEY_WOW64_64KEY, nullptr, &k, nullptr)
                     : RegOpenKeyExW(root, path.c_str(), 0, access | KEY_WOW64_64KEY, &k);
    if (rc != ERROR_SUCCESS) {
        SetLastError(static_cast<DWORD>(rc));
        return nullptr;
    }
    return k;
}

}  // namespace

void com_thread() {
    thread_local const HRESULT joined = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)joined;
}

std::string sha1_hex(const std::string& bytes) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    unsigned char digest[20]{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), 0);
            BCryptFinishHash(h, digest, sizeof digest, 0);
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned char c : digest) {
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

std::string file_hash_hex(const std::wstring& path, const wchar_t* algorithm) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    std::vector<unsigned char> digest;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, algorithm, nullptr, 0) == 0) {
        DWORD len = 0, got = 0;
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof len, &got, 0);
        digest.resize(len);
        if (len && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            std::vector<unsigned char> buf(1 << 20);
            DWORD n = 0;
            ok = true;
            for (;;) {
                if (!ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr)) {
                    ok = false;
                    break;
                }
                if (!n) break;
                BCryptHashData(h, buf.data(), n, 0);
            }
            BCryptFinishHash(h, digest.data(), len, 0);
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(f);
    if (!ok) return {};
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned char c : digest) {
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

std::wstring reg_path(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix) {
    if (prefix.empty()) return hive + L"\\" + sub;
    return L"HKCU\\" + prefix + (hive == L"HKLM" ? L"\\HKLM\\" : L"\\") + sub;
}

std::vector<std::pair<std::wstring, RegValue>> reg_values(const std::wstring& hive, const std::wstring& sub,
                                                          const std::wstring& prefix) {
    std::vector<std::pair<std::wstring, RegValue>> out;
    HKEY k = open_key(hive, sub, prefix, KEY_READ);
    if (!k) return out;
    for (DWORD i = 0;; ++i) {
        wchar_t name[16384];
        DWORD nlen = 16384, type = 0, dlen = 0;
        LONG rc = RegEnumValueW(k, i, name, &nlen, nullptr, &type, nullptr, &dlen);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS && rc != ERROR_MORE_DATA) continue;
        RegValue v;
        v.type = type;
        v.data.resize(dlen + 2);
        nlen = 16384;
        DWORD dl2 = dlen + 2;
        if (RegEnumValueW(k, i, name, &nlen, nullptr, &type, v.data.data(), &dl2) != ERROR_SUCCESS) continue;
        v.data.resize(dl2);
        out.emplace_back(std::wstring(name, nlen), std::move(v));
    }
    RegCloseKey(k);
    return out;
}

std::vector<std::wstring> reg_subkeys(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix) {
    std::vector<std::wstring> out;
    HKEY k = open_key(hive, sub, prefix, KEY_READ);
    if (!k) return out;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256];
        DWORD n = 256;
        LONG rc = RegEnumKeyExW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc == ERROR_SUCCESS) out.emplace_back(name, n);
    }
    RegCloseKey(k);
    return out;
}

std::optional<RegValue> reg_get(const std::wstring& hive, const std::wstring& sub, const std::wstring& name,
                                const std::wstring& prefix) {
    HKEY k = open_key(hive, sub, prefix, KEY_READ);
    if (!k) return std::nullopt;
    DWORD type = 0, len = 0;
    std::optional<RegValue> out;
    if (RegQueryValueExW(k, name.c_str(), nullptr, &type, nullptr, &len) == ERROR_SUCCESS) {
        RegValue v;
        v.type = type;
        v.data.resize(len + 2);
        DWORD l2 = len + 2;
        if (RegQueryValueExW(k, name.c_str(), nullptr, &type, v.data.data(), &l2) == ERROR_SUCCESS) {
            v.data.resize(l2);
            out = std::move(v);
        }
    }
    RegCloseKey(k);
    return out;
}

bool reg_key_exists(const std::wstring& hive, const std::wstring& sub, const std::wstring& prefix) {
    HKEY k = open_key(hive, sub, prefix, KEY_READ);
    if (!k) return false;
    RegCloseKey(k);
    return true;
}

long reg_set(const std::wstring& hive, const std::wstring& sub, const std::wstring& name, std::uint32_t type,
             const std::vector<std::uint8_t>& data, const std::wstring& prefix) {
    HKEY k = open_key(hive, sub, prefix, KEY_SET_VALUE, true);
    if (!k) return static_cast<long>(GetLastError());
    LONG rc = RegSetValueExW(k, name.c_str(), 0, type, data.data(), static_cast<DWORD>(data.size()));
    RegCloseKey(k);
    return rc;
}

long reg_delete_value(const std::wstring& hive, const std::wstring& sub, const std::wstring& name,
                      const std::wstring& prefix) {
    HKEY k = open_key(hive, sub, prefix, KEY_SET_VALUE);
    if (!k) return static_cast<long>(GetLastError());
    LONG rc = RegDeleteValueW(k, name.c_str());
    RegCloseKey(k);
    return rc;
}

std::wstring reg_string(const RegValue& v) {
    if (v.type != REG_SZ && v.type != REG_EXPAND_SZ) return {};
    std::wstring s(reinterpret_cast<const wchar_t*>(v.data.data()), v.data.size() / sizeof(wchar_t));
    while (!s.empty() && s.back() == L'\0') s.pop_back();
    return s;
}

std::wstring long_hive(const std::wstring& key) {
    if (key.rfind(L"HKCU\\", 0) == 0) return L"HKEY_CURRENT_USER\\" + key.substr(5);
    if (key.rfind(L"HKLM\\", 0) == 0) return L"HKEY_LOCAL_MACHINE\\" + key.substr(5);
    return key;
}

bool write_reg_file(const std::wstring& file, const std::wstring& key_path_long, const std::wstring& name,
                    const RegValue& v) {
    auto quote = [](const std::wstring& s) {
        std::wstring o = L"\"";
        for (wchar_t c : s) {
            if (c == L'\\' || c == L'"') o += L'\\';
            o += c;
        }
        return o + L"\"";
    };
    std::wstring text = L"Windows Registry Editor Version 5.00\r\n\r\n[" + key_path_long + L"]\r\n" + quote(name) + L"=";
    if (v.type == REG_SZ) {
        text += quote(reg_string(v));
    } else if (v.type == REG_DWORD && v.data.size() >= 4) {
        wchar_t buf[16];
        swprintf_s(buf, L"dword:%08x", *reinterpret_cast<const std::uint32_t*>(v.data.data()));
        text += buf;
    } else {
        wchar_t head[16];
        if (v.type == REG_BINARY)
            swprintf_s(head, L"hex:");
        else
            swprintf_s(head, L"hex(%x):", v.type);
        text += head;
        for (size_t i = 0; i < v.data.size(); ++i) {
            wchar_t b[4];
            swprintf_s(b, L"%02x", v.data[i]);
            text += b;
            if (i + 1 < v.data.size()) text += L",";
        }
    }
    text += L"\r\n";
    std::ofstream f(std::filesystem::path(file), std::ios::binary);
    if (!f) return false;
    f.write("\xFF\xFE", 2);
    f.write(reinterpret_cast<const char*>(text.data()), static_cast<std::streamsize>(text.size() * sizeof(wchar_t)));
    return static_cast<bool>(f);
}

std::wstring backup_file(const std::wstring& name, const std::wstring& ext) {
    const auto base = settings_path();
    std::filesystem::path dir = base ? base->parent_path() / L"Backups" : std::filesystem::temp_directory_path() / L"Backups";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::wstring safe;
    for (wchar_t c : name) safe += (std::iswalnum(c) || c == L'.' || c == L'-') ? c : L'_';
    if (safe.size() > 120) safe = safe.substr(safe.size() - 120);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u-%03u_", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
               t.wMilliseconds);
    return (dir / (std::wstring(stamp) + safe + ext)).wstring();
}

namespace {
std::vector<std::uint8_t> version_block(const std::wstring& path) {
    DWORD dummy = 0, size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, path.c_str(), &dummy);
    std::vector<std::uint8_t> buf;
    if (!size) return buf;
    buf.resize(size);
    if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, path.c_str(), 0, size, buf.data())) buf.clear();
    return buf;
}
}  // namespace

std::wstring file_version_string(const std::wstring& path, const wchar_t* field) {
    auto buf = version_block(path);
    if (buf.empty()) return {};
    struct Lang {
        WORD lang, cp;
    }* langs = nullptr;
    UINT len = 0;
    std::vector<std::pair<WORD, WORD>> tries;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &len))
        for (UINT i = 0; i < len / sizeof(Lang); ++i) tries.emplace_back(langs[i].lang, langs[i].cp);
    tries.emplace_back(WORD(0x0409), WORD(0x04B0));
    tries.emplace_back(WORD(0x0409), WORD(0x04E4));
    for (auto [l, c] : tries) {
        wchar_t q[128];
        swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\%s", l, c, field);
        wchar_t* val = nullptr;
        UINT n = 0;
        if (VerQueryValueW(buf.data(), q, reinterpret_cast<void**>(&val), &n) && val && n) {
            std::wstring s(val);
            while (!s.empty() && (s.back() == L' ' || s.back() == L'\0')) s.pop_back();
            return s;
        }
    }
    return {};
}

std::optional<std::vector<std::uint32_t>> file_version(const std::wstring& path) {
    auto buf = version_block(path);
    if (buf.empty()) return std::nullopt;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT n = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &n) || !fi) return std::nullopt;
    return std::vector<std::uint32_t>{HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                                      HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS)};
}

bool is_admin() {
    BOOL member = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
        CheckTokenMembership(nullptr, admins, &member);
        FreeSid(admins);
    }
    return member != FALSE;
}

namespace {

std::vector<std::uint8_t> from_hicon(HICON icon, int size) {
    std::vector<std::uint8_t> px;
    ICONINFO ii{};
    if (!GetIconInfo(icon, &ii)) return px;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = CreateCompatibleDC(nullptr);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
        HGDIOBJ old = SelectObject(dc, dib);
        std::memset(bits, 0, static_cast<size_t>(size) * size * 4);
        DrawIconEx(dc, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        px.assign(static_cast<std::uint8_t*>(bits), static_cast<std::uint8_t*>(bits) + static_cast<size_t>(size) * size * 4);
        bool any_alpha = false;
        for (size_t i = 3; i < px.size(); i += 4) any_alpha = any_alpha || px[i] != 0;
        if (!any_alpha) {   // an old icon without an alpha channel: its mask says what shows
            std::memset(bits, 0, static_cast<size_t>(size) * size * 4);
            DrawIconEx(dc, 0, 0, icon, size, size, 0, nullptr, DI_MASK);
            GdiFlush();
            const auto* m = static_cast<const std::uint8_t*>(bits);
            for (size_t i = 0; i < px.size(); i += 4) px[i + 3] = m[i] ? 0 : 255;   // (mask: white = see-through)
            for (size_t i = 0; i < px.size(); i += 4)
                if (!px[i + 3]) px[i] = px[i + 1] = px[i + 2] = 0;
        } else {           // DrawIconEx left straight alpha over black: that's premultiplied already
        }
        SelectObject(dc, old);
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return px;
}

std::vector<std::uint8_t> from_picture(const std::wstring& path, int size) {
    std::vector<std::uint8_t> px;
    com_thread();
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return px;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    UINT w = 0, h = 0;
    if (SUCCEEDED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
        // fit inside size x size, centred
        const double k = (std::min)(double(size) / w, double(size) / h);
        const UINT sw = (std::max)(1u, static_cast<UINT>(w * k + 0.5)), sh = (std::max)(1u, static_cast<UINT>(h * k + 0.5));
        if (SUCCEEDED(f->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(frame, sw, sh, WICBitmapInterpolationModeHighQualityCubic)) &&
            SUCCEEDED(f->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                       WICBitmapPaletteTypeCustom))) {
            std::vector<std::uint8_t> tmp(static_cast<size_t>(sw) * sh * 4);
            if (SUCCEEDED(conv->CopyPixels(nullptr, sw * 4, static_cast<UINT>(tmp.size()), tmp.data()))) {
                px.assign(static_cast<size_t>(size) * size * 4, 0);
                const UINT ox = (size - sw) / 2, oy = (size - sh) / 2;
                for (UINT y = 0; y < sh; ++y)
                    std::memcpy(&px[((oy + y) * size + ox) * 4], &tmp[y * sw * 4], sw * 4);
            }
        }
    }
    if (conv) conv->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    f->Release();
    return px;
}

}  // namespace

std::vector<std::uint8_t> icon_bgra(const std::wstring& path, int index, int size) {
    if (path.empty() || size <= 0) return {};
    std::wstring ext = path.size() > 4 ? path.substr(path.size() - 4) : L"";
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    if (ext != L".exe" && ext != L".dll" && ext != L".ico") return from_picture(path, size);
    HICON big = nullptr;
    if (FAILED(SHDefExtractIconW(path.c_str(), index, 0, &big, nullptr, MAKELONG(size, 0))) || !big) return {};
    auto px = from_hicon(big, size);
    DestroyIcon(big);
    return px;
}

}  // namespace orbit::win
