// The Drivers engine on fakes: a fake device list, a fake Windows Update, a fake PC (restore points,
// exports, roll back, opening installers) and a fake web, with the settings, history and backups in a
// scratch folder. Nothing is searched, installed, exported, rolled back or restored on the real PC.
#include "test.h"

#include <windows.h>
#include <objbase.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "orbit/app_info.h"
#include "orbit/drivers.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/http.h"
#include "orbit/undo.h"
#include "orbit/winutil.h"
#include "orbit/zip.h"

namespace stdfs = std::filesystem;
using orbit::Json;
namespace dr = orbit::drivers;

namespace {

// Made by Python's zipfile (stored.txt stored; small.txt deflated with fixed codes; sub/big.txt, 20 722
// bytes of text, deflated with dynamic codes; a sub/ folder) and a zip with a "../evil.txt" entry.
const char* kZipHex =
    "504b03041400000000000000210031fcd64813000000130000000a00000073746f7265642e747874706c61696e2073746f7265642062797465730a50"
    "4b0304140000000800e876905dc2412435050000000300000009000000736d616c6c2e7478744b4c4a0600504b0304140000000800e876905d26be1a"
    "a9c5090000f25000000b0000007375622f6269672e7478748ddc6b6e1b490c04e0abf86a46e20d8c0d922071bcd75fc01a212cf6472a7f2c4bea99ee"
    "61f3512cb2f5fef2f3d7ebf76f4fdfde5f3fbf3e3f7d7a7e7bfefafdcbd3e79fafef2f3f9f5ebfbdbd7c7dfaf1fce9dfe72f2fd7bbf7eb8a5f2f6fbf"
    "7fdc07de87fcfef1f9f9ed252fbfdff3fe7afbf41a9933b4e96f53c4f898f5f6e6f6b75d9a0bb9dfff7acacf2fefaf9ffecc767d9a8f794d741bd9ae"
    "af236e7fafe9eeb291dcb0f2ebaaff5eff793d4470bfd5c797b7e11fffde3fbf5676dde25a5808954f10f7f878730da8b2f6a65c73bca7c67cdc6355"
    "9bdb9def97f5d7f268e5dfba8e6b81e5f36b9a58797d962ec36b7c3cfbb5fcfad8b75ba4fedc6e98e2ed0a5d5626a1dce590f71abeed4bbfbfcf7d8e"
    "c97271a9f845aea9fbf797dbb0614db947b98fcd6842bba9d0d36b91bd6d38ecff635c4881fe28f4249eff2f9c191c4eb3814b7a7975585555e08f0f"
    "da9feb0eb191b9a4aaf66ded299fbe5b1edcf42c4c6bb8c3fd6d9ba7bfb661e1da9ac5e4a7f44977db0e13af228b6942e6ddb520d0542d6a3ebb7e55"
    "155ecea3ee6e7bb6ba5fdd98f382507959f45dd9c2468bb78b4f10229a22f42018824e97ddd64fd792dbd134899bd4c6749bbadd1671af5fd05639bc"
    "6dfa7f4a2ce59a2f65f6944c5be56413c507d868536cdc84f0a2312276396594ef7296b821676986e94d958643b36985c480f2854d87337656f3c5cc"
    "191087d8f620d0da973427d5b5a0b8f7db803e498b9629deea54e2e1c25733701b5aec3037d7822d5b218286c4671583c6d3c4f755585d48ed3112c5"
    "30ed080de2f29bd951bf652d8efbe9095be4ca150e165635b9f88c50e7c9fda50376341b0251d31e6c9f9d73aeae2d24f63a6552cd32455915a049b7"
    "eb437b3486a1ee3652b30039ad02dd0f8efadde41b81a5a1d9d439646a4dd7127846584c116e86f1206412bdcb6643a79b8b5e54d6b650f51d7a9251"
    "30bd63be3b91346da2ce07d08575400421e586686223b41d55cbcf45431ecdb45af290b250148559e14ae5cc29b3faeca1f16d81ccaa9972086e2bf9"
    "83007318435eb7f4bf0adf760f7433ed714d705571f57bb75811ba1b9f31604d097af37e4d94fd2a46cd3676240eaa6635af22f2c396922f4df5147f"
    "b73429b66b83b527f7354023d940b37cd3086d1f181853cefdb52da1a98d08ad98e441ea2720b6915ad6da344d684cd51143863ff6acf43cf7173e9f"
    "9915915e44b634ad211dad989b2c496c67931067250153f74e3e71008cd62222d07a37c2f6f6085ac500a086a429c59cfb06e685c11a0390519cee49"
    "4f2bfe6fad136c239d078db49039b4a6d208d35dc4027ee1b1814a1dd006d7d29c55d394e2689a73530ac345375ded8643b03c92fdc0257d5292b34e"
    "319853d7f02d267ac422222102afcb0bb17e445a53745413a6eb14e7564e142e93fc503094e480ff1fd330c5809b8723db51275ff7105e84f511a550"
    "2ce2d9c1af81f50c7f302392ded0f1d440d41cd3e41b242b621657a3c24e7ac4ae91a9ca4cf60577a60092842c9222692d8812a30c02889d24333255"
    "c1b13f521bdbc4d947398e2ff697c985a20279fd81d19fb7df98be199b99772d17e11c995db383a43e907fb33677d6d4e562879c68add86c15d6a130"
    "a04d4b6a847a476c490e288c815b5f263d1ccf5945024c2490b1841855089cecaec2d7ed05a2939248975e81b5da221a2e8881fc0e949bb04f5cc332"
    "cc0154c289360d34e3ec6fd71215b726308ef3a00117a6889adca014f9740263cd22e86499d928864ff9b4996fec9f48fc30a82697947dd7eb66c9d0"
    "91545174c5d0bb43e561b3436c638050af076ab0d8d3b5eee100c71ba067a389d16569973e53e4662d55c4127fbd34fc00e92ac78e47ecc895d63014"
    "590411db6a73f3097b0770923ad0be3ca91bfbf9b63ba1f23487ea8b62b79646858593dfb47251386594cc4cc8128b31d4ba4f2e5e24e65008b31daf"
    "b9acbbedc4ff6fa5abae02a9c66284c702ca50a97617a9fc15baac0e186344cb72d9484101d386d2a70cf68240cb24992038f1187a77969ea3dc81d8"
    "55b7ab29631c7881a37d2db6b9d9618d14c3c66243b67038acca95efb9c1ce9c09db239dfc831669f70c5ecf31c4ad36f5c20dde240c903fa51b5617"
    "e956ae61879b31e8c9ff30996bdad6601902aca323a99dae1f0761ac7ad083c6aeee7b817fec1d8d5fa95d269aed4a98a128783c2828e139642412db"
    "9010aa7c5dfd86ed73ef555aba431c2a4f6e56c5d8011ecf40a0f95653cba08ae5e8663a43d232a3cb5611b62b8eace8c3aa1adb81b05259d141021f"
    "04c4d63eae407236f987981c71ed64c22f91b639a12eb3afe160849101d370dbc280f73adc664702bdf9d0cfa982dfdfd4b3717462008afdbd41a69a"
    "20ce1226cf1be58d99f3812942575ae6cdb9c058997d88b334a3dc21e64d3de7ad9746c1219ffe0c9e9a623ba972805ee6eb5bd842816876e923716b"
    "9193b53aa0e946e4a0d067feff1415bd06581b50378c416cb798fb3a9682650e944305fb34403b7734cd7d7b5e5ef38f4b2b8672329e0e7137600c1d"
    "0e2d2c592e6a14f338af606d7667375cbf326eae33344b53122bdeae5235e40087e830763216d4b4e1a8c77c362bd293e3eccd9a1b17ffa4ce4b2aa8"
    "91bb42cf408ff6264c95aac24191535b0f5856d7d1d66de295bd6126e7645bb12d864c328ee3b426cf6071cfb61ebc39de8499aad76b41ee2819cf27"
    "6a1ee322ef0e6a0b4a849c7d18612b50bae5f664162795fdabc3848f5aab078c2a27b5a7786ecd0317bff1556eb11b1255f3d40b19e5ee5095a24f72"
    "7aae46aa382db29c67c306e274b0be19114221b53c57cf146fb6935182970f3a9885197a17d670d0d5c71dd56eaa3d57fe6e972af205c06c24a0520e"
    "ca4386e75e9aecd589c18c9b71a52cd8c66a78c84465c87d1e9cba73b3cb5112b3aeed35ae35e127529f18dbad7abf10c1493fc0b1b70950aa67d96f"
    "edc525245137e9a25450ba33baeebfb4919d685b29b3382e00c2614b88a5cf5f894002e31ac2d0ece7b4dbc9ead034ab5fe0e0816ad62f37a659f170"
    "6956de2bec43f71f9a11d9f38de047c86d9a08e509f7679fa8746a4975ebe8e45f4c2ee90c861277b71cf0c020d36cd388ec54b58b23f23f51c99097"
    "ba6c33fda8c7dcc527bda4eae59e4d8781737966c7cf2dd91a1d99f7b8aebbfd1a50d3a521b7db4fd6ef5ddd0015cb8f980ccab051c96ab8dc1aaf40"
    "59b4fbb34e41764407bb7c04143ca34e55947db7289827ae84b742aaf6e164adbd0237879d2746173648049f53789df53cdb1c17feca079e04744451"
    "0db918253bf5eeb97574aa9a08033f68cf03c1f9c0c59264629ea73461e8533f5a7607e73490b6a2ce947d88703f82847de64a70eab9cd9aba00bbd0"
    "782cef3918ea97cc867ad8fcf3146c5c1fce642e29b5cb19032f51377e6d4717b4df5addb7336efb836eec0af88badcf9d7c82fa30412aa8bb6ee00f"
    "9683d9ff03504b0304140000000000e876905d000000000000000000000000040000007375622f504b010214001400000000000000210031fcd64813"
    "000000130000000a000000000000000000000080010000000073746f7265642e747874504b01021400140000000800e876905dc24124350500000003"
    "00000009000000000000000000000080013b000000736d616c6c2e747874504b01021400140000000800e876905d26be1aa9c5090000f25000000b00"
    "000000000000000000008001670000007375622f6269672e747874504b01021400140000000000e876905d0000000000000000000000000400000000"
    "00000000001000fd41550a00007375622f504b05060000000004000400da000000770a00000000";
const char* kEvilHex =
    "504b0304140000000800e876905d9254a9be0600000004000000060000006f6b2e7478744bcbcc4b0500504b0304140000000800e876905dfb392b82"
    "05000000030000000b0000002e2e2f6576696c2e7478744b4a4c0100504b01021400140000000800e876905d9254a9be060000000400000006000000"
    "00000000000000008001000000006f6b2e747874504b01021400140000000800e876905dfb392b8205000000030000000b0000000000000000000000"
    "80012a0000002e2e2f6576696c2e747874504b050600000000020002006d000000580000000000";

std::string unhex(const char* h) {
    std::string out;
    for (size_t i = 0; h[i] && h[i + 1]; i += 2) out += static_cast<char>(std::stoi(std::string(h + i, 2), nullptr, 16));
    return out;
}

struct Sandbox {
    stdfs::path dir;
    std::wstring old_settings;
    Sandbox() {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        GUID g;
        CoCreateGuid(&g);
        wchar_t gs[64];
        StringFromGUID2(g, gs, 64);
        dir = stdfs::path(tmp) / (std::wstring(L"orbit-drivers-test-") + std::wstring(gs).substr(1, 8));
        stdfs::create_directories(dir);
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"DRIVER_UPDATER_SETTINGS") == 0 && v) old_settings = v;
        free(v);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", (dir / L"settings.json").c_str());
        CHECK(orbit::settings_path() && orbit::settings_path()->parent_path() == dir);
    }
    ~Sandbox() {
        dr::set_wu(nullptr);
        dr::set_sys(nullptr);
        orbit::http::set_fetcher(nullptr);
        _wputenv_s(L"DRIVER_UPDATER_SETTINGS", old_settings.c_str());
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
};

