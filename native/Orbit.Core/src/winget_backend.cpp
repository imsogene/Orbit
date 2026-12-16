// winget through its command line (the Python app's way), the shared helpers, and choosing a backend.
#include "orbit/winget_backend.h"

#include <windows.h>

#include <chrono>
#include <map>
#include <mutex>
#include <regex>
#include <thread>

#include "orbit/process.h"
#include "orbit/winget.h"

namespace orbit::wg {
namespace {

constexpr std::uint32_t kNoUpgrade = 0x8A15002B;   // "no applicable upgrade"
constexpr std::uint32_t kRestart1 = 0x8A150109, kRestart2 = 0x8A15010B;

bool icontains(const std::string& hay, const std::string& needle) {
    auto low = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    return low(hay).find(low(needle)) != std::string::npos;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string hex32(std::uint32_t v) {
    char buf[16];
    snprintf(buf, sizeof buf, "0x%08x", v);
    return buf;
}

// pdu_core.winget_progress: what one output line says about how far it got.
std::optional<std::pair<std::string, double>> line_progress(const std::string& line) {
    static const std::regex bar(R"(([\d.]+)\s*(B|KB|MB|GB)\s*/\s*([\d.]+)\s*(B|KB|MB|GB))");
    static const std::regex pct(R"((\d{1,3})\s*%)");
    auto unit = [](const std::string& u) {
        return u == "B" ? 1.0 : u == "KB" ? 1024.0 : u == "MB" ? 1048576.0 : 1073741824.0;
    };
    std::smatch m;
    if (std::regex_search(line, m, bar)) {
        double got = std::atof(m[1].str().c_str()) * unit(m[2]);
        double full = std::atof(m[3].str().c_str()) * unit(m[4]);
        return std::pair<std::string, double>{"download", full > 0 ? (std::min)(1.0, (std::max)(0.0, got / full)) : -1.0};
    }
    std::string low = line;
    for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low.rfind("downloading", 0) == 0) return std::pair<std::string, double>{"download", -1.0};
    if (low.find("starting package install") != std::string::npos || low.rfind("installing", 0) == 0)
        return std::pair<std::string, double>{"install", -1.0};
    if (low.find("successfully installed") != std::string::npos) return std::pair<std::string, double>{"install", 1.0};
    if (std::regex_search(line, m, pct) &&
        (line.find("\xE2\x96\x88") != std::string::npos || line.find("\xE2\x96\x92") != std::string::npos))
        return std::pair<std::string, double>{"", (std::min)(1.0, std::atoi(m[1].str().c_str()) / 100.0)};
    return std::nullopt;
}

bool is_noise(const std::string& line) {
    static const std::regex spinner(R"([-\\|/\s]+)");
    if (line.empty() || std::regex_match(line, spinner)) return true;
    for (const char* ch : {"\xE2\x96\x88", "\xE2\x96\x92", "\xE2\x94\x81", "\xE2\x95\xB8", "\xE2\x95\xBA"})
        if (line.find(ch) != std::string::npos) return true;
    return false;
}

class CliBackend final : public Backend {
public:
    std::string kind() const override { return "cli"; }

    ListResult list(const std::atomic<bool>* cancel) override {
        if (!winget_available())
            throw std::runtime_error(
                "winget (Windows Package Manager) was not found. Install 'App Installer' from the Microsoft Store, "
                "then check again.");
        ListResult r;
        auto up = run_cmd({"winget", "upgrade", "--accept-source-agreements"}, std::chrono::seconds(300));
        auto table = parse_winget_table(up.out);
        if (!table.saw_table) {
            static const std::regex none("No installed package|No applicable", std::regex::icase);
            if (!(std::regex_search(up.out, none) || up.exit_code == 0 || up.exit_code == kNoUpgrade))
                throw std::runtime_error("winget gave output this app could not read (code " + hex32(up.exit_code) +
                                         "): " + trim(trim(up.out).empty() ? up.err : up.out).substr(0, 200));
            r.note = "winget reports no available upgrades.";
        }
        for (auto& it : table.items) {
            Pkg p{it.id, it.name, it.installed, it.available, it.source, it.explicit_, it.truncated};
            // winget's second table ("require explicit targeting") is laid out a little differently,
            // so its last two columns can run together: "1.0.9274  winget"
            std::string av = trim(p.available);
            size_t gap = av.find_first_of(" \t");
            if (trim(p.source).empty() && gap != std::string::npos) {
                std::string last = trim(av.substr(av.find_last_of(" \t") + 1));
                p.available = av.substr(0, gap);
                if (last == "winget" || last == "msstore") p.source = last;
            }
            r.upgrades.push_back(p);
        }
        if (cancel && cancel->load()) return r;

        std::map<std::string, bool> waiting;
        for (auto& p : r.upgrades)
            if (!p.id.empty()) waiting[norm_lower(p.id)] = true;
        try {
            auto ls = run_cmd({"winget", "list", "--accept-source-agreements"}, std::chrono::seconds(300));
            auto lt = parse_winget_table(ls.out);
            for (auto& it : lt.items) {
                std::string src = norm_lower(trim(it.source));
                if (it.truncated || waiting.count(norm_lower(it.id))) continue;
                bool none_newer = trim(it.available).empty();
                std::string idup = it.id;
                for (auto& c : idup) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                Pkg p{it.id, it.name, it.installed, "", it.source, false, false};
                if (src == "msstore" && idup.rfind("XP", 0) == 0 && none_newer)
                    r.untracked.push_back(p);   // a desktop app listed in the Store: the Store doesn't update it
                else if ((src == "winget" || src == "msstore") && none_newer)
                    r.current.push_back(p);
                else if (src.empty() && idup.rfind("ARP\\", 0) == 0)
                    r.untracked.push_back(p);
            }
            if (!lt.saw_table) r.note += std::string(r.note.empty() ? "" : " ") + "Couldn't read the list of up-to-date programs.";
        } catch (const std::exception& e) {
            r.note += std::string(r.note.empty() ? "" : " ") + "Couldn't read the list of up-to-date programs (" + e.what() + ").";
        }
        return r;
    }

