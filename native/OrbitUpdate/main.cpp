// OrbitUpdate.exe --pid <Orbit's process> --app "<Orbit's folder>" --new "<the unpacked update>"
//
// Waits for Orbit to close, moves each of its files and folders that the update replaces aside
// (name.old), copies the new ones in, and starts Orbit again. If anything fails, what was copied is
// removed and the old files go back, then the old Orbit starts. The .old copies and the download
// are removed at the end. What happened is written to update.log beside this exe (in %TEMP%).
#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::wofstream g_log;

void log(const std::wstring& s) {
    if (g_log) g_log << s << std::endl;
}

void pause_s(int s) { std::this_thread::sleep_for(std::chrono::seconds(s)); }

void start(const fs::path& exe) {
    const auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, exe.parent_path().c_str(), SW_SHOWNORMAL));
    log(L"start " + exe.wstring() + (r > 32 ? L": ok" : L": failed"));
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DWORD pid = 0;
    fs::path app, upd;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--pid") pid = static_cast<DWORD>(_wtoi(argv[++i]));
        else if (a == L"--app") app = argv[++i];
        else if (a == L"--new") upd = argv[++i];
    }
    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    g_log.open(fs::path(self).parent_path() / L"update.log", std::ios::trunc);
    std::error_code ec;
    if (app.empty() || upd.empty() || !fs::is_regular_file(upd / L"Orbit.exe", ec) || !fs::is_directory(app, ec)) {
        log(L"nothing to do: missing --app or --new, or no Orbit.exe in the update");
        return 2;
    }
    log(L"app " + app.wstring() + L"\nnew " + upd.wstring());

    // 1. wait for Orbit to close (up to two minutes)
    if (pid) {
        if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            const DWORD w = WaitForSingleObject(h, 120000);
            CloseHandle(h);
            log(w == WAIT_OBJECT_0 ? L"Orbit closed" : L"Orbit didn't close in two minutes; going on");
        }
    }

    // 2. what the update brings (its top-level files and folders)
    std::vector<std::wstring> names;
    for (const auto& e : fs::directory_iterator(upd, ec)) names.push_back(e.path().filename().wstring());

    // 3. move the old ones aside (retrying while Windows still holds a file)
    std::vector<std::wstring> moved;
    bool ok = true;
    for (const auto& n : names) {
        const fs::path cur = app / n, old = app / (n + L".old");
        if (!fs::exists(cur, ec)) continue;
        fs::remove_all(old, ec);
        bool done = false;
        for (int t = 0; t < 60 && !done; ++t) {
            done = MoveFileExW(cur.c_str(), old.c_str(), 0) != 0;
            if (!done) pause_s(1);
        }
        if (!done) {
            log(L"couldn't move aside: " + n);
            ok = false;
            break;
        }
        moved.push_back(n);
    }

    // 4. copy the new ones in
    std::vector<std::wstring> copied;
    if (ok) {
        for (const auto& n : names) {
            fs::copy(upd / n, app / n, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            if (ec) {
                log(L"couldn't copy in: " + n);
                ok = false;
                fs::remove_all(app / n, ec);
                break;
            }
            copied.push_back(n);
        }
    }

    // 5. failed: the old files back
    if (!ok) {
        for (const auto& n : copied) fs::remove_all(app / n, ec);
        for (const auto& n : moved) {
            fs::remove_all(app / n, ec);
            MoveFileExW((app / (n + L".old")).c_str(), (app / n).c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        log(L"the old version was put back");
    } else {
        log(L"updated");
    }
    start(app / L"Orbit.exe");

    // 6. tidy up: the old copies (once Windows lets go of them) and the download
    if (ok) {
        for (int t = 0; t < 30; ++t) {
            bool left = false;
            for (const auto& n : moved) {
                fs::remove_all(app / (n + L".old"), ec);
                if (fs::exists(app / (n + L".old"), ec)) left = true;
            }
            if (!left) break;
            pause_s(1);
        }
    }
    fs::remove_all(upd, ec);
    fs::path zip = upd;
    if (zip.filename() == L"Orbit") zip = zip.parent_path();
    fs::remove(fs::path(zip.wstring() + L".zip"), ec);
    LocalFree(argv);
    return ok ? 0 : 1;
}