Json device(const std::string& name, const std::string& klass, const std::string& provider, const std::string& version,
            const std::string& id, const std::vector<std::string>& hwids, const std::string& inf = "", unsigned problem = 0) {
    Json hw = Json::array();
    for (auto& h : hwids) hw.push_back(h);
    return {{"DeviceName", name}, {"DeviceClass", klass}, {"Manufacturer", provider}, {"DriverProviderName", provider},
            {"DriverVersion", version}, {"DeviceID", id}, {"HardWareID", hwids.empty() ? "" : hwids[0]}, {"InfName", inf},
            {"DriverDate", "2025-01-02"}, {"FriendlyName", ""}, {"HardwareIds", hw}, {"CompatibleIds", Json::array()},
            {"Problem", problem}, {"ProblemText", problem ? dr::problem_text(problem) : ""}};
}

Json fake_devices() {
    return Json::array({
        device("Intel(R) Wi-Fi 6E AX211 160MHz", "NET", "Intel", "23.10.0.1", "PCI\\VEN_8086&DEV_7AF0\\1",
               {"PCI\\VEN_8086&DEV_7AF0&SUBSYS_00948086&REV_11"}, "oem82.inf"),
        device("Realtek Audio", "MEDIA", "Realtek", "6.0.9000.1", "HDAUDIO\\FUNC_01\\1", {"HDAUDIO\\FUNC_01&VEN_10EC&DEV_0897"},
               "oem40.inf"),
        device("Realtek Audio", "MEDIA", "Realtek", "6.0.9000.1", "HDAUDIO\\FUNC_01\\2", {"HDAUDIO\\FUNC_01&VEN_10EC&DEV_0897"},
               "oem40.inf"),
        device("NVIDIA GeForce RTX 4090", "DISPLAY", "NVIDIA", "31.0.15.5222", "PCI\\VEN_10DE&DEV_2684\\4",
               {"PCI\\VEN_10DE&DEV_2684&SUBSYS_16F410DE&REV_A1"}, "oem75.inf"),
        device("PCI Device", "", "", "", "PCI\\VEN_8086&DEV_7ACC\\3", {"PCI\\VEN_8086&DEV_7ACC&SUBSYS_86941043&REV_11"}, "", 28),
        device("ACPI Fan", "SYSTEM", "Microsoft", "10.0.1", "ACPI\\PNP0C0B\\4", {"ACPI\\VEN_PNP&DEV_0C0B"}, "machine.inf"),
    });
}

