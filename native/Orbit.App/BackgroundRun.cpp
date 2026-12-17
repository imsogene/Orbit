// Orbit.exe --scheduled-check / --autopilot: see BackgroundRun.h.
#include "pch.h"
#include "BackgroundRun.h"

#include <shellapi.h>

#include <chrono>
#include <format>
#include <memory>
#include <thread>

#include "AppMessageWindow.h"
#include "ToolPages.h"
#include "orbit/app_info.h"
#include "orbit/background.h"
#include "orbit/cleaner.h"
#include "orbit/crash_log.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/settings.h"
#include "orbit/status.h"
#include "orbit/winutil.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace orbit::app {
namespace {

double now_s() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

double num(const Json& j, const char* k) {
    if (!j.is_object() || !j.contains(k) || !j[k].is_number()) return 0;
    return j[k].get<double>();
}

bool truthy(const Json& j, const char* k) {
    if (!j.is_object() || !j.contains(k)) return false;
    const Json& v = j[k];
    return v.is_boolean() ? v.get<bool>() : v.is_number() ? v.get<double>() != 0 : false;
}

// Dashboard._rows' attention: the checks that need you (warn or bad).
int attention(const Json& res) {
    int n = 0;
    auto upd = [&](std::initializer_list<const char*> keys) {
        bool any = false, err = false;
        double ups = 0;
        for (const char* k : keys)
            if (res.contains(k)) {
                any = true;
                ups += num(res[k], "updates");
                err = err || truthy(res[k], "err");
            }
        if (any && (ups > 0 || err)) ++n;
    };
    upd({"drivers"});
    upd({"pkg:Programs"});
    upd({"pkg:Python", "pkg:.NET", "pkg:VC++"});
    if (res.contains("startup") && (truthy(res["startup"], "err") || num(res["startup"], "unverified") > 0)) ++n;
    if (res.contains("cleaner") && num(res["cleaner"], "bytes") >= static_cast<double>(1LL << 30)) ++n;
    return n;
}

struct Running {
    std::unique_ptr<AppMessageWindow> tray;
    Microsoft::UI::Dispatching::DispatcherQueueTimer timer{nullptr};
};
Running g_run;

void open_orbit() {
    wchar_t self[MAX_PATH * 4]{};
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    ShellExecuteW(nullptr, L"open", self, nullptr, nullptr, SW_SHOWNORMAL);
}

void finish(const std::wstring& title, const std::wstring& text) {
    if (title.empty()) {
        Application::Current().Exit();
        return;
    }
    // the notice, from Orbit's tray icon for a few seconds; clicking it opens Orbit
    g_run.tray = std::make_unique<AppMessageWindow>(AppMessageWindow::Callbacks{[] {
                                                                                     open_orbit();
                                                                                     Application::Current().Exit();
                                                                                 },
                                                                                 [] { Application::Current().Exit(); }});
    g_run.tray->show_tray(true);
    g_run.tray->notify(title, text);
    g_run.timer = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().CreateTimer();
    g_run.timer.Interval(std::chrono::seconds(15));
    g_run.timer.Tick([](auto&&, auto&&) {
        g_run.timer.Stop();
        if (g_run.tray) g_run.tray->show_tray(false);
        Application::Current().Exit();
    });
    g_run.timer.Start();
}

}  // namespace

CheckOutcome scheduled_check(Json& settings) {
    auto save = [&] { save_settings(settings); };
    std::vector<std::unique_ptr<ToolModel>> models;
    models.push_back(make_drivers(settings));
    models.push_back(make_updates());
    models.push_back(make_startup());
    models.push_back(make_cleanup(settings, save));
    for (auto& m : models) {
        std::atomic<bool> cancel{false};
        bool failed = false;
        try {
            Json r = m->scanner()(cancel, [](const std::wstring&, double) {});
            m->set_result(std::move(r));
        } catch (const std::exception& e) {
            failed = true;
            write_crash_log("scheduled check", e.what());
        }
        for (auto& [key, data] : m->dash(failed)) status::dash_record(settings, key, std::move(data), now_s(), false);   // (only the final total counts)
    }
    const double now = now_s();
    status::dash_hist_push(settings, now);
    const Json res = settings.contains("dash") && settings["dash"].contains("res") ? settings["dash"]["res"] : Json::object();
    Json drives = Json::array();
    try {
        drives = cleaner::list_drives();
    } catch (...) {
    }
    const auto health = status::health_score(res, drives, 0, now);
    if (health.score) {
        Json& hh = settings["dash"]["health_hist"];
        if (!hh.is_array()) hh = Json::array();
        hh.push_back(Json::array({now, *health.score}));
        while (hh.size() > 20) hh.erase(hh.begin());
    }
    save_settings(settings);
    CheckOutcome o;
    o.attention = attention(res);
    const int n = o.attention;
    o.text = n ? std::format(L"{} thing{} need{} your attention. ", n, n != 1 ? L"s" : L"", n == 1 ? L"s" : L"") : L"Everything checked is up to date. ";
    if (health.score) o.text += std::format(L"PC health {}/100 ({}).", *health.score, fs::wide(status::health_word(health.score)));
    o.title = std::wstring(kAppName) + L": check finished";
    return o;
}

void run_background_job(const std::wstring& arg) {
    if (AppMessageWindow::another_running()) {   // (Orbit is open: you're here, not away)
        Application::Current().Exit();
        return;
    }
    auto ui = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    std::thread([arg, ui] {
        win::com_thread();
        std::wstring title, text;
        try {
            Json settings = load_settings();
            if (arg == background::kAutopilotArg) {
                background::run_autopilot(settings.value("autopilot_updates", false), false);
            } else {
                const CheckOutcome o = scheduled_check(settings);
                title = o.title;
                text = o.text;
            }
        } catch (const std::exception& e) {
            write_crash_log(arg == background::kAutopilotArg ? "autopilot" : "scheduled check", e.what());
        }
        ui.TryEnqueue([title, text] { finish(title, text); });
    }).detach();
}

}  // namespace orbit::app
