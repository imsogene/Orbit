#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"

#include "AppMessageWindow.h"
#include "BackgroundRun.h"
#include "orbit/crash_log.h"
#include "orbit/power.h"

#include <shellapi.h>

using namespace winrt;
using namespace Microsoft::UI::Xaml;

namespace winrt::Orbit::implementation
{
    App::App()
    {
        // XAML objects must not call InitializeComponent during construction.
        ::orbit::install_crash_handlers();
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e)
        {
            ::orbit::write_crash_log("the program", winrt::to_string(e.Message()));
#if defined _DEBUG && !defined DISABLE_XAML_GENERATED_BREAK_ON_UNHANDLED_EXCEPTION
            if (IsDebuggerPresent())
            {
                __debugbreak();
            }
#endif
        });
    }

    void App::OnLaunched([[maybe_unused]] LaunchActivatedEventArgs const& e)
    {
        // Orbit.exe --power sleep|hibernate: what the Shutdown Scheduler's task runs (no window).
        {
            int argc = 0;
            LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
            const bool power = argv && argc >= 3 && std::wstring(argv[1]) == L"--power";
            const std::wstring action = power ? argv[2] : L"";
            const std::wstring first = argv && argc >= 2 ? argv[1] : L"";
            ::LocalFree(argv);
            // the automatic check's and Autopilot's tasks: no window
            if (first == L"--scheduled-check" || first == L"--autopilot")
            {
                ::orbit::app::run_background_job(first);
                return;
            }
            if (power)
            {
                ::orbit::power::run_power_command(action);
                Application::Current().Exit();
                return;
            }
        }
        // One Orbit at a time: a second launch brings the first forward and exits.
        if (!::orbit::app::AppMessageWindow::claim_single_instance())
        {
            Application::Current().Exit();
            return;
        }
        window = make<MainWindow>();
        window.Activate();
    }
}