// Windows Update, faked.
class FakeWu final : public dr::WuBackend {
public:
    Json list = Json::array();
    std::vector<std::string> installed_ids;
    std::map<std::string, bool> hidden;
    bool fail_install = false;
    Json search(const std::atomic<bool>* cancel) override {
        if (cancel && cancel->load()) throw std::runtime_error("unexpected");
        Json out = list;
        for (auto& u : out)
            if (hidden.count(u["id"])) u["hidden"] = hidden[u["id"]];
        return out;
    }
    dr::InstallOutcome install(const std::vector<std::string>& ids, const std::function<void(const dr::InstallProgress&)>& progress,
                               const std::atomic<bool>*, const dr::Log& log) override {
        if (fail_install) throw std::runtime_error("Install failed: installing drivers needs administrator rights");
        dr::InstallOutcome o;
        for (size_t i = 0; i < ids.size(); ++i) {
            progress({i, "download", 50, 25});
            progress({i, "install", 100, 100});
            installed_ids.push_back(ids[i]);
            const bool ok = ids[i] != "wu-bad";
            o.results[ids[i]] = Json::array({ok, ok ? "Succeeded" : "Failed"});
            (ok ? o.ok : o.failed)++;
            log(ok ? "  [OK]" : "  [FAILED]");
        }
        o.reboot = true;
        return o;
    }
    void set_hidden(const std::string& id, bool h) override { hidden[id] = h; }
};