    std::optional<Found> find_by_name(const std::string& name) override {
        // winget sometimes fails outright when several searches run at once (0x8A150001, no output):
        // retried, and an error if it keeps failing, so it's never taken (or cached) as "not found".
        CommandResult res;
        bool ok = false;
        static const std::regex none("No package found", std::regex::icase);
        for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
            res = run_cmd({"winget", "search", "--name", name, "--source", "winget", "--accept-source-agreements",
                           "--disable-interactivity"},
                          std::chrono::seconds(90));
            ok = res.exit_code == 0 || res.exit_code == 0x8A150014 || std::regex_search(res.out, none);
            if (!ok) std::this_thread::sleep_for(std::chrono::milliseconds(400 + attempt * 800));
        }
        if (!ok) throw std::runtime_error("winget search failed (" + hex32(res.exit_code) + ")");
        std::string want = norm_app(name);
        for (auto& it : parse_winget_table(res.out, 3).items) {
            if (norm_app(it.name) == want && has_version(it.installed) && !it.truncated)
                return Found{it.id, it.installed, it.name};
        }
        return std::nullopt;
    }

    std::optional<std::string> latest_version(const std::string& id) override {
        // (several winget calls at once sometimes fail outright with no output: tried again)
        static const std::regex ver(R"(^\s*Version:\s*(\S+))", std::regex::multiline);
        static const std::regex none("No package found", std::regex::icase);
        for (int attempt = 0; attempt < 4; ++attempt) {
            try {
                auto res = run_cmd({"winget", "show", "--id", id, "--exact", "--accept-source-agreements"},
                                   std::chrono::seconds(90));
                std::smatch m;
                if (std::regex_search(res.out, m, ver)) return m[1].str();
                if (std::regex_search(res.out, none)) return std::nullopt;
            } catch (const std::exception&) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(400 + attempt * 800));
        }
        return std::nullopt;
    }

    Outcome install(const std::string& id, const std::string& version, const std::string& source, bool upgrade,
                    const Progress& progress, const std::atomic<bool>* cancel) override {
        std::vector<std::string> args;
        if (upgrade) {
            args = {"winget", "upgrade", "--id", id, "--exact", "--silent", "--accept-package-agreements",
                    "--accept-source-agreements"};
        } else {
            args = {"winget", "install", "--id", id, "--exact"};
            if (!version.empty()) args.insert(args.end(), {"--version", version});
            args.insert(args.end(), {"--silent", "--accept-package-agreements", "--accept-source-agreements",
                                     "--disable-interactivity"});
            if (source == "winget" || source == "msstore") args.insert(args.end(), {"--source", source});
        }
        Outcome o;
        try {
            o.code = run_streaming(
                args,
                [&](const std::string& raw) {
                    std::string line = trim(raw);
                    if (progress && !line.empty())
                        if (auto p = line_progress(line)) progress(p->first, p->second);
                    if (is_noise(line)) return;
                    o.lines.push_back(line);
                    if (o.lines.size() > 12) o.lines.erase(o.lines.begin());
                },
                cancel);
        } catch (const CommandNotFound&) {
            o.reason = "It couldn't be started.";
            return o;
        } catch (const CommandTimeout&) {
            o.reason = "winget didn't finish in 30 minutes.";
            return o;
        }
        if (cancel && cancel->load()) {
            o.reason = "Stopped.";
            return o;
        }
        o.restart = o.code == kRestart1 || o.code == kRestart2;
        o.ok = o.code == 0 || o.restart;
        for (auto& l : o.lines)
            if (icontains(l, "already installed")) o.already = true;
        if (o.code == kNoUpgrade) o.already = true;
        if (!o.ok) o.reason = failure_reason(o.code, 0, o.lines);
        return o;
    }

private:
    static std::string norm_lower(std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }
    static bool has_version(const std::string& v) {
        std::string t = norm_lower(trim(v));
        return v.find_first_of("0123456789") != std::string::npos && t != "unknown" && t != "-";
    }
};

