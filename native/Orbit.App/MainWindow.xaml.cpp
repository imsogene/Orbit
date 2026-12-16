#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <algorithm>
#include <filesystem>
#include <string>

#include "orbit/app_info.h"
#include "resource.h"
#include "orbit/render/planets.h"

#include <winrt/Microsoft.UI.Interop.h>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::Orbit::implementation
{
    MainWindow::MainWindow()
    {
        ExtendsContentIntoTitleBar(true);
        PlaceWindow();
        // Pause while minimised or hidden; stop the render thread before the window goes.
        VisibilityChanged([this](auto&&, WindowVisibilityChangedEventArgs const& e)
        {
            if (m_planets) m_planets->set_visible(e.Visible());
        });
        Closed([this](auto&&, auto&&) { m_planets.reset(); });
        // Window and taskbar icon from the exe's own icon resource
        if (HICON icon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_ORBIT),
                                                         IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED)))
        {
            AppWindow().SetIcon(winrt::Microsoft::UI::GetIconIdFromIcon(icon));
        }
    }

    // Named XAML elements exist only after InitializeComponent (C++/WinRT calls it after the
    // constructor), so anything that touches them is set up here.
    void MainWindow::InitializeComponent()
    {
        MainWindowT<MainWindow>::InitializeComponent();
        // The planet panel is ready once the page has laid out (it needs its size for the swap chain).
        PlanetPanel().Loaded([this](auto&&, auto&&) { StartPlanets(); });
    }

    // 1280 x 800 at 100% scaling, centred in the work area of the screen the window opens on, and
    // never larger than that work area. AppWindow sizes are physical pixels, so scale by the DPI.
    void MainWindow::PlaceWindow()
    {
        using namespace winrt::Microsoft::UI::Windowing;
        const auto id = AppWindow().Id();
        const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(id);
        const int dpi = hwnd ? static_cast<int>(::GetDpiForWindow(hwnd)) : 96;
        const auto work = DisplayArea::GetFromWindowId(id, DisplayAreaFallback::Nearest).WorkArea();
        const int w = (std::min)(::MulDiv(1280, dpi, 96), work.Width);
        const int h = (std::min)(::MulDiv(800, dpi, 96), work.Height);
        AppWindow().MoveAndResize({ work.X + (work.Width - w) / 2, work.Y + (work.Height - h) / 2, w, h });
    }

    void MainWindow::StartPlanets()
    {
        if (m_planets)
        {
            return;
        }
        // The maps are in Assets\Maps next to Orbit.exe.
        wchar_t exe[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const auto maps = std::filesystem::path(exe).parent_path() / L"Assets" / L"Maps";
        try
        {
            m_planets = std::make_unique<::orbit::app::PlanetHost>(PlanetPanel(), maps);
        }
        catch (const std::exception& e)
        {
            StatusLabel().Text(L"3D planets unavailable: " + winrt::to_hstring(e.what()));
            return;
        }
        for (const auto& p : ::orbit::render::planet_catalog())
        {
            m_planetIds.emplace_back(p.id);
            PlanetPicker().Items().Append(winrt::box_value(winrt::hstring(p.name)));
        }
        PlanetPicker().SelectedIndex(0);
        StatusLabel().Text(m_planets->software() ? L"Software rendering (no usable GPU)" : L"");
    }

    void MainWindow::PlanetPicker_SelectionChanged(IInspectable const&, Controls::SelectionChangedEventArgs const&)
    {
        const int i = PlanetPicker().SelectedIndex();
        if (m_planets && i >= 0 && i < static_cast<int>(m_planetIds.size()))
        {
            m_planets->set_planet(m_planetIds[static_cast<size_t>(i)]);
        }
    }

    hstring MainWindow::VersionText()
    {
        std::wstring text = L"Version ";
        text += ::orbit::kAppVersion;
        text += L" · C++ / WinUI 3";
        return hstring{ text };
    }
}