Json wu_update(const std::string& id, const std::string& model, const std::string& hwid, const std::string& klass = "MEDIA") {
    return {{"id", id}, {"title", "Realtek - " + klass + " - 6.0.9500.1"}, {"manufacturer", "Realtek"}, {"model", model},
            {"klass", klass}, {"date", "2026-05-01"}, {"size", "12.0 MB"}, {"hwid", hwid}, {"provider", "Realtek"},
            {"hidden", false}, {"source", "wu"}};
}

// The PC, faked.
class FakeSys final : public dr::System {
public:
    Json list = fake_devices();
    std::vector<std::string> restore_points, exports, opened;
    std::vector<std::pair<std::string, std::wstring>> forced;
    std::string restore_status = "created";
    bool protection = true, enabled = false;
    Json devices() override { return list; }
    dr::RestoreResult create_restore_point(const std::string& name) override {
        restore_points.push_back(name);
        if (restore_status == "off" && enabled) return {"created", "12:34"};
        return {restore_status, restore_status == "created" ? "12:34" : restore_status == "off" ? "off" : "it broke"};
    }
    bool protection_on() override { return protection; }
    std::pair<bool, std::string> enable_protection() override {
        enabled = true;
        return {true, ""};
    }
    std::pair<bool, std::string> export_driver(const std::string& inf, const std::wstring& folder) override {
        exports.push_back(inf);
        std::ofstream(stdfs::path(folder) / orbit::fs::wide(inf)) << "[Version]\n";
        return {true, ""};
    }
    std::tuple<bool, bool, std::string> force_driver(const std::string& hwid, const std::wstring& inf) override {
        forced.emplace_back(hwid, inf);
        if (hwid.find("OLD") != std::string::npos) return {false, false, "nodevice:The device isn't there"};
        return {true, true, ""};
    }
    void open(const std::wstring& file) override { opened.push_back(orbit::fs::utf8(file)); }
    std::wstring amd_installed_version() override { return L""; }
};

Json intel_catalog() {
    return Json::array({
        {{"Name", "Intel\xC2\xAE Wireless Wi-Fi Drivers"},
         {"Version", "24.80.0"},
         {"IsBeta", false},
         {"Url", "https://www.intel.com/wifi"},
         {"DisplayReleaseDate", "2026-10-01T00:00:00"},
         {"Files", Json::array({{{"Url", "https://downloadmirror.intel.com/123/WiFi-24.80.0.4-Driver64-Win10-Win11.exe"},
                                 {"Hash", "ABCDEF"}, {"Size", 104857600}, {"OperatingSystems", Json::array({"windows-11-64", "windows-10-64"})}}})},
         {"Components", Json::array({{{"DetectionType", "Default"}, {"Version", "24.80.0.4"},
                                      {"DetectionValues", Json::array({"VEN_8086&DEV_7AF0&SUBSYS_*8086"})}}})}},
        {{"Name", "Beta thing"}, {"Version", "99"}, {"IsBeta", true},
         {"Files", Json::array({{{"Url", "https://downloadmirror.intel.com/9/WiFi-99.0.0.1-Driver64-Win10-Win11.exe"},
                                 {"OperatingSystems", Json::array({"windows-11-64"})}}})},
         {"Components", Json::array({{{"DetectionType", "Default"}, {"Version", "99.0.0.0"},
                                      {"DetectionValues", Json::array({"VEN_8086&DEV_7AF0"})}}})}},
        {{"Name", "Chipset INF"}, {"Version", "10.1"}, {"IsBeta", false},
         {"Files", Json::array({{{"Url", "https://downloadmirror.intel.com/7/chipset.zip"}, {"Hash", "11"},
                                 {"OperatingSystems", Json::array({"windows-10-64"})}}})},
         {"Components", Json::array({{{"DetectionType", "Default"}, {"Version", "10.1.2.3"},
                                      {"DetectionValues", Json::array({"VEN_8086&DEV_7ACC"})}}})}},
    });
}