std::mutex g_mu;
std::shared_ptr<Backend> g_backend;

}  // namespace

std::string norm_app(const std::string& name) {
    std::string out;
    bool gap = false;
    for (unsigned char c : name) {
        char l = static_cast<char>(std::tolower(c));
        if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9')) {
            if (gap && !out.empty()) out += ' ';
            gap = false;
            out += l;
        } else {
            gap = true;
        }
    }
    return out;
}

bool winget_available() {
    try {
        return run_cmd({"winget", "--version"}, std::chrono::seconds(30)).exit_code == 0;
    } catch (const std::exception&) {
        return false;
    }
}

std::string failure_reason(std::uint32_t code, std::uint32_t installer_code, const std::vector<std::string>& lines) {
    static const std::map<std::uint32_t, const char*> winget_reasons{
        {0x8A15007D, "Installed for your account only: winget won't update it as administrator. Update it inside the app."},
        {0x8A15002B, "winget has no newer version for this install yet. Use Download to get it from the publisher."},
        {0x8A150101, "The program is running. Close it, then try again."},
        {0x8A150103, "A file it needs is in use. Close the program or restart, then try again."},
        {0x8A150102, "Another installation is running. Wait for it to finish, then try again."},
        {0x8A150105, "There isn't enough free disk space."},
        {0x8A150107, "The installer needs an internet connection."},
        {0x8A15010A, "Restart your PC first, then try again."},
        {0x8A15010C, "The installation was cancelled."},
        {0x8A15010D, "Installed in a way this update can't replace (another edition?). Use Download instead."},
        {0x8A15010E, "A newer version is already installed."},
        {0x8A15010F, "Blocked by your organisation's policy."},
        {0x8A150008, "The download failed. Check your connection and try again."},
        {0x8A150011, "The installer didn't match what winget expected. Try again later, or use Download."},
    };
    static const std::map<long long, const char*> msi_reasons{
        {1602, "The installation was cancelled."},
        {1603, "The installer failed. Close the program or restart your PC, then try again."},
        {1618, "Another installation is running. Wait for it to finish, then try again."},
        {1638, "Another version is installed in a way this update can't replace. Use Download instead."},
    };
    auto installer = [&](long long n) {
        auto it = msi_reasons.find(n);
        return it != msi_reasons.end() ? std::string(it->second)
                                       : "The program's installer stopped with exit code " + std::to_string(n) + ".";
    };
    static const std::regex exit_re(R"([Ii]nstaller failed with exit code:?\s*(-?\d+))");
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        std::smatch m;
        if (std::regex_search(*it, m, exit_re)) return installer(std::atoll(m[1].str().c_str()));
    }
    if (installer_code) return installer(static_cast<long long>(installer_code));
    if (auto it = winget_reasons.find(code); it != winget_reasons.end()) return it->second;
    try {   // winget explains its own codes
        char buf[16];
        snprintf(buf, sizeof buf, "0x%x", code);
        auto res = run_cmd({"winget", "error", buf}, std::chrono::seconds(20));
        static const std::regex why(R"(0x[0-9a-fA-F]+\s*:\s*\S+\s+(.+))");
        std::smatch m;
        if (std::regex_search(res.out, m, why)) return trim(m[1].str());
    } catch (const std::exception&) {
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it)
        if (it->size() > 8) return trim(*it).substr(0, 200);
    char buf[64];
    snprintf(buf, sizeof buf, "It stopped with exit code %#x.", code);
    return buf;
}

std::shared_ptr<Backend> make_cli_backend() { return std::make_shared<CliBackend>(); }

std::shared_ptr<Backend> backend() {
    std::lock_guard lock(g_mu);
    if (!g_backend) g_backend = make_cli_backend();
    return g_backend;
}

void set_backend(std::shared_ptr<Backend> b) {
    std::lock_guard lock(g_mu);
    g_backend = std::move(b);
}

}  // namespace orbit::wg
