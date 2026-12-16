#include "orbit/format.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

#include "orbit/fs.h"

namespace orbit {

namespace {

std::string printf_str(const char* fmt, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, fmt, v);
    return buf;
}

// f"{v:,.0f}": the rounded number with commas.
std::string commas_0f(double v) {
    std::string s = printf_str("%.0f", v);
    bool neg = !s.empty() && s[0] == '-';
    std::string digits = neg ? s.substr(1) : s;
    std::string out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return neg ? "-" + out : out;
}

std::vector<std::wstring> split_sep(const std::wstring& s) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (true) {
        size_t k = s.find(L'\\', start);
        out.push_back(s.substr(start, k == std::wstring::npos ? std::wstring::npos : k - start));
        if (k == std::wstring::npos) break;
        start = k + 1;
    }
    return out;
}

std::vector<std::wstring> kept_parts(const std::vector<std::wstring>& parts) {
    std::vector<std::wstring> out;
    for (const auto& c : parts)
        if (!c.empty() && c != L".") out.push_back(c);
    return out;
}

bool list_less(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b) {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
                                        [](const std::wstring& x, const std::wstring& y) { return fs::py_less(x, y); });
}

std::wstring slashes(std::wstring p) {
    std::replace(p.begin(), p.end(), L'/', L'\\');
    return p;
}

}  // namespace

std::string commas(std::int64_t n) {
    const std::string digits = std::to_string(n < 0 ? -(n + 1) + 1ULL : static_cast<unsigned long long>(n));
    std::string out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return n < 0 ? "-" + out : out;
}

std::string fmt_disk(std::int64_t n) {
    static const struct {
        const char* unit;
        double div;
    } units[] = {{"TB", 1099511627776.0}, {"GB", 1073741824.0}, {"MB", 1048576.0}, {"KB", 1024.0}};
    for (const auto& u : units) {
        if (static_cast<double>(n) >= u.div) {
            const double v = static_cast<double>(n) / u.div;
            return (v < 100 ? printf_str("%.1f", v) : commas_0f(v)) + " " + u.unit;
        }
    }
    return std::to_string(n) + " B";
}

std::string fmt_bytes(double n, int digits) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    for (int i = 0; i < 5; ++i) {
        if (n < 1024 || i == 4) {
            if (i < 2) return printf_str("%.0f", n) + " " + units[i];
            char fmt[16];
            std::snprintf(fmt, sizeof fmt, "%%.%df", digits);
            return printf_str(fmt, n) + " " + units[i];
        }
        n /= 1024.0;
    }
    return {};
}

std::string fmt_clean_size(std::int64_t n) {
    return n ? fmt_bytes(static_cast<double>(n)) : "Zero KB";
}

std::string plural(std::int64_t n, const std::string& word) {
    return commas(n) + " " + word + (n == 1 ? "" : "s");
}

std::string fmt_age(double days) {
    if (days < 1) return "today";
    if (days < 2) return "yesterday";
    if (days < 60) return std::to_string(static_cast<long long>(days)) + " days ago";
    if (days < 730) return std::to_string(static_cast<long long>(std::floor(days / 30))) + " months ago";
    return std::to_string(static_cast<long long>(std::floor(days / 365))) + " years ago";
}

std::wstring commonpath(const std::vector<std::wstring>& paths) {
    if (paths.empty()) throw std::invalid_argument("commonpath() arg is an empty sequence");
    std::vector<fs::Root> splits;
    for (const auto& p : paths) splits.push_back(fs::splitroot(fs::py_lower(slashes(p))));
    for (const auto& s : splits)
        if (s.root != splits[0].root) throw std::invalid_argument("Can't mix absolute and relative paths");
    for (const auto& s : splits)
        if (s.drive != splits[0].drive) throw std::invalid_argument("Paths don't have the same drive");
    const fs::Root first = fs::splitroot(slashes(paths[0]));
    std::vector<std::wstring> common = kept_parts(split_sep(first.tail));
    std::vector<std::vector<std::wstring>> split_paths;
    for (const auto& s : splits) split_paths.push_back(kept_parts(split_sep(s.tail)));
    const auto& s1 = *std::min_element(split_paths.begin(), split_paths.end(), list_less);
    const auto& s2 = *std::max_element(split_paths.begin(), split_paths.end(), list_less);
    size_t keep = s1.size();
    for (size_t i = 0; i < s1.size(); ++i) {
        if (s1[i] != s2[i]) {
            keep = i;
            break;
        }
    }
    common.resize((std::min)(keep, common.size()));
    std::wstring out = first.drive + first.root;
    for (size_t i = 0; i < common.size(); ++i) out += (i ? L"\\" : L"") + common[i];
    return out;
}

std::wstring clean_item_where(const Json& it) {
    std::vector<std::wstring> paths;
    if (it.contains("paths") && it["paths"].is_array() && !it["paths"].empty()) {
        for (const auto& p : it["paths"]) paths.push_back(fs::wide(p.get<std::string>()));
    } else if (it.contains("path") && it["path"].is_string() && !it["path"].get<std::string>().empty()) {
        paths.push_back(fs::wide(it["path"].get<std::string>()));
    }
    if (paths.empty()) {
        if (it.contains("drive") && it["drive"].is_string() && !it["drive"].get<std::string>().empty())
            return fs::join(fs::wide(it["drive"].get<std::string>()), L"$Recycle.Bin");
        return L"";
    }
    if (paths.size() == 1) return fs::normpath(paths[0]);
    try {
        return fs::normpath(commonpath(paths));
    } catch (const std::invalid_argument&) {
        return fs::normpath(paths[0]);
    }
}

std::string clean_item_key(const Json& it) {
    if (it.contains("_key") && it["_key"].is_string()) return it["_key"].get<std::string>();
    std::wstring first;
    if (it.contains("paths") && it["paths"].is_array() && !it["paths"].empty())
        first = fs::wide(it["paths"][0].get<std::string>());
    else if (it.contains("path") && it["path"].is_string())
        first = fs::wide(it["path"].get<std::string>());
    if (!first.empty()) return fs::utf8(fs::normcase(fs::normpath(first)));
    if (it.contains("drive") && it["drive"].is_string() && !it["drive"].get<std::string>().empty())
        return "bin:" + fs::utf8(fs::py_lower(fs::wide(it["drive"].get<std::string>())));
    return "label:" + (it.contains("label") && it["label"].is_string() ? it["label"].get<std::string>() : std::string());
}

std::wstring tilde_home(const std::wstring& path) {
    if (path.empty()) return L"";
    std::wstring p = fs::normpath(path);
    const std::wstring home = fs::normpath(fs::expanduser(L"~"));
    if (home.size() > 3) {
        const std::wstring np = fs::normcase(p), nh = fs::normcase(home);
        if (np == nh || np.rfind(nh + L"\\", 0) == 0) p = L"~" + p.substr(home.size());
    }
    return p;
}

}  // namespace orbit