std::string read_text(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

}  // namespace

TEST(zip_reads_what_python_wrote) {
    CHECK_EQ(orbit::zip::crc32("123456789"), 0xCBF43926u);
    const std::string z = unhex(kZipHex);
    auto list = orbit::zip::entries(z);
    CHECK_EQ(list.size(), size_t(4));
    CHECK_EQ(orbit::zip::read(z, "stored.txt"), std::string("plain stored bytes\n"));
    CHECK_EQ(orbit::zip::read(z, "small.txt"), std::string("abc"));
    const std::string big = orbit::zip::read(z, "sub/big.txt");
    CHECK_EQ(big.size(), size_t(20722));
    CHECK_EQ(orbit::win::sha1_hex(big), std::string("7d9ecc657e77b954bd3fe25baf86598dfc12bd60"));
    bool missing = false;
    try {
        orbit::zip::read(z, "nope");
    } catch (const orbit::zip::Error&) {
        missing = true;
    }
    CHECK(missing);
    std::string broken = z;
    broken[45] ^= 0x55;   // inside stored.txt's bytes (its local header is 30 + 10 bytes)
    bool damaged = false;
    try {
        orbit::zip::read(broken, "stored.txt");
    } catch (const orbit::zip::Error&) {
        damaged = true;
    }
    CHECK(damaged);

    Sandbox box;
    orbit::zip::extract(z, (box.dir / L"out").wstring());
    CHECK_EQ(read_text(box.dir / L"out" / L"sub" / L"big.txt").size(), size_t(20722));
    CHECK(stdfs::is_directory(box.dir / L"out" / L"sub"));
    bool refused = false;
    try {
        orbit::zip::extract(unhex(kEvilHex), (box.dir / L"evil").wstring());
    } catch (const orbit::zip::Error& e) {
        refused = std::string(e.what()) == "the package contains an unsafe path";
    }
    CHECK(refused);
    CHECK(!stdfs::exists(box.dir / L"evil.txt"));
    CHECK(!stdfs::exists(box.dir / L"evil" / L"ok.txt"));   // nothing is written when one path is unsafe
}

TEST(drivers_helpers) {
    CHECK_EQ(dr::driver_kind("Net"), std::string("Network"));
    CHECK_EQ(dr::driver_kind("AUDIOENDPOINT"), std::string("Audio"));
    CHECK_EQ(dr::driver_kind("RAZER DEVICE"), std::string("Razer device"));
    CHECK_EQ(dr::driver_kind("UAD2Dsp"), std::string("UAD2Dsp"));
    CHECK_EQ(dr::driver_kind(""), std::string("Driver"));
    CHECK(dr::full_version("32.0.101.7092") == (std::vector<long long>{32, 0, 101, 7092}));
    CHECK(dr::version3("24.80.0.2") == (std::vector<long long>{24, 80, 0}));
    CHECK(dr::full_version("v1.2-beta3") == (std::vector<long long>{1, 2, 3}));
    CHECK(dr::full_version("") < dr::full_version("0"));
    CHECK_EQ(dr::nvidia_version("32.0.16.2140"), std::string("621.40"));
    CHECK_EQ(dr::nvidia_version("31.0.15.5222"), std::string("552.22"));
    CHECK_EQ(dr::nvidia_version("1.2"), std::string(""));
    CHECK_EQ(dr::problem_text(28), std::string("No driver installed (code 28)"));
    CHECK_EQ(dr::problem_text(99), std::string("A problem (code 99)"));
    const Json devs = fake_devices();
    CHECK_EQ(dr::find_intel_wifi(devs).size(), size_t(1));
    CHECK_EQ(dr::find_nvidia_gpus(devs).size(), size_t(1));
    CHECK_EQ(dr::find_amd_gpus(devs).size(), size_t(0));
}

