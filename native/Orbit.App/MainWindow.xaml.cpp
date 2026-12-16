#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <algorithm>
#include <string>

#include "orbit/app_info.h"
#include "resource.h"

#include <winrt/Microsoft.UI.Interop.h>

using namespace winrt;
using namespace Microsoft::UI::Xaml;

namespace winrt::Orbit::implementation
{
    MainWindow::MainWindow()
    {
        ExtendsContentIntoTitleBar(true);
        PlaceWindow();
        // Window and taskbar icon from the exe's own icon resource
        if (HICON icon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_ORBIT),
                                                         IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED)))
        {
            AppWindow().SetIcon(Microsoft::UI::GetIconIdFromIcon(icon));
        }
    }

    // 1280 x 800 at 100% scaling, centred in the work area of the screen the window opens on, and
    // never larger than that work area. AppWindow sizes are physical pixels, so scale by the DPI.
    void MainWindow::PlaceWindow()
    {
        using namespace Microsoft::UI::Windowing;
        const auto id = AppWindow().Id();
        const HWND hwnd = Microsoft::UI::GetWindowFromWindowId(id);
        const int dpi = hwnd ? static_cast<int>(::GetDpiForWindow(hwnd)) : 96;
        const auto work = DisplayArea::GetFromWindowId(id, DisplayAreaFallback::Nearest).WorkArea();
        const int w = (std::min)(::MulDiv(1280, dpi, 96), work.Width);
        const int h = (std::min)(::MulDiv(800, dpi, 96), work.Height);
        AppWindow().MoveAndResize({ work.X + (work.Width - w) / 2, work.Y + (work.Height - h) / 2, w, h });
    }

    hstring MainWindow::VersionText()
    {
        std::wstring text = L"Version ";
        text += ::orbit::kAppVersion;
        text += L" · C++ / WinUI 3";
        return hstring{ text };
    }
}
