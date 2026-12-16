#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"

#include "AppMessageWindow.h"
#include "orbit/crash_log.h"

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