TEST(drivers_makers_lookups) {
    Sandbox box;
    const Json devs = fake_devices();
    // Intel's catalog: the Wi-Fi card matches (SUBSYS wildcard), the beta and the Windows-10-only file don't count
    Json found = dr::intel_catalog_updates(devs, intel_catalog(), true);
    CHECK_EQ(found.size(), size_t(1));
    CHECK_EQ(found[0]["version"], "24.80.0.4");
    CHECK_EQ(found[0]["name"], "Intel Wireless Wi-Fi Drivers");
    CHECK_EQ(found[0]["sha1"], "abcdef");
    CHECK_EQ(found[0]["size"], "100 MB");
    CHECK_EQ(found[0]["date"], "2026-10-01");
    CHECK_EQ(dr::intel_catalog_updates(devs, intel_catalog(), false).size(), size_t(2));   // Windows 10: the chipset too
    Json wifi = dr::intel_latest_wifi(intel_catalog());
    CHECK_EQ(wifi["version"], "24.80.0.4");

    // no Wi-Fi package in the catalog: Intel's page, its newest link and its one SHA-512
    const std::string hash(128, 'a');
    orbit::http::set_fetcher([&](const std::string& url) -> std::string {
        if (url.find("intel.com/content") != std::string::npos)
            return "<a href=\"https://downloadmirror.intel.com/1/WiFi-23.60.1.2-Driver64-Win10-Win11.exe\">old</a>"
                   "<a href=\"https://downloadmirror.intel.com/2/WiFi-24.10.0.4-Driver64-Win10-Win11.exe\">new</a> sha512: " + hash + " ";
        throw orbit::http::Error("HTTP Error 404 from " + url, 404);
    });
    wifi = dr::intel_latest_wifi(Json::array());
    CHECK_EQ(wifi["version"], "24.10.0.4");
    CHECK_EQ(wifi["url"], "https://downloadmirror.intel.com/2/WiFi-24.10.0.4-Driver64-Win10-Win11.exe");
    CHECK_EQ(wifi["sha512"], hash);
    orbit::http::set_fetcher([](const std::string& url) -> std::string { throw orbit::http::Error("HTTP Error 403 from " + url, 403); });
    bool blocked = false;
    try {
        dr::intel_latest_wifi(Json::array());
    } catch (const dr::IntelBlocked&) {
        blocked = true;
    }
    CHECK(blocked);

    // NVIDIA: the product list, then the driver lookup for Windows 11 (osID 135)
    std::string asked;
    orbit::http::set_fetcher([&](const std::string& url) -> std::string {
        if (url.find("lookupValueSearch") != std::string::npos)
            return "<LookupValueSearch><LookupValues><LookupValue ParentID=\"1\" RequiresProduct=\"True\">\n<Name>GeForce RTX 4080</Name>"
                   "<Value>999</Value></LookupValue><LookupValue ParentID=\"127\" RequiresProduct=\"True\"> <Name>NVIDIA GeForce RTX 4090</Name>\n"
                   "<Value>995</Value></LookupValue></LookupValues></LookupValueSearch>";
        asked = url;
        return R"({"Success":"1","IDS":[{"downloadInfo":{"Version":"591.44","DownloadURL":"https://us.download.nvidia.com/Windows/591.44/591.44-desktop-win10-win11-64bit-international-dch-whql.exe","DownloadURLFileSize":"905.12 MB","Name":"GeForce%20Game%20Ready%20Driver","ReleaseDateTime":"Tue Nov 25, 2026","DetailsURL":"https://www.nvidia.com/x"}}]})";
    });
    Json nv = dr::fetch_nvidia_latest("NVIDIA GeForce RTX 4090", true);
    CHECK(asked.find("psid=127&pfid=995&osID=135") != std::string::npos);
    CHECK_EQ(nv["version"], "591.44");
    CHECK_EQ(nv["name"], "GeForce Game Ready Driver");
    CHECK_EQ(nv["date"], "2026-11-25");
    bool unlisted = false;
    try {
        dr::fetch_nvidia_latest("GeForce GTX 9999", true);
    } catch (const std::runtime_error& e) {
        unlisted = std::string(e.what()) == "NVIDIA's driver search doesn't list GeForce GTX 9999";
    }
    CHECK(unlisted);

    // AMD: the newest Adrenalin minimal setup on the page
    orbit::http::set_fetcher([](const std::string&) -> std::string {
        return "x https://drivers.amd.com/drivers/installer/25.20/whql/amd-software-adrenalin-edition-25.9.1-minimalsetup-250901_web.exe y "
               "https://drivers.amd.com/drivers/installer/25.20/whql/amd-software-adrenalin-edition-25.11.1-minimalsetup-251105_web.exe";
    });
    Json amd = dr::fetch_amd_latest();
    CHECK_EQ(amd["version"], "25.11.1");
    CHECK_EQ(amd["date"], "2025-11-05");
}

TEST(drivers_scan_on_fakes) {
    Sandbox box;
    auto fsys = std::make_shared<FakeSys>();
    auto fwu = std::make_shared<FakeWu>();
    dr::set_sys(fsys);
    dr::set_wu(fwu);
    fwu->list = Json::array({wu_update("wu-audio", "Realtek Audio", "hdaudio\\func_01&ven_10ec&dev_0897"),
                             wu_update("wu-hidden", "Something", "X\\Y"),
                             wu_update("wu-pci", "Intel(R) Serial IO", "PCI\\VEN_8086&DEV_7ACC&SUBSYS_86941043&REV_11", "System")});
    fwu->hidden["wu-hidden"] = true;
    const std::string zip = unhex(kZipHex);   // not Intel's catalog: Intel "couldn't check"
    orbit::http::set_fetcher([&](const std::string& url) -> std::string {
        if (url.find("dsadata.intel.com") != std::string::npos) return zip;
        if (url.find("intel.com/content") != std::string::npos)
            return "https://downloadmirror.intel.com/2/WiFi-24.10.0.4-Driver64-Win10-Win11.exe";
        if (url.find("lookupValueSearch") != std::string::npos)
            return "<LookupValue ParentID=\"127\"><Name>GeForce RTX 4090</Name><Value>995</Value></LookupValue>";
        return R"({"IDS":[{"downloadInfo":{"Version":"591.44","DownloadURL":"https://us.download.nvidia.com/a.exe","ReleaseDateTime":""}}]})";
    });
    std::map<std::string, std::string> steps;
    std::atomic<bool> cancel{false};
    Json r = dr::scan([&](const std::string& k, const std::string& t, const std::string&) { steps[k] = t; }, &cancel,
                      [](const std::string&) {});
    CHECK_EQ(steps["installed"], "6 found");
    CHECK_EQ(steps["wu"], "2 updates");
    CHECK_EQ(steps["intel"], "couldn't check");
    CHECK_EQ(steps["nvidia"], "591.44 available");
    CHECK_EQ(steps["amd"], "no AMD card");
    CHECK_EQ(r["hidden"].size(), size_t(1));
    const Json& ups = r["updates"];
    CHECK_EQ(ups.size(), size_t(4));   // 2 from Windows Update, the Wi-Fi package (page fallback), NVIDIA
    std::map<std::string, Json> by;
    for (auto& u : ups) by[u["id"]] = u;
    CHECK_EQ(by["wu-audio"]["device"], "HDAUDIO\\FUNC_01\\1");   // matched by hardware ID, case ignored
    CHECK_EQ(by["wu-audio"]["installed"], "6.0.9000.1");
    CHECK(by.count("intelwifi:Intel(R) Wi-Fi 6E AX211 160MHz:24.10.0.4"));
    CHECK_EQ(by["nvidia:591.44"]["installed"], "552.22");
    CHECK_EQ(by["nvidia:591.44"]["note"], "installed 552.22 \xC2\xB7 from NVIDIA");
    CHECK_EQ(r["problems"].size(), size_t(1));
    CHECK_EQ(r["problems"][0]["fix"], "wu-pci");   // the device with no driver gets one from Windows Update
    CHECK_EQ(r["problems"][0]["ProblemText"], "No driver installed (code 28)");

    cancel = true;   // Stop before the search: nothing more is asked
    Json stopped = dr::scan(nullptr, &cancel, [](const std::string&) {});
    CHECK(stopped["aborted"].get<bool>());
}

TEST(drivers_backup_and_roll_back) {
    Sandbox box;
    auto fsys = std::make_shared<FakeSys>();
    dr::set_sys(fsys);
    const stdfs::path root = dr::driver_backups_dir();
    CHECK(root == box.dir / L"Backups" / L"Drivers");
    stdfs::create_directories(root / L"20200101-000000_old");
    stdfs::last_write_time(root / L"20200101-000000_old", stdfs::file_time_type::clock::now() - std::chrono::hours(24 * 200));
    stdfs::create_directories(root / L"recent");
    Json devs = fake_devices();
    std::vector<std::string> lines;
    Json saved = dr::backup_drivers(Json::array({devs[1], devs[2], devs[5], devs[4]}), [&](const std::string& l) { lines.push_back(l); });
    CHECK(!stdfs::exists(root / L"20200101-000000_old"));   // older than 120 days
    CHECK(stdfs::exists(root / L"recent"));
    CHECK_EQ(saved.size(), size_t(2));                   // the two Realtek devices; Microsoft's and the driverless one need none
    CHECK_EQ(fsys->exports.size(), size_t(1));           // one export for the package they share
    CHECK_EQ(saved[0]["folder"], saved[1]["folder"]);
    CHECK(saved[0]["folder"].get<std::string>().find("_Realtek_Audio") != std::string::npos);
    CHECK_EQ(lines[0], "Backed up the current driver of Realtek Audio (6.0.9000.1).");

    Json b = saved[0];
    b["hwid"] = "HDAUDIO\\OLD";   // the device answers only to its other ID now
    b["hwids"] = Json::array({"HDAUDIO\\OLD", "HDAUDIO\\FUNC_01&VEN_10EC&DEV_0897"});
    auto [ok, msg] = dr::rollback_drivers(Json::array({b}));
    CHECK(ok);
    CHECK_EQ(msg, "Realtek Audio is back on 6.0.9000.1. Restart the PC to finish.");
    CHECK_EQ(fsys->forced.size(), size_t(2));
    Json gone = saved[1];
    gone["folder"] = (box.dir / L"nope").string();
    auto [ok2, msg2] = dr::rollback_drivers(Json::array({gone}));
    CHECK(!ok2);
    CHECK_EQ(msg2, "Realtek Audio: the backup is gone");
    CHECK_EQ(dr::rollback_drivers(Json::array()).second, "Nothing to roll back.");
}

TEST(drivers_install_flow_history_and_undo) {
    Sandbox box;
    auto fsys = std::make_shared<FakeSys>();
    auto fwu = std::make_shared<FakeWu>();
    dr::set_sys(fsys);
    dr::set_wu(fwu);
    orbit::http::set_fetcher([](const std::string&) { return std::string("not really an installer"); });
    const Json devs = fake_devices();
    Json audio = wu_update("wu-audio", "Realtek Audio", "HDAUDIO\\FUNC_01&VEN_10EC&DEV_0897");
    Json bad = wu_update("wu-bad", "Nothing here", "Z\\Z");
    Json nv = {{"id", "nvidia:591.44"}, {"source", "nvidia"}, {"title", "NVIDIA - Display - 591.44"}, {"model", "NVIDIA GeForce RTX 4090"},
               {"device", "PCI\\VEN_10DE&DEV_2684\\4"},
               {"vendor", {{"version", "591.44"}, {"url", "https://us.download.nvidia.com/Windows/591.44/orbit-test-591.44.exe"}}}};

    // the restore point fails: nothing is installed or backed up
    fsys->restore_status = "error";
    dr::InstallOptions opt;
    auto rep = dr::install(Json::array({audio}), devs, opt, nullptr, nullptr, [](const std::string&) {});
    CHECK(rep.stopped_before);
    CHECK(fwu->installed_ids.empty());
    CHECK(fsys->exports.empty());

    // System Protection off: turned on when asked, then the whole install
    fsys->restore_status = "off";
    opt.enable_protection = true;
    std::map<std::string, std::string> rows;
    rep = dr::install(Json::array({audio, bad, nv}), devs, opt,
                      [&](const std::string& id, const std::string& text, double) { if (!id.empty()) rows[id] = text; }, nullptr,
                      [](const std::string&) {});
    CHECK(fsys->enabled);
    CHECK(!rep.stopped_before);
    CHECK_EQ(rep.wu.ok, 1);
    CHECK(rep.wu.reboot);
    CHECK(fwu->installed_ids == (std::vector<std::string>{"wu-audio", "wu-bad"}));
    CHECK_EQ(rep.row_status["wu-audio"][1], "Installed");
    CHECK_EQ(rep.row_status["wu-bad"][1], "Failed");
    CHECK_EQ(rep.row_status["nvidia:591.44"][1], "Download failed");   // not signed by NVIDIA: deleted, never opened
    CHECK(fsys->opened.empty());
    CHECK(!stdfs::exists(stdfs::path(orbit::fs::gettempdir()) / L"orbit-test-591.44.exe"));
    CHECK_EQ(rep.errors.size(), size_t(1));
    CHECK(rep.errors[0].rfind("NVIDIA: The download isn't validly signed by NVIDIA", 0) == 0);
    CHECK_EQ(rows["wu-audio"], "Installing 100%");
    CHECK(fsys->exports == (std::vector<std::string>{"oem40.inf", "oem75.inf"}));   // audio (one export for both devices) and the card

    Json hist = orbit::load_history();
    CHECK_EQ(hist.size(), size_t(1));
    CHECK_EQ(hist[0]["title"], "Installed 1 driver update");
    CHECK_EQ(hist[0]["kind"], "driver");
    CHECK_EQ(hist[0]["undo"]["type"], "driver");
    CHECK_EQ(hist[0]["undo"]["backups"].size(), size_t(2));   // both audio devices (one package), not the card's
    auto [ok, msg] = orbit::undo_history_worker(hist[0]);
    CHECK(ok);
    CHECK_EQ(msg, "Realtek Audio is back on 6.0.9000.1. Restart the PC to finish.");

    // Windows Update fails as a whole: the rows say so, the makers still run
    fwu->fail_install = true;
    opt.restore_point = false;
    rep = dr::install(Json::array({audio}), devs, opt, nullptr, nullptr, [](const std::string&) {});
    CHECK_EQ(rep.row_status["wu-audio"][1], "Failed");
    CHECK_EQ(rep.errors.size(), size_t(1));

    // hiding, and its undo
    Json r = dr::hide_updates(Json::array({audio, nv}), true);
    CHECK_EQ(r["done"], 1);
    CHECK(fwu->hidden["wu-audio"]);
    hist = orbit::load_history();
    CHECK_EQ(hist.back()["title"], "Hid 1 driver update");
    CHECK_EQ(orbit::undo_label("wu_hide"), "Offer it again");
    auto [ok3, msg3] = orbit::undo_history_worker(hist.back());
    CHECK(ok3);
    CHECK_EQ(msg3, "Windows Update offers 1 update again.");
    CHECK(!fwu->hidden["wu-audio"]);
}
