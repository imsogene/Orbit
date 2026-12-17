#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <cwctype>
#include <filesystem>
#include <format>
#include <tuple>
#include <sstream>
#include <string>

#include "IconMotion.h"
#include "ShellData.h"
#include "orbit/app_info.h"
#include "orbit/clean_engine.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/undo.h"
#include "orbit/render/planets.h"
#include "orbit/settings.h"
#include "orbit/status.h"
#include "orbit/cleaner.h"
#include "orbit/insights.h"
#include "resource.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace Media = winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::Foundation::IInspectable;
using ::orbit::app::kPages;
using ::orbit::app::kSections;

namespace
{
    winrt::Windows::UI::Color ToColor(::orbit::app::Rgb8 c, std::uint8_t a = 255)
    {
        return winrt::Microsoft::UI::ColorHelper::FromArgb(a, c.r, c.g, c.b);
    }

    // The app mode Windows gives apps (the Python app's windows_theme): light if it can't be read.
    bool WindowsUsesLightTheme()
    {
        DWORD light = 1, size = sizeof light;
        if (::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                           L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
        {
            return true;
        }
        return light != 0;
    }

    bool AnimationsOn()
    {
        return ::orbit::app::motion::enabled();   // (Settings > Animations, or Windows)
    }

    std::wstring Lower(std::wstring s)
    {
        for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
        return s;
    }

    std::wstring Words(std::wstring_view key)
    {
        for (const auto& w : ::orbit::app::kPageWords)
            if (w.key == key) return std::wstring(w.words);
        return {};
    }
}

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
            AppWindow().SetIcon(winrt::Microsoft::UI::GetIconIdFromIcon(icon));
        }
        m_settings = ::orbit::load_settings();
        ::orbit::app::motion::set_choice(m_settings.value("animations", std::string("windows")));
        m_lastPage.assign(kSections.size(), SIZE_MAX);

        // Pause the planet while minimised or hidden; tidy up when the window goes.
        VisibilityChanged([this](auto&&, WindowVisibilityChangedEventArgs const& e)
        {
            m_windowVisible = e.Visible();
            UpdatePlanetVisibility();
        });
        AppWindow().Changed([this](auto&&, winrt::Microsoft::UI::Windowing::AppWindowChangedEventArgs const& e)
        {
            if (e.DidPresenterChange() || e.DidSizeChange()) OnMinimised();
        });
        Closed([this](auto&&, auto&&)
        {
            if (m_healthTimer) m_healthTimer.Stop();
            if (m_orbit) m_orbit->set_active(false);
            m_welcome.reset();
            m_status.reset();
            m_planets.reset();
            m_messages.reset();
            if (m_awake) ::SetThreadExecutionState(ES_CONTINUOUS);
        });
    }

    // Named XAML elements exist only after InitializeComponent (C++/WinRT calls it after the
    // constructor), so anything that touches them is set up here.
    void MainWindow::InitializeComponent()
    {
        MainWindowT<MainWindow>::InitializeComponent();
        SetTitleBar(AppTitleBar());

        m_messages = std::make_unique<::orbit::app::AppMessageWindow>(::orbit::app::AppMessageWindow::Callbacks{
            [this] { OpenFromTray(); },
            [this] { Close(); }});
        const auto& alerts = m_settings.contains("alerts") ? m_settings["alerts"] : ::orbit::Json::object();
        m_messages->show_tray(alerts.contains("tray") && alerts["tray"].get<bool>());

        ApplyTheme();
        Root().ActualThemeChanged([this](auto&&, auto&&)
        {
            ApplyTint();
            UpdateTitleBarColours();
        });
        m_dispatcher = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        BuildTools();
        BuildStatus();
        BuildOrbit();
        BuildAlertSettings();
        BuildBackgroundSettings();
        BuildUpdateCard();
        QuietCrashCheck();
        TakeOverTasks();
        StartupNotes();
        BuildNavigation();
        BuildAbout();
        {
            using ::orbit::app::motion::Kind;
            using ::orbit::app::motion::on_hover;
            on_hover(OptionsButton(), OptionsButton().Content().as<UIElement>(), Kind::Spin);
            on_hover(RescanButton(), RescanButton().Content().as<UIElement>(), Kind::Spin);
            on_hover(CloseResultsButton(), CloseResultsButton().Content().as<UIElement>(), Kind::Twist);
            on_hover(AboutCloseButton(), AboutCloseButton().Content().as<UIElement>(), Kind::Twist);
        }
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
        if (auto p = AppWindow().Presenter().try_as<OverlappedPresenter>())
        {
            p.PreferredMinimumWidth(::MulDiv(640, dpi, 96));
            p.PreferredMinimumHeight(::MulDiv(480, dpi, 96));
        }
    }

    void MainWindow::BuildNavigation()
    {
        m_updating = true;
        {
            Controls::NavigationViewItem orbit;
            orbit.Content(box_value(L"Orbit"));
            orbit.Tag(box_value(static_cast<int32_t>(kOrbitSection)));
            Controls::FontIcon icon;
            icon.Glyph(L"\xE909");   // (a globe with its orbit)
            orbit.Icon(icon);
            ::orbit::app::motion::on_hover(orbit, icon, ::orbit::app::motion::Kind::Spin);
            Controls::ToolTipService::SetToolTip(orbit, box_value(L"Your PC's orbit: every area at a glance"));
            Automation::AutomationProperties::SetHelpText(orbit, L"Your PC's orbit: every area at a glance");   // (screen readers)
            Nav().MenuItems().Append(orbit);
        }
        for (size_t i = 0; i < kSections.size(); ++i)
        {
            Controls::NavigationViewItem item;
            item.Content(box_value(hstring(kSections[i].name)));
            item.Tag(box_value(static_cast<int32_t>(i)));
            Controls::FontIcon icon;
            icon.Glyph(hstring(kSections[i].glyph));
            item.Icon(icon);
            {
                // each section's icon has its own little motion
                using ::orbit::app::motion::Kind;
                static constexpr Kind kinds[] = {Kind::Sweep, Kind::Hop, Kind::Pop, Kind::Wiggle, Kind::Glow, Kind::Beat};
                ::orbit::app::motion::on_hover(item, icon, i < std::size(kinds) ? kinds[i] : Kind::Pop);
            }
            Controls::ToolTipService::SetToolTip(item, box_value(hstring(kSections[i].summary)));
            Automation::AutomationProperties::SetHelpText(item, hstring(kSections[i].summary));
            Nav().MenuItems().Append(item);
        }
        // Settings: the view makes its item only when its template loads
        auto settingsDone = std::make_shared<bool>(false);
        auto setUpSettings = [this, settingsDone]
        {
            if (*settingsDone) return;
            auto settings = Nav().SettingsItem().try_as<Controls::NavigationViewItem>();
            if (!settings) return;
            *settingsDone = true;
            Controls::ToolTipService::SetToolTip(settings, box_value(L"Appearance, the notification area and About"));
            Automation::AutomationProperties::SetHelpText(settings, L"Appearance, the notification area and About");
            // a plain gear, so it turns on hover as the other icons have their motions
            Controls::FontIcon gear;
            gear.Glyph(L"\xE713");
            settings.Icon(gear);
            ::orbit::app::motion::on_hover(settings, gear, ::orbit::app::motion::Kind::Spin);
        };
        setUpSettings();
        Nav().Loaded([setUpSettings](auto&&, auto&&) { setUpSettings(); });
        m_updating = false;
        Nav().SelectedItem(Nav().MenuItems().GetAt(0));   // (shows the Orbit view)
    }

    void MainWindow::BuildAbout()
    {
        std::wstring title = std::wstring(::orbit::kAppName) + L" " + std::wstring(::orbit::kAppVersion);
        AboutTitle().Text(title);
        AboutTagline().Text(hstring(::orbit::app::kAboutTagline));
        {
            Controls::HyperlinkButton again;
            again.Content(box_value(L"Watch the welcome film again"));
            again.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
            Controls::ToolTipService::SetToolTip(again, box_value(L"The tour of Orbit's planets, ending on Clean"));
            again.Click([this](auto&&, auto&&) { StartWelcome(); });
            AboutList().Children().Append(again);
        }
        for (const auto& p : ::orbit::app::kAboutPlanets)
        {
            Controls::Grid row;
            row.ColumnSpacing(12);
            Controls::ColumnDefinition dot;
            dot.Width(GridLengthHelper::FromPixels(14));
            row.ColumnDefinitions().Append(dot);
            row.ColumnDefinitions().Append(Controls::ColumnDefinition());
            Shapes::Ellipse e;
            e.Width(12);
            e.Height(12);
            e.Margin(ThicknessHelper::FromLengths(0, 5, 0, 0));
            e.VerticalAlignment(VerticalAlignment::Top);
            e.Fill(Media::SolidColorBrush(ToColor(p.colour)));
            row.Children().Append(e);
            Controls::StackPanel text;
            Controls::Grid::SetColumn(text, 1);
            Controls::TextBlock name;
            name.Text(hstring(p.name));
            name.Style(Application::Current().Resources().Lookup(box_value(L"BodyStrongTextBlockStyle")).as<Style>());
            Controls::TextBlock poem;
            poem.Text(hstring(p.poem));
            poem.TextWrapping(TextWrapping::Wrap);
            poem.Style(Application::Current().Resources().Lookup(box_value(L"CaptionTextBlockStyle")).as<Style>());
            poem.Foreground(Application::Current().Resources().Lookup(box_value(L"TextFillColorSecondaryBrush")).as<Media::Brush>());
            text.Children().Append(name);
            text.Children().Append(poem);
            row.Children().Append(text);
            AboutList().Children().Append(row);
        }
        Controls::TextBlock credits;
        credits.Text(hstring(::orbit::app::kAboutCredits));
        credits.TextWrapping(TextWrapping::Wrap);
        credits.Margin(ThicknessHelper::FromLengths(0, 10, 0, 0));
        credits.Style(Application::Current().Resources().Lookup(box_value(L"CaptionTextBlockStyle")).as<Style>());
        credits.Foreground(Application::Current().Resources().Lookup(box_value(L"TextFillColorTertiaryBrush")).as<Media::Brush>());
        AboutList().Children().Append(credits);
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
            m_statusNote = L"3D planets unavailable: " + ::orbit::fs::wide(e.what());
            ShowStatus();
            return;
        }
        m_statusNote = m_planets->software() ? L"Software rendering (no usable graphics card)" : L"";
        ShowStatus();
        m_planets->set_planet(std::wstring(kPages[m_page].planet));
        if (m_orbit)
        {
            m_orbit->set_planets(m_planets.get());
            m_planets->set_orbit(m_section == kOrbitSection);
        }
        ApplyTint();
        UpdatePlacement();
        UpdatePlanetVisibility();
        FadeInPlanet();
        {
            // The welcome film, the first time Orbit opens on this PC.
            bool force = false;
#ifndef NDEBUG
            // Tests: ORBIT_TEST_WELCOME=1 plays it whatever the settings say.
            force = ::GetEnvironmentVariableW(L"ORBIT_TEST_WELCOME", nullptr, 0) > 0;
#endif
            if (force || ::orbit::app::welcome_due(m_settings)) StartWelcome();
        }
#ifndef NDEBUG
        // Tests: ORBIT_TEST_INTRO=<note> opens Clean > Cleanup two seconds in and plays what follows a
        // clean, with that note (nothing is cleaned).
        wchar_t note[128]{};
        if (::GetEnvironmentVariableW(L"ORBIT_TEST_INTRO", note, 128))
        {
            auto timer = m_dispatcher.CreateTimer();
            timer.Interval(std::chrono::seconds(2));
            timer.IsRepeating(false);
            auto step = std::make_shared<int>(0);
            timer.IsRepeating(true);
            timer.Tick([this, text = std::wstring(note), step](auto const& sender, auto&&)
            {
                if ((*step)++ == 0)
                {
                    // Clean > Cleanup with its planet hidden, as under a clean's results
                    Nav().SelectedItem(Nav().MenuItems().GetAt(1));
                    ShowPage(0);
                    if (m_fade)
                    {
                        m_fade.Stop();
                        m_fade = nullptr;
                    }
                    PlanetPanel().Opacity(0.0);
                    if (m_planets) m_planets->set_visible(false);
                    return;
                }
                sender.as<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer>().Stop();
                if (Tool* t = ToolFor(m_page))   // the clean done: back to the page, the poem
                {
                    t->note = text;
                    RenderTool();
                    PlayIntro();
                }
            });
            timer.Start();
            m_testTimer = timer;
        }
#endif
    }

    // ---- navigation -------------------------------------------------------------------------

    void MainWindow::Nav_SelectionChanged(Controls::NavigationView const&,
                                          Controls::NavigationViewSelectionChangedEventArgs const& e)
    {
        if (m_updating) return;
        if (e.IsSettingsSelected())
        {
            ShowSettings();
            return;
        }
        if (auto item = e.SelectedItem().try_as<Controls::NavigationViewItem>())
        {
            const int tag = unbox_value<int32_t>(item.Tag());
            if (tag == kOrbitSection) ShowOrbit();
            else ShowSection(tag);
        }
    }

    void MainWindow::ShowSection(int section)
    {
        if (section < 0)
        {
            ShowSettings();
            return;
        }
        HideOrbit();
        m_section = section;
        SettingsView().Visibility(Visibility::Collapsed);
        SectionView().Visibility(Visibility::Visible);
        ApplyTheme();
        // Its pages as tabs (the last one used, or the first).
        const auto name = kSections[static_cast<size_t>(section)].name;
        m_updating = true;
        SubTabs().Items().Clear();
        Controls::SelectorBarItem selected{ nullptr };
        size_t want = m_lastPage[static_cast<size_t>(section)];
        for (size_t i = 0; i < kPages.size(); ++i)
        {
            if (kPages[i].section != name) continue;
            if (want == SIZE_MAX) want = i;
            Controls::SelectorBarItem tab;
            tab.Text(hstring(kPages[i].label));
            tab.Tag(box_value(static_cast<int32_t>(i)));
            Controls::ToolTipService::SetToolTip(tab, box_value(hstring(kPages[i].hint)));
            SubTabs().Items().Append(tab);
            if (i == want) selected = tab;
        }
        SubTabs().SelectedItem(selected);
        // One page only (Drivers, Status): no tab bar.
        SubTabs().Visibility(SubTabs().Items().Size() > 1 ? Visibility::Visible : Visibility::Collapsed);
        m_updating = false;
        // (keep the sidebar in step when this was called from search)
        if (auto item = Nav().MenuItems().GetAt(static_cast<uint32_t>(section) + 1); Nav().SelectedItem() != item)   // (+1: Orbit is first)
        {
            m_updating = true;
            Nav().SelectedItem(item);
            m_updating = false;
        }
        ShowPage(want);
    }

    void MainWindow::SubTabs_SelectionChanged(Controls::SelectorBar const& sender,
                                              Controls::SelectorBarSelectionChangedEventArgs const&)
    {
        if (m_updating || !sender.SelectedItem()) return;
        ShowPage(static_cast<size_t>(unbox_value<int32_t>(sender.SelectedItem().Tag())));
    }

    void MainWindow::ShowPage(size_t page)
    {
        if (page >= kPages.size()) return;
        const auto& p = kPages[page];
        m_statusOpen = false;   // (Status opens on its sun page; View shows the cards)
        const bool planetChanged = p.planet != kPages[m_page].planet || SectionView().Visibility() != Visibility::Visible;
        m_page = page;
        m_lastPage[static_cast<size_t>(m_section)] = page;
        // (keep the tab bar in step when this was called from search)
        for (auto const& item : SubTabs().Items())
        {
            if (unbox_value<int32_t>(item.Tag()) == static_cast<int32_t>(page) && SubTabs().SelectedItem() != item)
            {
                m_updating = true;
                SubTabs().SelectedItem(item);
                m_updating = false;
            }
        }
        PageHero().Text(hstring(p.hero.empty() ? p.label : p.hero));
        PageHint().Text(hstring(p.hint));
        StartButton().Content(box_value(hstring(p.start)));
        StartButton().Visibility(p.start.empty() ? Visibility::Collapsed : Visibility::Visible);
        PagePoem().Text(hstring(p.poem));
        if (m_planets)
        {
            m_planets->set_planet(std::wstring(p.planet));
            if (planetChanged) FadeInPlanet();
        }
        if (m_listPage != page)
        {
            // (a filter typed on one tool's results doesn't follow to another page)
            for (auto& t : m_tools) t.model->set_filter(L"");
            m_updating = true;
            FilterBox().Text(L"");
            m_updating = false;
        }
        UpdatePlacement();
        RenderTool();
        ShowStatus();
    }

    void MainWindow::ShowSettings()
    {
        HideOrbit();
        m_section = -1;
        SectionView().Visibility(Visibility::Collapsed);
        SettingsView().Visibility(Visibility::Visible);
        ShowStatus();
        if (Nav().SelectedItem() != Nav().SettingsItem())
        {
            m_updating = true;
            Nav().SelectedItem(Nav().SettingsItem());
            m_updating = false;
        }
        // The controls show the saved settings.
        m_updating = true;
        const std::string a = m_settings.value("appearance", std::string("system"));
        AppearanceBox().SelectedIndex(a == "dark" ? 1 : a == "light" ? 2 : 0);
        const std::string anim = m_settings.value("animations", std::string("windows"));
        AnimationsBox().SelectedIndex(anim == "on" ? 1 : anim == "off" ? 2 : 0);
        TraySwitch().IsOn(m_messages && m_messages->tray_shown());
        AwakeSwitch().IsOn(m_awake);
        if (m_refreshAlerts) m_refreshAlerts();
        if (m_refreshBackground) m_refreshBackground();
        m_updating = false;
        ApplyTheme();
        UpdatePlanetVisibility();
    }

    // ---- theme and colours ----------------------------------------------------------------

    // The Appearance setting: Match Windows (the default), Dark or Light. Settings, like the Orbit
    // page in the Python app, is always dark on near-black.
    void MainWindow::ApplyTheme()
    {
        const std::string a = m_settings.value("appearance", std::string("system"));
        ElementTheme theme = a == "dark" ? ElementTheme::Dark : a == "light" ? ElementTheme::Light : ElementTheme::Default;
        if (m_section < 0) theme = ElementTheme::Dark;
        if (Root().RequestedTheme() != theme) Root().RequestedTheme(theme);
        ApplyTint();
        UpdateTitleBarColours();
    }

    void MainWindow::ApplyTint()
    {
        const bool dark = Root().ActualTheme() == ElementTheme::Dark;
        const auto tint = m_section < 0 ? ::orbit::app::kNoSectionTint
                                         : (dark ? kSections[static_cast<size_t>(m_section)].dark
                                                 : kSections[static_cast<size_t>(m_section)].light);
        Root().Background(Media::SolidColorBrush(ToColor(tint)));
        if (m_planets) m_planets->set_background(tint.r, tint.g, tint.b);   // (the planet panel paints it too)
    }

    void MainWindow::UpdateTitleBarColours()
    {
        const bool dark = Root().ActualTheme() == ElementTheme::Dark;
        auto bar = AppWindow().TitleBar();
        const auto fg = dark ? winrt::Microsoft::UI::Colors::White() : winrt::Microsoft::UI::Colors::Black();
        bar.ButtonForegroundColor(fg);
        bar.ButtonHoverForegroundColor(fg);
        bar.ButtonPressedForegroundColor(fg);
        bar.ButtonBackgroundColor(winrt::Microsoft::UI::Colors::Transparent());
        bar.ButtonInactiveBackgroundColor(winrt::Microsoft::UI::Colors::Transparent());
        bar.ButtonHoverBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(dark ? 0x22 : 0x14, dark ? 255 : 0,
                                                                                    dark ? 255 : 0, dark ? 255 : 0));
        bar.ButtonPressedBackgroundColor(winrt::Microsoft::UI::ColorHelper::FromArgb(dark ? 0x33 : 0x22, dark ? 255 : 0,
                                                                                      dark ? 255 : 0, dark ? 255 : 0));
    }

    void MainWindow::SetAppearance(std::wstring const& name)
    {
        // As the Python app's set_theme: remember the choice, and the theme it gives.
        const std::string n = name == L"dark" ? "dark" : name == L"light" ? "light" : "system";
        m_settings["appearance"] = n;
        m_settings["theme"] = n == "system" ? (WindowsUsesLightTheme() ? "light" : "dark") : n;
        SaveSettings();
        ApplyTheme();
    }

    void MainWindow::AppearanceBox_SelectionChanged(IInspectable const&, Controls::SelectionChangedEventArgs const&)
    {
        if (m_updating) return;
        const int i = AppearanceBox().SelectedIndex();
        SetAppearance(i == 1 ? L"dark" : i == 2 ? L"light" : L"system");
    }

    // Settings > Animations: as Windows, always on, or off. The planets pick it up on their next frame.
    void MainWindow::AnimationsBox_SelectionChanged(IInspectable const&, Controls::SelectionChangedEventArgs const&)
    {
        if (m_updating) return;
        const int i = AnimationsBox().SelectedIndex();
        const std::string choice = i == 1 ? "on" : i == 2 ? "off" : "windows";
        ::orbit::app::motion::set_choice(choice);
        if (choice == "windows") m_settings.erase("animations");
        else m_settings["animations"] = choice;
        SaveSettings();
        if (!AnimationsOn()) EndIntro();   // (a poem playing now finishes at once)
        if (m_planets) m_planets->redraw();
    }

    bool MainWindow::OnStatusPage() const
    {
        return m_status && m_statusOpen && m_section >= 0 && m_page < kPages.size() && kPages[m_page].key == L"Status";
    }

    void MainWindow::BuildStatus()
    {
        ::orbit::app::StatusPage::Host host;
        host.status = [this](std::wstring const& text) { SetStatus(text); };
        host.confirm = [this](std::wstring const& title, std::wstring const& body, std::wstring const& yes, std::function<void()> onYes)
        {
            Confirm(title, body, yes, std::move(onYes));
        };
        host.notify = [this](std::wstring const& title, std::wstring const& text)
        {
            if (m_messages) m_messages->notify(title, text);
        };
        host.moved = [this]
        {
            if (!OnStatusPage()) return;
            UpdatePlacement();
            UpdatePlanetVisibility();
        };
        m_status = std::make_unique<::orbit::app::StatusPage>(std::move(host), m_settings);
        auto root = m_status->root();
        Controls::Grid::SetRow(root, 1);
        root.Visibility(Visibility::Collapsed);
        SectionView().Children().Append(root);
    }

    // ---- the Orbit view ---------------------------------------------------------------------

    void MainWindow::BuildOrbit()
    {
        m_orbit = std::make_unique<::orbit::app::OrbitView>([this](int section) { ShowSection(section); }, [this] { StartWelcome(); });
        auto root = m_orbit->root();
        root.Visibility(Visibility::Collapsed);
        ContentRoot().Children().InsertAt(1, root);   // (over the planet panel, under the pages)
        m_healthTimer = m_dispatcher.CreateTimer();
        m_healthTimer.Interval(std::chrono::seconds(5));
        m_healthTimer.Tick([this](auto&&, auto&&) { RefreshHealth(); });
    }

    void MainWindow::ShowOrbit()
    {
        m_section = kOrbitSection;
        SectionView().Visibility(Visibility::Collapsed);
        SettingsView().Visibility(Visibility::Collapsed);
        ShowStatus();
        if (Nav().SelectedItem() != Nav().MenuItems().GetAt(0))
        {
            m_updating = true;
            Nav().SelectedItem(Nav().MenuItems().GetAt(0));
            m_updating = false;
        }
        if (m_orbit)
        {
            m_orbit->root().Visibility(Visibility::Visible);
            m_orbit->set_active(true);
        }
        if (m_planets) m_planets->set_orbit(true);
        ApplyTheme();
        UpdatePlanetVisibility();
        if (PlanetPanel().Opacity() == 0.0) FadeInPlanet();
        RefreshHealth();
        if (m_healthTimer) m_healthTimer.Start();
    }

    void MainWindow::HideOrbit()
    {
        if (m_section != kOrbitSection) return;
        if (m_healthTimer) m_healthTimer.Stop();
        if (m_orbit)
        {
            m_orbit->set_active(false);
            m_orbit->root().Visibility(Visibility::Collapsed);
        }
        if (m_planets) m_planets->set_orbit(false);
    }

    // Each section's health for the planets (App.section_health): from the checks' saved results
    // and the drives' free space (read off the UI thread: a sleeping disk can take a while), at
    // most once a minute, or at once after a check finished.
    void MainWindow::RefreshHealth()
    {
        const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (m_healthBusy || !m_orbit || now - m_healthAt < 60) return;
        m_healthBusy = true;
        ::orbit::Json res = m_settings.contains("dash") && m_settings["dash"].is_object() && m_settings["dash"].contains("res")
                                ? m_settings["dash"]["res"] : ::orbit::Json::object();
        auto lifetime = get_strong();
        std::thread([this, lifetime, res, now] {
            ::orbit::Json h;
            try
            {
                const std::string sys = ::orbit::fs::utf8(::orbit::fs::env_or(L"SystemDrive", L"C:"));
                h = ::orbit::status::section_health(res, ::orbit::cleaner::list_drives(), sys, now);
            }
            catch (...)
            {
                h = ::orbit::Json::object();
            }
            m_dispatcher.TryEnqueue([this, lifetime, h, now]
            {
                m_healthBusy = false;
                m_healthAt = now;
                std::array<float, ::orbit::render::kOrbitBodies> hv;
                std::array<std::wstring, ::orbit::render::kOrbitBodies> lines;
                for (size_t i = 0; i < kSections.size() && i < hv.size(); ++i)
                {
                    const std::string key = ::orbit::fs::utf8(std::wstring(kSections[i].name));
                    const bool has = h.contains(key) && h[key].is_object();
                    hv[i] = has ? static_cast<float>(h[key].value("h", 0.0)) : -1.f;
                    lines[i] = has ? ::orbit::fs::wide(h[key].value("line", std::string())) : L"";
                }
                if (m_orbit) m_orbit->set_health(hv, lines);
            });
        }).detach();
    }

    // Once a day, in the background: the crash records, for the Insights planet's health
    // (App._quiet_crash_check). Only reads Windows' event logs.
    void MainWindow::QuietCrashCheck()
    {
        const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        double at = 0;
        if (m_settings.contains("dash") && m_settings["dash"].is_object() && m_settings["dash"].contains("res"))
        {
            const auto& res = m_settings["dash"]["res"];
            if (res.is_object() && res.contains("crashes") && res["crashes"].is_object())
                at = res["crashes"].value("at", 0.0);
        }
        if (now - at < 86400) return;
        auto lifetime = get_strong();
        std::thread([this, lifetime] {
            ::orbit::Json s;
            try
            {
                const auto r = ::orbit::insights::scan_crashes(30);
                if (!r.contains("summary")) return;
                s = r["summary"];
            }
            catch (...)
            {
                return;
            }
            m_dispatcher.TryEnqueue([this, lifetime, s]
            {
                const double t = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
                ::orbit::status::dash_record(m_settings, "crashes",
                                             ::orbit::Json{{"score", s.value("score", 100)}, {"verdict", s.value("verdict", std::string())}, {"err", false}}, t);
                m_healthAt = 0;
                SaveSettings();
            });
        }).detach();
    }

    // The PC alerts (the Python app's Settings > Alerts): on or off, Windows notices, and when to warn.
    void MainWindow::BuildAlertSettings()
    {
        auto panel = SettingsView().Content().try_as<Controls::StackPanel>();
        if (!panel) return;
        constexpr wchar_t ns[] = L"xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'";
        auto row = [&](std::wstring const& title, std::wstring const& sub, FrameworkElement const& control)
        {
            auto card = Markup::XamlReader::Load(hstring(std::format(LR"(<Border {} Style='{{StaticResource SettingsCard}}'>
  <Grid ColumnSpacing='16'>
    <Grid.ColumnDefinitions><ColumnDefinition/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
    <StackPanel VerticalAlignment='Center'>
      <TextBlock Text='{}' Style='{{StaticResource BodyStrongTextBlockStyle}}'/>
      <TextBlock Text='{}' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}' Style='{{StaticResource CaptionTextBlockStyle}}'/>
    </StackPanel>
  </Grid>
</Border>)", ns, title, sub))).as<Controls::Border>();
            Controls::Grid::SetColumn(control, 1);
            control.VerticalAlignment(VerticalAlignment::Center);
            card.Child().as<Controls::Grid>().Children().Append(control);
            return card;
        };
        auto alerts = [this]() -> ::orbit::Json& {
            if (!m_settings.contains("alerts") || !m_settings["alerts"].is_object()) m_settings["alerts"] = ::orbit::Json::object();
            return m_settings["alerts"];
        };
        std::vector<FrameworkElement> rows;
        std::vector<std::function<void()>> refresh;
        for (auto [key, title, sub] : {std::tuple{"on", L"PC alerts", L"Watches the processor, memory, heat and drives in the background"},
                                       std::tuple{"popup", L"Windows notifications", L"Tells you about an alert even when Orbit is hidden (at most hourly)"}})
        {
            Controls::ToggleSwitch sw;
            sw.OnContent(box_value(L""));
            sw.OffContent(box_value(L""));
            sw.MinWidth(0);
            const std::string k = key;
            sw.Toggled([this, k, sw, alerts](auto&&, auto&&)
            {
                if (m_updating) return;
                alerts()[k] = sw.IsOn();
                SaveSettings();
            });
            refresh.push_back([this, k, sw] { sw.IsOn(::orbit::status::alert_config(m_settings).value(k, true)); });
            rows.push_back(row(title, sub, sw));
        }
        struct Pick { const char* key; const wchar_t* title; const wchar_t* sub; std::array<int, 4> opts; const wchar_t* unit; };
        for (const Pick& p : {Pick{"cpu", L"Processor busy", L"Warns when it stays above this for 5 minutes", {70, 80, 90, 95}, L"%"},
                              Pick{"mem", L"Memory full", L"Warns when memory use stays above this for 5 minutes", {70, 80, 90, 95}, L"%"},
                              Pick{"cpu_temp", L"Processor temperature", L"Warns when the processor gets hotter than this", {80, 85, 90, 95}, L" °C"},
                              Pick{"gpu_temp", L"Graphics card temperature", L"Warns when the graphics card gets hotter than this", {80, 83, 87, 90}, L" °C"}})
        {
            Controls::ComboBox box;
            box.MinWidth(120);
            const std::string k = p.key;
            const std::wstring unit = p.unit;
            const std::array<int, 4> opts = p.opts;
            refresh.push_back([this, k, unit, opts, box]
            {
                const int now = ::orbit::status::alert_config(m_settings).value(k, 90);
                box.Items().Clear();
                std::vector<int> values(opts.begin(), opts.end());
                if (std::find(values.begin(), values.end(), now) == values.end()) values.push_back(now), std::sort(values.begin(), values.end());
                for (int v : values) box.Items().Append(box_value(hstring(std::to_wstring(v) + unit)));
                box.Tag(box_value(hstring(std::wstring(k.begin(), k.end()))));
                box.SelectedIndex(static_cast<int32_t>(std::find(values.begin(), values.end(), now) - values.begin()));
            });
            box.SelectionChanged([this, k, box, alerts](auto&&, auto&&)
            {
                if (m_updating || box.SelectedIndex() < 0) return;
                const std::wstring text(unbox_value<hstring>(box.SelectedItem()));
                alerts()[k] = std::stoi(text);
                SaveSettings();
            });
            rows.push_back(row(p.title, p.sub, box));
        }
        auto head = Markup::XamlReader::Load(hstring(std::format(
                        L"<TextBlock {} Text='Alerts' Style='{{StaticResource BodyStrongTextBlockStyle}}' Margin='2,14,0,2'/>", ns)))
                        .as<FrameworkElement>();
        // after Keep screen on, before About
        uint32_t at = 4;
        panel.Children().InsertAt(at++, head);
        for (auto& r : rows) panel.Children().InsertAt(at++, r);
        m_refreshAlerts = [refresh]
        {
            for (auto& f : refresh) f();
        };
        m_updating = true;
        m_refreshAlerts();
        m_updating = false;
    }

    winrt::fire_and_forget MainWindow::Confirm(std::wstring title, std::wstring body, std::wstring yes, std::function<void()> onYes)
    {
        auto lifetime = get_strong();
        if (co_await ShowDialog(title, body, yes, L"Cancel") == Controls::ContentDialogResult::Primary && onYes) onYes();
    }

    void MainWindow::SaveSettings()
    {
        ::orbit::save_settings(m_settings);
    }

    // A finished scan's result, kept for the health score and the Orbit view (dash_record).
    void MainWindow::RecordResults(::orbit::app::ToolModel const& model, bool failed)
    {
        auto recs = model.dash(failed);
        if (recs.empty()) return;
        const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        for (auto& [key, data] : recs) ::orbit::status::dash_record(m_settings, key, std::move(data), now);
        m_healthAt = 0;   // (the Orbit view re-reads its health)
        SaveSettings();
    }

    // ---- the planet -------------------------------------------------------------------------

    void MainWindow::ContentRoot_SizeChanged(IInspectable const&, SizeChangedEventArgs const&)
    {
        UpdatePlacement();
    }

    // Wide windows: the text on the left, the planet to its right. Narrow ones: the planet above,
    // the text at the bottom.
    void MainWindow::UpdatePlacement()
    {
        const double w = ContentRoot().ActualWidth(), h = ContentRoot().ActualHeight();
        if (w <= 0 || h <= 0) return;
        ::orbit::render::Placement p;
        // A ringed planet (Saturn) is drawn as big as the others, its centre on the right edge: its
        // left half and its rings show (reaching 2.27 radii), shrunk when they would reach too far.
        const auto* spec = ::orbit::render::find_planet(kPages[m_page].planet);
        const bool ringed = spec && spec->ringed;
        const auto halfRinged = [&](float radius, double room) {
            p.ring_scale = 1.f;
            p.radius = radius;
            const double r = radius * (std::min)(w, h) * ::orbit::render::kRingOuter;
            if (r > room) p.radius = static_cast<float>(radius * room / r);
            p.center_x = 1.f;
        };
        const double textRight = 36 + 460 + 40;                // the page text's column and a gap
        if (OnStatusPage())
        {
            if (auto sun = m_status->sun(ContentRoot()))
            {
                p.center_x = static_cast<float>((*sun)[0] / w);
                p.center_y = static_cast<float>((*sun)[1] / h);
                p.radius = static_cast<float>((*sun)[2] / (std::min)(w, h));
            }
        }
        else if (w >= 900 && ringed)
        {
            halfRinged(0.30f, w - textRight);                   // (the rings stop short of the text)
            p.center_y = 0.52f;
            PageText().VerticalAlignment(VerticalAlignment::Center);
            PageText().HorizontalAlignment(HorizontalAlignment::Left);
        }
        else if (w >= 900)
        {
            // As big as 0.30 of the smaller side, but never over the text: shrunk to fit between the
            // text and the right edge when the window is too narrow for that.
            p.radius = 0.30f;
            double r = p.radius * (std::min)(w, h);             // how far it reaches either side, in pixels
            const double room = w - textRight - 24;
            if (2 * r > room)
            {
                p.radius = static_cast<float>(p.radius * room / (2 * r));
                r = room / 2;
            }
            double cx = (std::max)(w * 0.66, textRight + r);
            cx = (std::min)(cx, w - r - 24);
            p.center_x = static_cast<float>(cx / w);
            p.center_y = 0.52f;
            PageText().VerticalAlignment(VerticalAlignment::Center);
            PageText().HorizontalAlignment(HorizontalAlignment::Left);
        }
        else
        {
            p.radius = 0.24f;
            p.center_x = 0.5f;
            if (ringed) halfRinged(0.24f, w - 24);
            p.center_y = 0.34f;
            PageText().VerticalAlignment(VerticalAlignment::Bottom);
            PageText().HorizontalAlignment(HorizontalAlignment::Center);
        }
        p = StagePlacement(p, w, h);   // (the Shutdown page's Moon, on its stage)
        m_placement = p;
        if (m_planets) m_planets->set_placement(p);
    }

    void MainWindow::UpdatePlanetVisibility()
    {
        // (a tool's results cover the page: the planet rests until they close; on Status the sun
        // sits in its card, and rests while that card is scrolled partly out of view)
        const bool status = OnStatusPage();
        if (m_status) m_status->set_active(m_windowVisible && status);
        const bool show = m_windowVisible && !m_welcomeHides &&
                          (m_section == kOrbitSection ||
                           (m_section >= 0 && ResultsView().Visibility() != Visibility::Visible &&
                            (!status || (m_status && m_status->sun(ContentRoot())))));
        if (!show)
        {
            // (an animation holds the opacity while it runs: stop it, or the planet stays; a stopped
            // storyboard never reports Completed, so forget it here)
            if (m_fade)
            {
                m_fade.Stop();
                m_fade = nullptr;
            }
            PlanetPanel().Opacity(0.0);
        }
        else if (PlanetPanel().Opacity() == 0.0 && !m_fade)
        {
            FadeInPlanet();
        }
        if (m_planets) m_planets->set_visible(show);
    }

    // A new planet fades in (skipped when Windows animations are off). The animation stops at its
    // end and the panel keeps the local value 1, so hiding it later just sets 0.
    // ---- the poem, word by word (the Python view's begin_intro) ---------------------------

    namespace
    {
        // INTRO_WAIT, INTRO_WORD, INTRO_WORD_S, INTRO_GAP, INTRO_REST_S
        constexpr double kIntroWait = 0.35, kIntroWord = 0.16, kIntroWordS = 0.55, kIntroGap = 0.15, kIntroRestS = 0.75;
        double smooth(double x)
        {
            x = (std::clamp)(x, 0.0, 1.0);
            return x * x * (3 - 2 * x);
        }
    }

    void MainWindow::PlayIntro(bool keepPlanet)
    {
        EndIntro();
        const std::wstring poem(PagePoem().Text());
        if (!AnimationsOn() || poem.empty()) return;
        m_introOn = true;
        m_introKeepPlanet = keepPlanet;
        m_introPage = m_page;
        m_introStart = std::chrono::steady_clock::now();
        m_introRest = false;
        m_noteAt = -1;
        m_noteText = std::wstring(PageNote().Text());
        // the poem as one run per word, each with its own brush to fade
        auto base = PagePoem().Foreground().try_as<Media::SolidColorBrush>();
        m_introColor = base ? base.Color() : winrt::Windows::UI::Color{ 0x8b, 0x80, 0x80, 0x80 };
        m_introWords.clear();
        auto inlines = PagePoem().Inlines();
        inlines.Clear();
        size_t at = 0;
        while (at <= poem.size())
        {
            size_t end = poem.find_first_of(L" \n", at);
            if (end == std::wstring::npos) end = poem.size();
            if (end > at)
            {
                Documents::Run run;
                run.Text(hstring(poem.substr(at, end - at)));
                auto col = m_introColor;
                col.A = 0;
                Media::SolidColorBrush brush(col);
                run.Foreground(brush);
                inlines.Append(run);
                m_introWords.push_back(brush);
            }
            if (end >= poem.size()) break;
            if (poem[end] == L'\n') inlines.Append(Documents::LineBreak());
            else
            {
                Documents::Run space;
                space.Text(L" ");
                inlines.Append(space);
            }
            at = end + 1;
        }
        // everything else waits for the poem
        for (UIElement e : { PageHero().as<UIElement>(), PageHint().as<UIElement>(), PageNote().as<UIElement>(),
                             StartButton().as<UIElement>(), OptionsLink().as<UIElement>() })
            e.Opacity(0.0);
        if (!keepPlanet)
        {
            // (a fade already running, e.g. the results closing just now, would show it anyway)
            if (m_fade)
            {
                m_fade.Stop();
                m_fade = nullptr;
            }
            PlanetPanel().Opacity(0.0);
        }
        m_introToken = Media::CompositionTarget::Rendering([this](auto&&, auto&&) { IntroTick(); });
    }

    void MainWindow::IntroTick()
    {
        if (!m_introOn) return;
        if (m_page != m_introPage || SectionView().Visibility() != Visibility::Visible || ResultsView().Visibility() == Visibility::Visible)
        {
            EndIntro();
            return;
        }
        const double e = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_introStart).count();
        for (size_t k = 0; k < m_introWords.size(); ++k)
        {
            const double a = smooth((e - kIntroWait - static_cast<double>(k) * kIntroWord) / kIntroWordS);
            auto col = m_introColor;
            col.A = static_cast<uint8_t>(m_introColor.A * a + 0.5);
            m_introWords[k].Color(col);
        }
        const double poemIn = kIntroWait + (std::max)(0.0, static_cast<double>(m_introWords.size()) - 1) * kIntroWord + kIntroWordS;
        const double restAt = poemIn + kIntroGap;
        if (e >= restAt)
        {
            if (!m_introRest)
            {
                m_introRest = true;
                if (!m_introKeepPlanet) FadeInPlanet();
            }
            const double k = smooth((e - restAt) / kIntroRestS);
            for (UIElement el : { PageHero().as<UIElement>(), PageHint().as<UIElement>(), StartButton().as<UIElement>(), OptionsLink().as<UIElement>() })
                el.Opacity(k);
        }
        // the note: rises in with the page, counts up to its number, then a shine crosses it once
        if (!m_noteText.empty() && e >= restAt + 0.2)
        {
            if (m_noteAt < 0)
            {
                m_noteAt = e;
                PageNote().Opacity(1.0);
                m_noteBrush = PageNote().Foreground();
                auto v = Hosting::ElementCompositionPreview::GetElementVisual(PageNote());
                Hosting::ElementCompositionPreview::SetIsTranslationEnabled(PageNote(), true);
                auto comp = v.Compositor();
                auto ease = comp.CreateCubicBezierEasingFunction({ 0.16f, 1.f }, { 0.3f, 1.f });
                auto rise = comp.CreateVector3KeyFrameAnimation();
                rise.InsertKeyFrame(0.f, { 0.f, 14.f, 0.f });
                rise.InsertKeyFrame(1.f, { 0.f, 0.f, 0.f }, ease);
                rise.Duration(std::chrono::milliseconds(650));
                v.StartAnimation(L"Translation", rise);
                auto fade = comp.CreateScalarKeyFrameAnimation();
                fade.InsertKeyFrame(0.f, 0.f);
                fade.InsertKeyFrame(1.f, 1.f, ease);
                fade.Duration(std::chrono::milliseconds(450));
                v.StartAnimation(L"Opacity", fade);
                v.CenterPoint({ 0.f, static_cast<float>(PageNote().ActualHeight() / 2), 0.f });
                auto pop = comp.CreateVector3KeyFrameAnimation();
                pop.InsertKeyFrame(0.f, { 0.92f, 0.92f, 1.f });
                pop.InsertKeyFrame(0.6f, { 1.05f, 1.05f, 1.f }, ease);
                pop.InsertKeyFrame(1.f, { 1.f, 1.f, 1.f }, ease);
                pop.Duration(std::chrono::milliseconds(700));
                v.StartAnimation(L"Scale", pop);
            }
            const double n = e - m_noteAt;
            // count up the first number in it ("Freed 1.4 GB": 0.0 -> 1.4), keeping its decimals
            {
                const std::wstring& t = m_noteText;
                size_t a = t.find_first_of(L"0123456789");
                std::wstring shown = t;
                if (a != std::wstring::npos)
                {
                    size_t b = a;
                    while (b < t.size() && (iswdigit(t[b]) || (t[b] == L'.' && b + 1 < t.size() && iswdigit(t[b + 1])) || t[b] == L',')) ++b;
                    std::wstring num = t.substr(a, b - a);
                    num.erase(std::remove(num.begin(), num.end(), L','), num.end());
                    const double target = _wtof(num.c_str());
                    const size_t dot = num.find(L'.');
                    const int decimals = dot == std::wstring::npos ? 0 : static_cast<int>(num.size() - dot - 1);
                    const double x = (std::clamp)(n / 1.0, 0.0, 1.0);
                    const double eased = 1 - std::pow(1 - x, 3);
                    wchar_t buf[64];
                    swprintf_s(buf, L"%.*f", decimals, target * eased);
                    shown = t.substr(0, a) + buf + t.substr(b);
                }
                PageNote().Text(hstring(shown));
            }
            // the shine: a light band sweeping left to right once the number has landed
            const double s = (n - 1.0) / 0.9;
            if (s > 0 && s < 1)
            {
                auto accent = m_noteBrush ? m_noteBrush.try_as<Media::SolidColorBrush>() : nullptr;
                const auto base = accent ? accent.Color() : winrt::Windows::UI::Color{ 255, 96, 165, 250 };
                if (!m_noteShine)
                {
                    m_noteShine = Media::LinearGradientBrush();
                    m_noteShine.StartPoint({ 0, 0.5 });
                    m_noteShine.EndPoint({ 1, 0.5 });
                    auto light = base;
                    light.R = static_cast<uint8_t>(base.R + (255 - base.R) * 0.75);
                    light.G = static_cast<uint8_t>(base.G + (255 - base.G) * 0.75);
                    light.B = static_cast<uint8_t>(base.B + (255 - base.B) * 0.75);
                    for (auto col : { base, base, light, base, base })
                    {
                        Media::GradientStop stop;
                        stop.Color(col);
                        m_noteShine.GradientStops().Append(stop);
                    }
                    PageNote().Foreground(m_noteShine);
                }
                const double mid = -0.25 + 1.5 * smooth(s);
                const double offs[] = { 0.0, mid - 0.18, mid, mid + 0.18, 1.0 };
                for (uint32_t i = 0; i < 5; ++i) m_noteShine.GradientStops().GetAt(i).Offset((std::clamp)(offs[i], 0.0, 1.0));
            }
            else if (s >= 1 && m_noteShine)
            {
                PageNote().Foreground(m_noteBrush);
                m_noteShine = nullptr;
            }
        }
        if (e >= restAt + kIntroRestS && (m_noteText.empty() || (m_noteAt >= 0 && e - m_noteAt > 2.0))) EndIntro();
    }

    void MainWindow::EndIntro()
    {
        if (!m_introOn) return;
        m_introOn = false;
        Media::CompositionTarget::Rendering(m_introToken);
        m_introToken = {};
        const auto poem = kPages[m_page].poem;   // (the page shown now: it may have changed)
        PagePoem().Inlines().Clear();
        PagePoem().Text(hstring(poem));
        m_introWords.clear();
        for (UIElement e : { PageHero().as<UIElement>(), PageHint().as<UIElement>(), PageNote().as<UIElement>(),
                             StartButton().as<UIElement>(), OptionsLink().as<UIElement>() })
            e.Opacity(1.0);
        if (m_noteBrush) PageNote().Foreground(m_noteBrush);
        m_noteShine = nullptr;
        m_noteBrush = nullptr;
        if (!m_noteText.empty() && m_introPage == m_page) PageNote().Text(hstring(m_noteText));
        if (!m_introRest && !m_introKeepPlanet) FadeInPlanet();
        m_introKeepPlanet = false;
        m_introPage = SIZE_MAX;
    }

    void MainWindow::FadeInPlanet()
    {
        if (m_fade)
        {
            m_fade.Stop();
            m_fade = nullptr;
        }
        // (the poem holds the planet back until its words are in: nothing else brings it early)
        if (m_introOn && !m_introKeepPlanet && !m_introRest)
        {
            PlanetPanel().Opacity(0.0);
            return;
        }
        PlanetPanel().Opacity(1.0);
        if (!AnimationsOn())
        {
            return;
        }
        Media::Animation::DoubleAnimation fade;
        fade.From(0.0);
        fade.To(1.0);
        fade.Duration(DurationHelper::FromTimeSpan(std::chrono::milliseconds(420)));
        Media::Animation::CubicEase ease;
        ease.EasingMode(Media::Animation::EasingMode::EaseOut);
        fade.EasingFunction(ease);
        m_fade = Media::Animation::Storyboard();
        m_fade.FillBehavior(Media::Animation::FillBehavior::Stop);
        Media::Animation::Storyboard::SetTarget(fade, PlanetPanel());
        Media::Animation::Storyboard::SetTargetProperty(fade, L"Opacity");
        m_fade.Children().Append(fade);
        m_fade.Completed([this](auto&&, auto&&) { m_fade = nullptr; });
        m_fade.Begin();
    }

    // ---- the welcome film ------------------------------------------------------------------

    void MainWindow::StartWelcome()
    {
        if (m_welcome || !m_planets) return;
        CloseAbout();
        EndIntro();
        // Clean > Cleanup waits under the film, its planet resting until Earth lands on it.
        m_lastPage[0] = 0;
        ShowSection(0);
        m_welcomeHides = true;
        UpdatePlanetVisibility();
        wchar_t exe[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
        ::orbit::app::WelcomeFilm::Hooks hooks;
        hooks.landing = [this]
        {
            UpdatePlacement();
            const double w = PlanetPanel().ActualWidth(), h = PlanetPanel().ActualHeight();
            const auto at = PlanetPanel().TransformToVisual(Root()).TransformPoint({ 0, 0 });
            return ::orbit::app::WelcomeFilm::Landing{ at.X + m_placement.center_x * w, at.Y + m_placement.center_y * h,
                                                       m_placement.radius * (std::min)(w, h) };
        };
        hooks.tint = [this]
        {
            const bool dark = Root().ActualTheme() == ElementTheme::Dark;
            const auto c = dark ? kSections[0].dark : kSections[0].light;
            return std::array<std::uint8_t, 3>{ c.r, c.g, c.b };
        };
        hooks.spin = [this] { return m_planets ? m_planets->spin() : -1.0; };
        hooks.on_land = [this]
        {
            // seen on this PC: not again (About can play it again)
            m_settings["welcome_pc"] = ::orbit::app::machine_id();
            SaveSettings();
            m_welcomeHides = false;
            if (m_fade)
            {
                m_fade.Stop();
                m_fade = nullptr;
            }
            PlanetPanel().Opacity(1.0);   // (Earth is already where the film put it: no fade)
            UpdatePlanetVisibility();
            if (m_section == 0 && m_page == 0 && ResultsView().Visibility() != Visibility::Visible) PlayIntro(true);
        };
        hooks.on_done = [this]
        {
            m_dispatcher.TryEnqueue([this]
            {
                m_welcome.reset();
                ContentRoot().Focus(FocusState::Programmatic);
            });
        };
        try
        {
            m_welcome = std::make_unique<::orbit::app::WelcomeFilm>(Root(), std::filesystem::path(exe).parent_path() / L"Assets" / L"Maps",
                                                                     std::move(hooks));
        }
        catch (...)
        {
            m_welcome.reset();
            m_welcomeHides = false;
            UpdatePlanetVisibility();
            return;
        }
#ifndef NDEBUG
        // Tests: ORBIT_TEST_WELCOME_AT=<seconds> stops the film at that moment (to look at it);
        // ORBIT_TEST_WELCOME_SKIP=<seconds> presses Skip that long after it starts.
        wchar_t v[32]{};
        if (::GetEnvironmentVariableW(L"ORBIT_TEST_WELCOME_AT", v, 32)) m_welcome->hold(_wtof(v));
        if (::GetEnvironmentVariableW(L"ORBIT_TEST_WELCOME_SKIP", v, 32))
        {
            auto timer = m_dispatcher.CreateTimer();
            timer.Interval(std::chrono::milliseconds(static_cast<int>(_wtof(v) * 1000)));
            timer.IsRepeating(false);
            timer.Tick([this](auto&&, auto&&) { if (m_welcome) m_welcome->skip(); });
            timer.Start();
            m_testTimer = timer;
        }
#endif
    }

    // ---- search (Ctrl+K) ------------------------------------------------------------------

    std::vector<MainWindow::SearchEntry> MainWindow::SearchEntries()
    {
        std::vector<SearchEntry> out;
        const bool dark = Root().ActualTheme() == ElementTheme::Dark;
        const std::wstring other = dark ? L"light" : L"dark";
        out.push_back({ L"Switch to " + other + L" theme", L"Settings · appearance",
                        Lower(L"Switch to " + other + L" theme theme " + other + L" dark light appearance mode"),
                        [this, other] { SetAppearance(other); } });
        out.push_back({ L"About Orbit", L"The planets, their poems and the credits", L"about orbit planets poems credits version",
                        [this] { OpenAbout(); } });
        for (size_t i = 0; i < kPages.size(); ++i)
        {
            const std::wstring key(kPages[i].key);
            // (the Python palette's words, plus the tab's label and the page's planet)
            std::wstring planet;
            for (const auto& ap : ::orbit::app::kAboutPlanets)
                if (ap.planet == kPages[i].planet) planet = std::wstring(ap.name);
            out.push_back({ key, L"Page", Lower(key + L" " + std::wstring(kPages[i].label) + L" " + planet + L" " + Words(key)),
                            [this, i] {
                                for (size_t s = 0; s < kSections.size(); ++s)
                                {
                                    if (kSections[s].name != kPages[i].section) continue;
                                    m_lastPage[s] = i;
                                    ShowSection(static_cast<int>(s));
                                }
                            } });
        }
        out.push_back({ L"Settings", L"Page", Lower(L"Settings " + Words(L"Settings")), [this] { ShowSettings(); } });
        return out;
    }

    // Every word typed must appear in the entry's words (the Python palette's rule); all of them
    // when nothing is typed.
    void MainWindow::ShowMatches(std::wstring const& query)
    {
        std::vector<std::wstring> words;
        std::wistringstream in(Lower(query));
        for (std::wstring w; in >> w;) words.push_back(w);
        m_matches.clear();
        auto items = single_threaded_observable_vector<IInspectable>();
        for (auto& e : SearchEntries())
        {
            if (std::all_of(words.begin(), words.end(), [&](auto const& w) { return e.words.find(w) != std::wstring::npos; }))
            {
                items.Append(box_value(hstring(e.label + L"   ·   " + e.sub)));
                m_matches.push_back(std::move(e));
            }
        }
        SearchBox().ItemsSource(items);
        SearchBox().IsSuggestionListOpen(true);
    }

    void MainWindow::SearchBox_TextChanged(Controls::AutoSuggestBox const& sender,
                                           Controls::AutoSuggestBoxTextChangedEventArgs const& e)
    {
        if (e.Reason() == Controls::AutoSuggestionBoxTextChangeReason::UserInput)
        {
            ShowMatches(std::wstring(sender.Text()));
        }
    }

    void MainWindow::SearchBox_GotFocus(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMatches(std::wstring(SearchBox().Text()));
    }

    void MainWindow::SearchBox_QuerySubmitted(Controls::AutoSuggestBox const& sender,
                                              Controls::AutoSuggestBoxQuerySubmittedEventArgs const& e)
    {
        size_t pick = 0;
        if (auto chosen = e.ChosenSuggestion())
        {
            const auto text = unbox_value<hstring>(chosen);
            for (size_t i = 0; i < m_matches.size(); ++i)
                if (text == hstring(m_matches[i].label + L"   ·   " + m_matches[i].sub)) pick = i;
        }
        else
        {
            ShowMatches(std::wstring(e.QueryText()));
        }
        if (pick < m_matches.size())
        {
            auto run = m_matches[pick].run;
            m_matches.clear();
            sender.ItemsSource(single_threaded_observable_vector<IInspectable>());   // (nothing left to reopen)
            sender.Text(L"");
            sender.IsSuggestionListOpen(false);
            run();
            ContentRoot().Focus(FocusState::Programmatic);   // (back to the page)
        }
    }

    void MainWindow::Search_Invoked(Input::KeyboardAccelerator const&, Input::KeyboardAcceleratorInvokedEventArgs const& e)
    {
        e.Handled(true);
        if (!Nav().IsPaneOpen()) Nav().IsPaneOpen(true);
        SearchBox().Focus(FocusState::Keyboard);
    }

    void MainWindow::Escape_Invoked(Input::KeyboardAccelerator const&, Input::KeyboardAcceleratorInvokedEventArgs const& e)
    {
        if (m_welcome)
        {
            m_welcome->skip();
            e.Handled(true);
        }
        else if (AboutOverlay().Visibility() == Visibility::Visible)
        {
            CloseAbout();
            e.Handled(true);
        }
        else if (OnStatusPage())
        {
            m_statusOpen = false;   // back to the sun page
            RenderTool();
            e.Handled(true);
        }
    }

    // ---- About ------------------------------------------------------------------------------

    void MainWindow::OpenAbout()
    {
        AboutOverlay().Visibility(Visibility::Visible);
    }

    void MainWindow::CloseAbout()
    {
        AboutOverlay().Visibility(Visibility::Collapsed);
    }

    void MainWindow::About_Click(IInspectable const&, RoutedEventArgs const&)
    {
        OpenAbout();
    }

    void MainWindow::AboutClose_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CloseAbout();
    }

    void MainWindow::AboutOverlay_Tapped(IInspectable const&, Input::TappedRoutedEventArgs const&)
    {
        CloseAbout();   // (a click outside the card)
    }

    void MainWindow::AboutCard_Tapped(IInspectable const&, Input::TappedRoutedEventArgs const& e)
    {
        e.Handled(true);   // (clicks on the card don't close it)
    }

    // ---- notification area, keep awake ------------------------------------------------------

    void MainWindow::TraySwitch_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_updating) return;
        const bool on = TraySwitch().IsOn();
        if (!m_settings.contains("alerts") || !m_settings["alerts"].is_object()) m_settings["alerts"] = ::orbit::Json::object();
        m_settings["alerts"]["tray"] = on;
        SaveSettings();
        if (m_messages) m_messages->show_tray(on);
    }

    // Minimised with "Minimise to the notification area" on: wait beside the clock instead.
    void MainWindow::OnMinimised()
    {
        auto p = AppWindow().Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
        if (p && p.State() == winrt::Microsoft::UI::Windowing::OverlappedPresenterState::Minimized && m_messages &&
            m_messages->tray_shown() && AppWindow().IsVisible())
        {
            AppWindow().Hide();
        }
    }

    void MainWindow::OpenFromTray()
    {
        AppWindow().Show();
        if (auto p = AppWindow().Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
            p && p.State() == winrt::Microsoft::UI::Windowing::OverlappedPresenterState::Minimized)
        {
            p.Restore();
        }
        if (const HWND hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(AppWindow().Id())) ::SetForegroundWindow(hwnd);
    }

    void MainWindow::AwakeSwitch_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_updating) return;
        m_awake = AwakeSwitch().IsOn();
        ::SetThreadExecutionState(m_awake ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS);
    }

    hstring MainWindow::VersionText()
    {
        std::wstring text = L"Orbit ";
        text += ::orbit::kAppVersion;
        text += L" · C++ / WinUI 3 preview";
        return hstring{ text };
    }

    // ---- the Clean tools --------------------------------------------------------------------
    // Each tool page has the planet screen (its Start button), the scan (progress over the planet,
    // with Stop), and the results (a list of what was found, ticked or not, and the action). One
    // scan or action runs at a time; it carries on if you switch pages.

    void MainWindow::BuildTools()
    {
        m_tools[0].model = ::orbit::app::make_cleanup(m_settings, [this] { SaveSettings(); });
        m_tools[1].model = ::orbit::app::make_purge();
        m_tools[2].model = ::orbit::app::make_installers();
        m_tools[3].model = ::orbit::app::make_uninstaller();
        m_tools[4].model = ::orbit::app::make_updates();
        m_tools[5].model = ::orbit::app::make_startup();
        m_tools[6].model = ::orbit::app::make_move(m_settings, [this] { SaveSettings(); });
        m_tools[7].model = ::orbit::app::make_drivers(m_settings);
        m_tools[8].model = ::orbit::app::make_analyze();
        m_tools[9].model = ::orbit::app::make_registry(m_settings, [this] { SaveSettings(); });
        m_tools[10].model = ::orbit::app::make_maintenance();
        m_tools[11].model = ::orbit::app::make_shutdown(m_settings, [this] { SaveSettings(); });
        m_tools[12].model = ::orbit::app::make_crashes();
        m_tools[13].model = ::orbit::app::make_boot();
        m_tools[14].model = ::orbit::app::make_privacy(m_settings, [this] { SaveSettings(); }, [this](bool on) { SetPrivacyAlert(on); });
        m_tools[15].model = ::orbit::app::make_health();
        SetPrivacyAlert(m_settings.contains("privacy_alert") && m_settings["privacy_alert"].is_boolean() && m_settings["privacy_alert"].get<bool>());
        m_listItems = single_threaded_observable_vector<IInspectable>();
        ResultsList().ItemsSource(m_listItems);
        m_undoTimer = m_dispatcher.CreateTimer();
        m_undoTimer.Interval(std::chrono::seconds(7));
        m_undoTimer.Tick([this](auto&&, auto&&)
        {
            if (m_undoHover) return;   // (it stays while pointed at)
            m_undoTimer.Stop();
            UndoBar().IsOpen(false);
        });
    }

    // The live privacy alert: while it's on, a notice (from the tray icon) when an app starts using the
    // camera or microphone. The watcher calls from its own thread; the notice is shown on the UI thread.
    void MainWindow::SetPrivacyAlert(bool on)
    {
        m_privacyWatch.reset();
        if (!on) return;
        auto weak = get_weak();
        auto dq = m_dispatcher;
        m_privacyWatch = std::make_unique<::orbit::insights::PrivacyWatch>([weak, dq](::orbit::Json const& use)
        {
            const std::wstring app = ::orbit::fs::wide(use.value("app", std::string("An app")));
            const std::wstring what = ::orbit::fs::wide(use.value("cap_label", std::string("a device")));
            dq.TryEnqueue([weak, app, what]
            {
                if (auto self = weak.get(); self && self->m_messages)
                    self->m_messages->notify(app + L" is using your " + ::orbit::fs::py_lower(what), L"Orbit's live privacy alert. Turn it off on the Privacy page.");
            });
        });
    }

    MainWindow::Tool* MainWindow::ToolFor(size_t page)
    {
        if (page >= kPages.size()) return nullptr;
        const auto key = kPages[page].key;
        if (key == L"Cleanup") return &m_tools[0];
        if (key == L"Purge") return &m_tools[1];
        if (key == L"Installers") return &m_tools[2];
        if (key == L"Uninstaller") return &m_tools[3];
        if (key == L"Programs") return &m_tools[4];
        if (key == L"Startup Apps") return &m_tools[5];
        if (key == L"Move") return &m_tools[6];
        if (key == L"Drivers") return &m_tools[7];
        if (key == L"Analyze") return &m_tools[8];
        if (key == L"Registry") return &m_tools[9];
        if (key == L"Maintenance") return &m_tools[10];
        if (key == L"Shutdown Scheduler") return &m_tools[11];
        if (key == L"Crashes") return &m_tools[12];
        if (key == L"Boot") return &m_tools[13];
        if (key == L"Privacy") return &m_tools[14];
        if (key == L"Health") return &m_tools[15];
        return nullptr;
    }

    void MainWindow::SetStatus(std::wstring const& text, size_t page)
    {
        m_statusText = text;
        m_statusView = page == SIZE_MAX ? StatusView() : static_cast<int64_t>(page);
        ShowStatus();
    }

    void MainWindow::ShowStatus()
    {
        const bool here = !m_statusText.empty() && m_statusView == StatusView();
        StatusLabel().Text(hstring(here ? m_statusText : m_statusNote));
    }

    void MainWindow::RenderTool()
    {
        struct StageAfter { MainWindow* w; ~StageAfter() { w->UpdateStage(); } } stageAfter{ this };   // (ShutdownStage.cpp)
        // Status: its own page (cards, history, programs), with the sun in its Health card
        const bool status = OnStatusPage();
        if (m_status) m_status->root().Visibility(status ? Visibility::Visible : Visibility::Collapsed);
        if (status)
        {
            PageText().Visibility(Visibility::Collapsed);
            ResultsView().Visibility(Visibility::Collapsed);
            UpdatePlacement();
            UpdatePlanetVisibility();
            return;
        }
        Tool* t = ToolFor(m_page);
        const auto& p = kPages[m_page];
        if (!t && m_status && p.key == L"Status")
        {
            // its sun page, with View
            PageText().Visibility(Visibility::Visible);
            ResultsView().Visibility(Visibility::Collapsed);
            StartButton().Visibility(Visibility::Visible);
            StartButton().IsEnabled(true);
            Controls::ToolTipService::SetToolTip(StartButton(), box_value(L"See your PC live: health, processor, memory, drives and programs"));
            ScanPanel().Visibility(Visibility::Collapsed);
            PageNote().Visibility(Visibility::Collapsed);
            OptionsLink().Visibility(Visibility::Collapsed);
            UpdatePlacement();
            UpdatePlanetVisibility();
            return;
        }
        const bool results = t && (t->mode == Tool::Mode::Results || t->mode == Tool::Mode::Working);
        PageText().Visibility(results ? Visibility::Collapsed : Visibility::Visible);
        ResultsView().Visibility(results ? Visibility::Visible : Visibility::Collapsed);
        if (!t)
        {
            StartButton().Visibility(p.start.empty() ? Visibility::Collapsed : Visibility::Visible);
            StartButton().IsEnabled(false);
            Controls::ToolTipService::SetToolTip(StartButton(), box_value(L"Not ported to the C++ version yet: it comes in a later phase"));
            ScanPanel().Visibility(Visibility::Collapsed);
            PageNote().Visibility(Visibility::Collapsed);
            OptionsLink().Visibility(Visibility::Collapsed);
            UpdatePlanetVisibility();
            return;
        }
        // (a one-click job shows its progress where a scan's does, without Stop)
        const bool scanning = t->mode == Tool::Mode::Scanning || t->mode == Tool::Mode::Running;
        StartButton().Visibility(scanning || results ? Visibility::Collapsed : Visibility::Visible);
        StartButton().IsEnabled(!Busy());
        Controls::ToolTipService::SetToolTip(StartButton(), box_value(hstring(
            Busy() ? std::wstring(L"Wait until the current task finishes") : t->model->start_tip())));
        const bool cleanup = t == &m_tools[0], maintenance = t == &m_tools[10];
        // the link under the button: Cleanup's options, or Maintenance's full list of jobs to tick
        OptionsLink().Content(box_value(cleanup ? L"Cleaning options" : L"Choose jobs"));
        Controls::ToolTipService::SetToolTip(OptionsLink(), box_value(cleanup
            ? L"Cookies to keep, your own folders to clean, and what's never touched"
            : L"All of Windows' refresh jobs, to tick the ones to run (Explorer restart, network reset and more)"));
        OptionsLink().Visibility((cleanup || maintenance) && !scanning && !results ? Visibility::Visible : Visibility::Collapsed);
        OptionsButton().Visibility(cleanup ? Visibility::Visible : Visibility::Collapsed);
        PageNote().Text(hstring(t->note));
        PageNote().Visibility(t->note.empty() || scanning ? Visibility::Collapsed : Visibility::Visible);
        ScanPanel().Visibility(scanning ? Visibility::Visible : Visibility::Collapsed);
        if (scanning)
        {
            ScanLine().Text(hstring(t->line));
            ScanProgress().IsIndeterminate(t->frac < 0);
            if (t->frac >= 0) ScanProgress().Value(t->frac);
            StopButton().Visibility(t->mode == Tool::Mode::Scanning ? Visibility::Visible : Visibility::Collapsed);
            StopButton().IsEnabled(!(t->cancel && *t->cancel));
        }
        if (results)
        {
            const bool working = t->mode == Tool::Mode::Working;
            const auto [head, sub] = t->model->header();
            ResultsHead().Text(hstring(head));
            ResultsSub().Text(hstring(sub));
            const auto [label, ok] = t->model->action();
            ActionButton().Content(box_value(hstring(label)));
            ActionButton().IsEnabled(ok && !Busy());
            ActionButton().Visibility(label.empty() ? Visibility::Collapsed : Visibility::Visible);   // (nothing to do)
            RescanButton().IsEnabled(!Busy());
            CloseResultsButton().IsEnabled(!working);
            FilterBox().IsEnabled(!working);
            ResultsFoot().Text(hstring(t->model->footer()));
            WorkProgress().Visibility(working ? Visibility::Visible : Visibility::Collapsed);
            WorkLine().Visibility(working ? Visibility::Visible : Visibility::Collapsed);
            if (working)
            {
                WorkProgress().Value((std::max)(0.0, t->frac));
                WorkLine().Text(hstring(t->line));
            }
            // the quick choices: the one the ticks match now is shown as chosen
            PresetBar().Children().Clear();
            const auto now = t->model->preset_now();
            for (const auto& [name, key] : t->model->presets())
            {
                Controls::HyperlinkButton b;
                b.Content(box_value(hstring(name)));
                b.Padding(ThicknessHelper::FromLengths(8, 4, 8, 4));
                b.IsEnabled(!working && key != now);
                if (key == now) b.FontWeight(winrt::Windows::UI::Text::FontWeight{ 600 });
                Controls::ToolTipService::SetToolTip(b, box_value(hstring(
                    key == now ? std::wstring(L"This is what's ticked now") : t->model->preset_tip(key))));
                b.Click([this, key = key](auto&&, auto&&)
                {
                    Tool* tool = ToolFor(m_page);
                    if (!tool || tool->mode != Tool::Mode::Results) return;
                    tool->model->preset(key);
                    RowChanged();
                });
                PresetBar().Children().Append(b);
            }
            TickLabel().Visibility(t->model->presets().empty() ? Visibility::Collapsed : Visibility::Visible);
            RenderTilesAndViews(*t->model, working);
            // the extra actions beside the main one
            ExtraBar().Children().Clear();
            for (const auto& x : t->model->extras())
            {
                Controls::Button b;
                b.Content(box_value(hstring(x.label)));
                b.Padding(ThicknessHelper::FromLengths(16, 9, 16, 9));
                b.IsEnabled(x.enabled && !working && !Busy());
                if (!x.tip.empty()) Controls::ToolTipService::SetToolTip(b, box_value(hstring(x.tip)));
                b.Click([this, key = x.key](auto&&, auto&&) { RunAction(key); });
                ExtraBar().Children().Append(b);
            }
            if (m_iconPage != m_page || m_listPage != m_page)
            {
                m_iconCache.clear();
                m_iconPage = m_page;
            }
            RefreshList(m_listPage != m_page);
        }
        UpdatePlanetVisibility();
    }

    // The list keeps its containers (and its place) when rows come and go: only the stretch that
    // changed is taken out or put in, and the rows on screen are filled in again.
    void MainWindow::RefreshList(bool reset)
    {
        Tool* t = ToolFor(m_page);
        if (!t) return;
        auto rows = t->model->rows();
        if (reset)
        {
            std::vector<IInspectable> items;
            items.reserve(rows.size());
            for (const auto& r : rows) items.push_back(box_value(r.key));
            m_rows = std::move(rows);
            m_rowIndex.clear();
            for (size_t i = 0; i < m_rows.size(); ++i) m_rowIndex[m_rows[i].key] = i;
            m_listItems.ReplaceAll(items);
            m_listPage = m_page;
        }
        else
        {
            const size_t oldN = m_rows.size(), newN = rows.size();
            size_t pre = 0;
            while (pre < oldN && pre < newN && m_rows[pre].key == rows[pre].key) ++pre;
            size_t suf = 0;
            while (suf < oldN - pre && suf < newN - pre && m_rows[oldN - 1 - suf].key == rows[newN - 1 - suf].key) ++suf;
            m_rows = std::move(rows);
            m_rowIndex.clear();
            for (size_t i = 0; i < m_rows.size(); ++i) m_rowIndex[m_rows[i].key] = i;
            for (size_t i = pre; i < oldN - suf; ++i) m_listItems.RemoveAt(static_cast<uint32_t>(pre));
            for (size_t i = pre; i < newN - suf; ++i) m_listItems.InsertAt(static_cast<uint32_t>(i), box_value(m_rows[i].key));
        }
        for (uint32_t i = 0; i < m_listItems.Size(); ++i)
        {
            auto c = ResultsList().ContainerFromIndex(i).try_as<Controls::ListViewItem>();
            if (!c) continue;
            if (auto root = c.ContentTemplateRoot().try_as<Controls::Grid>(); root && i < m_rows.size())
            {
                FillRow(root, m_rows[i]);
            }
        }
        const auto [title, text] = t->model->empty();
        EmptyTitle().Text(hstring(title));
        EmptyText().Text(hstring(text));
        const bool was = EmptyPanel().Visibility() == Visibility::Visible;
        EmptyPanel().Visibility(m_rows.empty() ? Visibility::Visible : Visibility::Collapsed);
        if (m_rows.empty() && !was) ::orbit::app::motion::play(EmptyPanel().Children().GetAt(0), ::orbit::app::motion::Kind::Pop);
    }

    void MainWindow::ResultsList_ContainerContentChanging(Controls::ListViewBase const&,
                                                          Controls::ContainerContentChangingEventArgs const& e)
    {
        if (e.InRecycleQueue()) return;
        auto root = e.ItemContainer().ContentTemplateRoot().try_as<Controls::Grid>();
        if (!root) return;
        HookRow(root);
        const auto it = m_rowIndex.find(unbox_value<std::int64_t>(e.Item()));
        if (it != m_rowIndex.end()) FillRow(root, m_rows[it->second]);
    }

    void MainWindow::FillRow(Controls::Grid const& root, ::orbit::app::ToolRow const& row)
    {
        Tool* t = ToolFor(m_page);
        const bool working = !t || t->mode != Tool::Mode::Results;
        const bool dark = Root().ActualTheme() == ElementTheme::Dark;
        auto kids = root.Children();
        root.Padding(ThicknessHelper::FromLengths(row.indent ? 30.0 + 22.0 * (row.indent - 1) : 0, row.heading ? 14 : 4, 0, row.heading ? 2 : 4));
        root.MinHeight(row.heading ? 30 : 48);

        auto chevron = kids.GetAt(0).as<Controls::FontIcon>();
        chevron.Visibility(row.chevron ? Visibility::Visible : Visibility::Collapsed);
        chevron.Glyph(row.open ? L"\xE70D" : L"\xE76C");

        auto check = kids.GetAt(1).as<Controls::CheckBox>();
        check.Visibility(row.tick >= 0 ? Visibility::Visible : Visibility::Collapsed);
        if (row.tick == 2) check.IsChecked(nullptr);
        else check.IsChecked(row.tick == 1);
        check.IsEnabled(!working && !row.shielded);

        auto text = kids.GetAt(2).as<Controls::StackPanel>().Children();
        auto title = text.GetAt(0).as<Controls::TextBlock>();
        title.Text(hstring(row.title));
        title.FontWeight(winrt::Windows::UI::Text::FontWeight{ static_cast<uint16_t>(row.group || row.heading ? 600 : 400) });
        title.FontSize(row.heading ? 12.0 : 14.0);
        title.CharacterSpacing(row.heading ? 40 : 0);
        title.Opacity(row.shielded ? 0.6 : row.heading ? 0.72 : 1.0);
        auto sub = text.GetAt(1).as<Controls::TextBlock>();
        sub.Text(hstring(row.sub));
        sub.Visibility(row.sub.empty() ? Visibility::Collapsed : Visibility::Visible);
        Controls::ToolTipService::SetToolTip(sub, row.sub.empty() ? nullptr : box_value(hstring(row.sub)));

        auto right = kids.GetAt(3).as<Controls::TextBlock>();
        right.Text(hstring(row.right));
        right.FontWeight(winrt::Windows::UI::Text::FontWeight{ static_cast<uint16_t>(row.group ? 600 : 400) });

        auto shield = kids.GetAt(4).as<Controls::Button>();
        shield.Visibility(row.shield ? Visibility::Visible : Visibility::Collapsed);
        shield.IsEnabled(!working);
        auto icon = shield.Content().as<Controls::FontIcon>();
        if (row.shielded)
        {
            const auto accent = winrt::Windows::UI::ViewManagement::UISettings().GetColorValue(
                dark ? winrt::Windows::UI::ViewManagement::UIColorType::AccentLight2
                     : winrt::Windows::UI::ViewManagement::UIColorType::AccentDark1);
            icon.Foreground(Media::SolidColorBrush(accent));
        }
        else
        {
            icon.ClearValue(Controls::IconElement::ForegroundProperty());
            icon.Opacity(0.55);
        }
        if (row.shielded) icon.Opacity(1.0);
        Controls::ToolTipService::SetToolTip(shield, box_value(row.shielded
            ? L"Protected: it won't be cleaned. Click to let it be cleaned again"
            : L"Protect it: it won't be cleaned until you click here again"));

        auto open = kids.GetAt(5).as<Controls::Button>();
        open.Visibility(row.path.empty() ? Visibility::Collapsed : Visibility::Visible);
        const bool web = row.path.rfind(L"http://", 0) == 0 || row.path.rfind(L"https://", 0) == 0;
        open.Content().as<Controls::FontIcon>().Glyph(web ? L"\xE774" : L"\xE838");
        Controls::ToolTipService::SetToolTip(open, box_value(web ? L"Open its web page" : L"Show it in File Explorer"));

        auto picture = kids.GetAt(6).as<Controls::Image>();
        auto source = row.icon ? IconFor(row.icon) : nullptr;
        picture.Source(source);
        picture.Visibility(source ? Visibility::Visible : Visibility::Collapsed);
        // a picture new to this container grows in (not every time the row is filled again)
        if (source && unbox_value_or<std::int64_t>(picture.Tag(), 0) != row.key)
            ::orbit::app::motion::play(picture, ::orbit::app::motion::Kind::PopIn);
        picture.Tag(box_value(source ? row.key : std::int64_t{0}));
        kids.GetAt(2).as<Controls::StackPanel>().Margin(ThicknessHelper::FromLengths(source ? 38 : 0, 0, 0, 0));
    }

    // A row's picture from the model's icons, made once per list.
    Media::ImageSource MainWindow::IconFor(std::int64_t key)
    {
        if (auto it = m_iconCache.find(key); it != m_iconCache.end()) return it->second;
        Tool* t = ToolFor(m_page);
        auto icons = t ? t->model->icons() : nullptr;
        Media::ImageSource out{ nullptr };
        if (icons)
        {
            std::lock_guard g(icons->lock);
            if (auto it = icons->pixels.find(key); it != icons->pixels.end() && it->second.first > 0)
            {
                const int size = it->second.first;
                const auto& px = it->second.second;
                Media::Imaging::WriteableBitmap bmp(size, size);
                auto buf = bmp.PixelBuffer();
                if (buf.Capacity() >= px.size())
                {
                    std::memcpy(buf.data(), px.data(), px.size());
                    buf.Length(static_cast<uint32_t>(px.size()));
                    bmp.Invalidate();
                    out = bmp;
                }
            }
        }
        m_iconCache.insert_or_assign(key, out);
        return out;
    }

    // A row's buttons are wired once, when its container is made; they find their row through the
    // item the container shows.
    void MainWindow::HookRow(Controls::Grid const& root)
    {
        if (root.Tag()) return;
        root.Tag(box_value(true));
        auto kids = root.Children();
        kids.GetAt(1).as<Controls::CheckBox>().Click([this](IInspectable const& sender, auto&&)
        {
            Tool* t = ToolFor(m_page);
            if (!t || t->mode != Tool::Mode::Results) return;
            t->model->toggle(KeyOf(sender));
            RowChanged();
        });
        kids.GetAt(4).as<Controls::Button>().Click([this](IInspectable const& sender, auto&&)
        {
            Tool* t = ToolFor(m_page);
            if (!t || t->mode != Tool::Mode::Results) return;
            const auto msg = t->model->shield(KeyOf(sender));
            if (!msg.empty()) SetStatus(msg);
            RowChanged();
        });
        {
            using ::orbit::app::motion::Kind;
            using ::orbit::app::motion::on_hover;
            auto shield = kids.GetAt(4).as<Controls::Button>();
            on_hover(shield, shield.Content().as<UIElement>(), Kind::Pop);
            auto open = kids.GetAt(5).as<Controls::Button>();
            on_hover(open, open.Content().as<UIElement>(), Kind::Nudge);
            // a row's picture (a program's icon, the registry's) bobs when the pointer comes onto the row
            auto picture = kids.GetAt(6).as<UIElement>();
            root.PointerEntered([picture](auto&&, auto&&)
            {
                if (picture.Visibility() == Visibility::Visible) ::orbit::app::motion::play(picture, Kind::Pop);
            });
        }
        kids.GetAt(5).as<Controls::Button>().Click([this](IInspectable const& sender, auto&&)
        {
            const auto it = m_rowIndex.find(KeyOf(sender));
            if (it == m_rowIndex.end()) return;
            const std::wstring& path = m_rows[it->second].path;
            if (path.rfind(L"http://", 0) == 0 || path.rfind(L"https://", 0) == 0)
            {
                ::ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                return;
            }
            const std::wstring args = L"/select,\"" + path + L"\"";
            ::ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        });
    }

    std::int64_t MainWindow::KeyOf(IInspectable const& element)
    {
        auto fe = element.try_as<FrameworkElement>();
        if (!fe || !fe.DataContext()) return 0;
        return unbox_value_or<std::int64_t>(fe.DataContext(), 0);
    }

    void MainWindow::RowChanged()
    {
        RenderTool();
    }

    // The summary tiles and the tabs above a tool's results (only pages that have them).
    void MainWindow::RenderTilesAndViews(::orbit::app::ToolModel& model, bool working)
    {
        const auto tiles = model.tiles();
        std::wstring sig = std::to_wstring(m_page);
        for (const auto& tile : tiles) sig += L"|" + tile.value + L"/" + tile.label + L"/" + tile.tip + L"/" + std::to_wstring(tile.tone);
        if (sig != m_tileSig)
        {
            m_tileSig = sig;
            TileBar().Children().Clear();
            TileBar().ColumnDefinitions().Clear();
            static const wchar_t* tones[] = {L"TextFillColorPrimaryBrush", L"SystemFillColorSuccessBrush",
                                             L"SystemFillColorCautionBrush", L"AccentTextFillColorPrimaryBrush"};
            for (size_t i = 0; i < tiles.size(); ++i)
            {
                const auto& tile = tiles[i];
                const int tone = (std::clamp)(tile.tone, 0, 3);
                auto border = Markup::XamlReader::Load(hstring(
                    std::wstring(L"<Border xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' CornerRadius='8' BorderThickness='1' Padding='16,10' "
                                 L"Background='{ThemeResource CardBackgroundFillColorDefaultBrush}' BorderBrush='{ThemeResource CardStrokeColorDefaultBrush}'>"
                                 L"<StackPanel><TextBlock FontSize='26' FontWeight='SemiBold' Foreground='{ThemeResource ") + tones[tone] +
                    L"}' /><TextBlock Foreground='{ThemeResource TextFillColorSecondaryBrush}' TextTrimming='CharacterEllipsis' /></StackPanel></Border>"))
                                  .as<Controls::Border>();
                auto panel = border.Child().as<Controls::StackPanel>();
                panel.Children().GetAt(0).as<Controls::TextBlock>().Text(hstring(tile.value));
                panel.Children().GetAt(1).as<Controls::TextBlock>().Text(hstring(tile.label));
                if (!tile.tip.empty()) Controls::ToolTipService::SetToolTip(border, box_value(hstring(tile.tip)));
                Controls::ColumnDefinition col;
                col.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
                TileBar().ColumnDefinitions().Append(col);
                Controls::Grid::SetColumn(border, static_cast<int32_t>(i));
                TileBar().Children().Append(border);
            }
            TileBar().Visibility(tiles.empty() ? Visibility::Collapsed : Visibility::Visible);
        }
        const auto views = model.views();
        std::wstring vsig = std::to_wstring(m_page);
        for (const auto& [label, key] : views) vsig += L"|" + label;
        m_settingView = true;
        if (vsig != m_viewSig)
        {
            m_viewSig = vsig;
            m_viewKeys.clear();
            ViewBar().Items().Clear();
            for (const auto& [label, key] : views)
            {
                Controls::SelectorBarItem item;
                item.Text(hstring(label));
                ViewBar().Items().Append(item);
                m_viewKeys.push_back(key);
            }
            ViewBar().Visibility(views.empty() ? Visibility::Collapsed : Visibility::Visible);
        }
        const auto now = model.view();
        for (size_t i = 0; i < m_viewKeys.size(); ++i)
            if (m_viewKeys[i] == now && ViewBar().SelectedItem() != ViewBar().Items().GetAt(static_cast<uint32_t>(i)))
                ViewBar().SelectedItem(ViewBar().Items().GetAt(static_cast<uint32_t>(i)));
        ViewBar().IsEnabled(!working);
        m_settingView = false;
    }

    void MainWindow::ViewBar_SelectionChanged(Controls::SelectorBar const& sender, Controls::SelectorBarSelectionChangedEventArgs const&)
    {
        if (m_settingView) return;
        Tool* t = ToolFor(m_page);
        if (!t || t->mode != Tool::Mode::Results) return;
        uint32_t index = 0;
        if (!sender.SelectedItem() || !sender.Items().IndexOf(sender.SelectedItem(), index) || index >= m_viewKeys.size()) return;
        if (t->model->view() == m_viewKeys[index]) return;
        t->model->set_view(m_viewKeys[index]);
        m_listPage = SIZE_MAX;   // (a different list: start it from the top)
        RenderTool();
    }

    void MainWindow::ResultsList_ItemClick(IInspectable const&, Controls::ItemClickEventArgs const& e)
    {
        Tool* t = ToolFor(m_page);
        if (!t || t->mode != Tool::Mode::Results) return;
        const auto key = unbox_value_or<std::int64_t>(e.ClickedItem(), 0);
        t->model->click(key);
        RowChanged();
        // a fold's chevron turns into place
        if (auto it = m_rowIndex.find(key); it != m_rowIndex.end() && m_rows[it->second].chevron)
            if (auto item = ResultsList().ContainerFromItem(e.ClickedItem()).try_as<Controls::ListViewItem>())
                if (auto root = item.ContentTemplateRoot().try_as<Controls::Grid>())
                    ::orbit::app::motion::turn_chevron(root.Children().GetAt(0), m_rows[it->second].open);
    }

    void MainWindow::FilterBox_TextChanged(IInspectable const&, Controls::TextChangedEventArgs const&)
    {
        if (m_updating) return;
        Tool* t = ToolFor(m_page);
        if (!t) return;
        t->model->set_filter(::orbit::fs::py_lower(std::wstring(FilterBox().Text())));
        if (t->mode == Tool::Mode::Results) RowChanged();
    }

    // Progress from the worker: at most every 60 ms, onto the UI thread.
    ::orbit::app::Progress MainWindow::ProgressFor(size_t page)
    {
        struct Throttle
        {
            std::mutex lock;
            std::chrono::steady_clock::time_point last{};
        };
        auto state = std::make_shared<Throttle>();
        auto weak = get_weak();
        auto dq = m_dispatcher;
        return [state, weak, dq, page](std::wstring const& line, double frac)
        {
            {
                std::lock_guard g(state->lock);
                const auto now = std::chrono::steady_clock::now();
                if (now - state->last < std::chrono::milliseconds(60)) return;
                state->last = now;
            }
            dq.TryEnqueue([weak, page, line, frac]
            {
                auto self = weak.get();
                if (!self) return;
                Tool* t = self->ToolFor(page);
                if (!t || (t->mode != Tool::Mode::Scanning && t->mode != Tool::Mode::Working && t->mode != Tool::Mode::Running)) return;
                if (t->cancel && *t->cancel) return;
                t->line = line;
                t->frac = frac;
                if (self->m_page != page) return;
                if (t->mode == Tool::Mode::Scanning || t->mode == Tool::Mode::Running)
                {
                    self->ScanLine().Text(hstring(line));
                    self->ScanProgress().IsIndeterminate(frac < 0);
                    if (frac >= 0) self->ScanProgress().Value(frac);
                }
                else
                {
                    self->WorkLine().Text(hstring(line));
                    self->WorkProgress().Value((std::max)(0.0, frac));
                }
            });
        };
    }

    void MainWindow::Start_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (Tool* t = ToolFor(m_page); t && t->model->one_click())
        {
            RunOnPage(m_page);
            return;
        }
        StartScan();
    }

    // Cleanup: its options. Maintenance: the full list of jobs, to tick (its old scan and list).
    void MainWindow::OptionsLink_Click(IInspectable const& sender, RoutedEventArgs const& e)
    {
        if (ToolFor(m_page) == &m_tools[10])
        {
            StartScan();
            return;
        }
        CleanOptions_Click(sender, e);
    }

    // A one-click tool (Optimize): its job runs from the planet page, its progress where a scan's
    // shows; when it's done the poem plays and the note says so, as after a clean.
    void MainWindow::RunOnPage(size_t page)
    {
        Tool* t = ToolFor(page);
        if (!t || Busy() || t->mode != Tool::Mode::Idle) return;
        EndIntro();
        t->model->choose("quick");
        auto job = t->model->job();
        t->note.clear();
        t->mode = Tool::Mode::Running;
        t->cancel.reset();
        t->line = L"Starting…";
        t->frac = 0;
        m_busyPage = page;
        SetStatus(L"Working…", page);
        RenderTool();
        LaunchJob(page, std::move(job));
    }

    void MainWindow::StartScan()
    {
        StartScanOn(m_page);
    }

    void MainWindow::StartScanOn(size_t page)
    {
        if (page < kPages.size() && kPages[page].key == L"Status" && m_status)
        {
            m_statusOpen = true;   // View: the cards
            RenderTool();
            return;
        }
        Tool* t = ToolFor(page);
        if (!t || Busy() || t->mode == Tool::Mode::Scanning || t->mode == Tool::Mode::Working || t->mode == Tool::Mode::Running) return;
        t->model->clear();
        t->note.clear();
        t->mode = Tool::Mode::Scanning;
        t->cancel = std::make_shared<std::atomic<bool>>(false);
        t->line = L"Starting…";
        t->frac = -1;
        m_busyPage = page;
        SetStatus(L"Scanning. Nothing is changed while scanning.", page);
        RenderTool();
        auto scanner = t->model->scanner();
        auto cancel = t->cancel;
        auto progress = ProgressFor(page);
        auto weak = get_weak();
        auto dq = m_dispatcher;
        std::thread([scanner, cancel, progress, weak, dq, page]
        {
            auto result = std::make_shared<::orbit::Json>();
            std::string error;
            try
            {
                *result = scanner(*cancel, progress);
            }
            catch (const std::exception& e)
            {
                error = *e.what() ? e.what() : "unknown error";
            }
            catch (...)
            {
                error = "unknown error";
            }
            dq.TryEnqueue([weak, page, result, error]
            {
                if (auto self = weak.get()) self->ScanDone(page, std::move(*result), error);
            });
        }).detach();
    }

    void MainWindow::ScanDone(size_t page, ::orbit::Json result, std::string error)
    {
        Tool* t = ToolFor(page);
        if (!t) return;
        m_busyPage = SIZE_MAX;
        if (t->cancel && *t->cancel)
        {
            t->mode = Tool::Mode::Idle;
            SetStatus(L"Scan stopped. Nothing was changed.", page);
        }
        else if (!error.empty())
        {
            t->mode = Tool::Mode::Idle;
            SetStatus(L"The scan failed: " + ::orbit::fs::wide(error), page);
            RecordResults(*t->model, true);
        }
        else
        {
            t->model->set_result(std::move(result));
            t->mode = Tool::Mode::Results;
            SetStatus(t->model->scan_status(), page);
            RecordResults(*t->model, false);
        }
        if (page == m_page) m_listPage = SIZE_MAX;   // (a fresh list)
        RenderTool();
    }

    void MainWindow::Stop_Click(IInspectable const&, RoutedEventArgs const&)
    {
        StopScan();
    }

    void MainWindow::StopScan()
    {
        Tool* t = ToolFor(m_page);
        if (!t || t->mode != Tool::Mode::Scanning || !t->cancel) return;
        *t->cancel = true;
        t->line = L"Stopping…";
        SetStatus(L"Stopping the scan…");
        RenderTool();
    }

    void MainWindow::Rescan_Click(IInspectable const&, RoutedEventArgs const&)
    {
        StartScan();
    }

    void MainWindow::Rescan_Invoked(Input::KeyboardAccelerator const&, Input::KeyboardAcceleratorInvokedEventArgs const& e)
    {
        Tool* t = ToolFor(m_page);
        if (!t || m_section < 0 || t->mode != Tool::Mode::Results) return;
        e.Handled(true);
        StartScan();
    }

    void MainWindow::CloseResults_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CloseResults();
    }

    void MainWindow::CloseResults()
    {
        Tool* t = ToolFor(m_page);
        if (!t || t->mode != Tool::Mode::Results) return;
        t->mode = Tool::Mode::Idle;
        t->model->clear();
        RenderTool();
    }

    winrt::Windows::Foundation::IAsyncOperation<Controls::ContentDialogResult>
    MainWindow::ShowDialog(std::wstring const& title, std::wstring const& body, std::wstring const& primary, std::wstring const& close)
    {
        Controls::ContentDialog dialog;
        dialog.XamlRoot(Root().XamlRoot());
        dialog.RequestedTheme(Root().ActualTheme());
        dialog.Style(Application::Current().Resources().Lookup(box_value(L"DefaultContentDialogStyle")).as<Style>());
        dialog.Title(box_value(hstring(title)));
        Controls::TextBlock text;
        text.Text(hstring(body));
        text.TextWrapping(TextWrapping::Wrap);
        text.IsTextSelectionEnabled(true);
        Controls::ScrollViewer scroll;
        scroll.Content(text);
        scroll.MaxHeight(380);
        dialog.Content(scroll);
        if (!primary.empty()) dialog.PrimaryButtonText(hstring(primary));
        dialog.CloseButtonText(hstring(close));
        dialog.DefaultButton(Controls::ContentDialogButton::Close);   // (Enter never deletes by accident)
        return dialog.ShowAsync();
    }

    winrt::fire_and_forget MainWindow::Action_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RunAction("");
        co_return;
    }

    // An action: the main button ("") or an extra one. A file or an option may be chosen first,
    // then the question (if any), then the job on a worker thread.
    winrt::fire_and_forget MainWindow::RunAction(std::string key)
    {
        auto lifetime = get_strong();
        const size_t page = m_page;
        Tool* t = ToolFor(page);
        if (!t || t->mode != Tool::Mode::Results || Busy()) co_return;
        t->model->choose(key);
        if (key.empty() && !t->model->action().second) co_return;
        if (auto p = t->model->pick())
        {
            const std::wstring path = PickFile(*p);
            if (path.empty()) co_return;
            t = ToolFor(page);
            if (!t || t->mode != Tool::Mode::Results || Busy()) co_return;
            t->model->choose(key);
            t->model->picked(path);
        }
        if (auto c = t->model->choice())
        {
            int32_t picked = -1;
            try
            {
                picked = co_await AskChoice(*c);
            }
            catch (const winrt::hresult_error&)
            {
                co_return;
            }
            if (picked < 0) co_return;
            t = ToolFor(page);
            if (!t || t->mode != Tool::Mode::Results || Busy()) co_return;
            t->model->choose(key);
            t->model->chose(picked);
        }
        if (auto c = t->model->confirm())
        {
            Controls::ContentDialogResult answer = Controls::ContentDialogResult::None;
            try
            {
                answer = co_await ShowDialog(c->title, c->body, c->primary, L"Cancel");
            }
            catch (const winrt::hresult_error&)
            {
                co_return;   // (another dialog was already open)
            }
            if (answer != Controls::ContentDialogResult::Primary) co_return;
            t = ToolFor(page);
            if (!t || t->mode != Tool::Mode::Results || Busy()) co_return;
            t->model->choose(key);
        }
        auto job = t->model->job();
        t->mode = Tool::Mode::Working;
        t->cancel.reset();
        t->line.clear();
        t->frac = 0;
        m_busyPage = page;
        SetStatus(L"Working…", page);
        RenderTool();
        LaunchJob(page, std::move(job));
    }

    void MainWindow::LaunchJob(size_t page, ::orbit::app::Job job)
    {
        FILETIME ft;
        ::GetSystemTimePreciseAsFileTime(&ft);
        const double started = ::orbit::fs::filetime_to_unix(ft);
        auto progress = ProgressFor(page);
        auto weak = get_weak();
        auto dq = m_dispatcher;
        std::thread([job, progress, weak, dq, page, started]
        {
            auto result = std::make_shared<::orbit::Json>();
            std::string error;
            try
            {
                *result = job(progress);
            }
            catch (const std::exception& e)
            {
                error = *e.what() ? e.what() : "unknown error";
            }
            catch (...)
            {
                error = "unknown error";
            }
            dq.TryEnqueue([weak, page, result, error, started]
            {
                if (auto self = weak.get()) self->JobDone(page, std::move(*result), error, started);
            });
        }).detach();
    }

    void MainWindow::JobDone(size_t page, ::orbit::Json result, std::string error, double started)
    {
        Tool* t = ToolFor(page);
        if (!t) return;
        m_busyPage = SIZE_MAX;
        const bool onPage = t->mode == Tool::Mode::Running;   // (a one-click job: there's no list to go back to)
        if (!error.empty())
        {
            t->mode = onPage ? Tool::Mode::Idle : Tool::Mode::Results;
            SetStatus(L"It didn't finish: " + ::orbit::fs::wide(error), page);
            ShowDialog(L"It didn't finish", ::orbit::fs::wide(error), L"", L"Close");
        }
        else
        {
            auto done = t->model->finish(result);
            t->mode = done.back_to_planet || onPage ? Tool::Mode::Idle : Tool::Mode::Results;
            t->note = done.note;
            SetStatus(done.status, page);
            if (done.warning) ShowDialog(done.warning->title, done.warning->body, L"", L"Close");
            if (done.back_to_planet && !done.note.empty() && page == m_page)
            {
                m_listPage = SIZE_MAX;
                RenderTool();
                PlayIntro(onPage);   // (a one-click job ran with the planet in view: it stays)
                const auto h = ::orbit::last_undoable(::orbit::load_history());
                if (!h.is_null() && h.contains("t") && h["t"].is_number() && h["t"].get<double>() >= started - 1) OfferUndo(h);
                return;
            }
        }
        // What it did that can be undone: the undo bar offers the newest of it.
        const auto h = ::orbit::last_undoable(::orbit::load_history());
        if (!h.is_null() && h.contains("t") && h["t"].is_number() && h["t"].get<double>() >= started - 1) OfferUndo(h);
        if (page == m_page) m_listPage = SIZE_MAX;
        RenderTool();
    }

    // ---- undo ---------------------------------------------------------------------------------

    void MainWindow::OfferUndo(::orbit::Json const& entry)
    {
        m_undoEntry = entry;
        UndoBar().Title(hstring(::orbit::fs::wide(entry.value("title", std::string()))));
        UndoBar().Message(L"");
        UndoBar().IsOpen(true);
        m_undoTimer.Stop();
        m_undoTimer.Start();
    }

    void MainWindow::UndoBar_PointerEntered(IInspectable const&, Input::PointerRoutedEventArgs const&)
    {
        m_undoHover = true;
    }

    void MainWindow::UndoBar_PointerExited(IInspectable const&, Input::PointerRoutedEventArgs const&)
    {
        m_undoHover = false;
        if (UndoBar().IsOpen())
        {
            m_undoTimer.Stop();
            m_undoTimer.Start();   // (a fresh 7 seconds from when the pointer leaves)
        }
    }

    void MainWindow::Undo_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_undoEntry.is_null()) return;
        auto h = m_undoEntry;
        m_undoEntry = ::orbit::Json();
        m_undoTimer.Stop();
        UndoBar().IsOpen(false);
        RunUndo(std::move(h));
    }

    winrt::fire_and_forget MainWindow::Undo_Invoked(Input::KeyboardAccelerator const&, Input::KeyboardAcceleratorInvokedEventArgs const& e)
    {
        auto lifetime = get_strong();
        // (in a text box, Ctrl+Z is the box's own undo)
        if (auto focused = Input::FocusManager::GetFocusedElement(Root().XamlRoot()); focused && focused.try_as<Controls::TextBox>())
            co_return;
        e.Handled(true);
        if (Busy())
        {
            SetStatus(L"Wait until the current task finishes.");
            co_return;
        }
        const auto h = ::orbit::last_undoable(::orbit::load_history());
        try
        {
            if (h.is_null())
            {
                SetStatus(L"There's nothing to undo.");
                co_await ShowDialog(L"Nothing to undo", L"Nothing Orbit changed can be undone right now.", L"", L"Close");
                co_return;
            }
            const std::string kind = h["undo"].value("type", std::string());
            std::wstring when;
            if (h.contains("t") && h["t"].is_number())
            {
                const std::time_t secs = static_cast<std::time_t>(h["t"].get<double>());
                std::tm tm{};
                localtime_s(&tm, &secs);
                wchar_t buf[64];
                std::wcsftime(buf, 64, L"%d %B, %H:%M", &tm);
                when = buf;
            }
            const auto answer = co_await ShowDialog(L"Undo the last change?",
                L"Change: " + ::orbit::fs::wide(h.value("title", std::string())) + L"\nWhen: " + when + L"\nUndo: " +
                ::orbit::fs::wide(::orbit::undo_label(kind)), L"Undo", L"Cancel");
            if (answer == Controls::ContentDialogResult::Primary) RunUndo(h);
        }
        catch (const winrt::hresult_error&)
        {
            // (another dialog was already open)
        }
    }

    void MainWindow::RunUndo(::orbit::Json entry)
    {
        if (Busy())
        {
            SetStatus(L"Wait until the current task finishes.");
            return;
        }
        SetStatus(L"Undoing…");
        auto weak = get_weak();
        auto dq = m_dispatcher;
        std::thread([entry, weak, dq]
        {
            bool ok = false;
            std::string msg;
            try
            {
                std::tie(ok, msg) = ::orbit::undo_history_worker(entry);
            }
            catch (const std::exception& e)
            {
                msg = e.what();
            }
            dq.TryEnqueue([weak, entry, ok, msg]
            {
                if (auto self = weak.get()) self->UndoFinished(entry, ok, msg);
            });
        }).detach();
    }

    void MainWindow::UndoFinished(::orbit::Json entry, bool ok, std::string msg)
    {
        const std::string title = entry.value("title", std::string());
        if (ok)
        {
            if (entry.contains("t") && entry["t"].is_number()) ::orbit::mark_history_undone(entry["t"].get<double>());
            ::orbit::add_history("Undid: " + title, msg != "Done." ? msg : "", entry.value("kind", std::string("other")));
            SetStatus(L"Undid: " + ::orbit::fs::wide(title) + (!msg.empty() && msg != "Done." ? L" (" + ::orbit::fs::wide(msg) + L")" : L""));
            // A list that showed what came back is out of date: look again.
            for (size_t page = 0; page < kPages.size(); ++page)
            {
                Tool* t = ToolFor(page);
                if (t && t != &m_tools[0] && t->mode == Tool::Mode::Results)
                {
                    StartScanOn(page);
                    break;
                }
            }
        }
        else
        {
            SetStatus(L"Couldn't undo: " + ::orbit::fs::wide(title));
            ShowDialog(L"Couldn't undo it", L"Change: " + ::orbit::fs::wide(title) + L"\nWhy: " +
                       ::orbit::fs::wide(msg.empty() ? std::string("Unknown") : msg), L"", L"Close");
        }
    }

    // ---- Cleanup's options: Cookies to keep, Include, Exclude --------------------------------------

    std::wstring MainWindow::PickPath(bool folder)
    {
        winrt::com_ptr<IFileOpenDialog> dlg;
        if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put())))) return L"";
        FILEOPENDIALOGOPTIONS opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | (folder ? FOS_PICKFOLDERS : 0));
        dlg->SetTitle(folder ? L"Choose a folder" : L"Choose a file");
        const HWND owner = winrt::Microsoft::UI::GetWindowFromWindowId(AppWindow().Id());
        if (dlg->Show(owner) != S_OK) return L"";
        winrt::com_ptr<IShellItem> item;
        if (FAILED(dlg->GetResult(item.put()))) return L"";
        PWSTR path = nullptr;
        std::wstring out;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) out = path;
        ::CoTaskMemFree(path);
        return out;
    }

    std::wstring MainWindow::PickFile(::orbit::app::Pick const& pick)
    {
        winrt::com_ptr<IFileDialog> dlg;
        if (FAILED(::CoCreateInstance(pick.save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(dlg.put()))))
            return L"";
        FILEOPENDIALOGOPTIONS opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | (pick.save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST));
        dlg->SetTitle(pick.title.c_str());
        COMDLG_FILTERSPEC spec[] = { { pick.type_name.c_str(), pick.pattern.c_str() }, { L"All files", L"*.*" } };
        dlg->SetFileTypes(2, spec);
        const std::wstring ext = pick.pattern.size() > 2 ? pick.pattern.substr(2) : L"";
        if (!ext.empty()) dlg->SetDefaultExtension(ext.c_str());
        if (!pick.file_name.empty()) dlg->SetFileName(pick.file_name.c_str());
        const HWND owner = winrt::Microsoft::UI::GetWindowFromWindowId(AppWindow().Id());
        if (dlg->Show(owner) != S_OK) return L"";
        winrt::com_ptr<IShellItem> item;
        if (FAILED(dlg->GetResult(item.put()))) return L"";
        PWSTR path = nullptr;
        std::wstring out;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) out = path;
        ::CoTaskMemFree(path);
        return out;
    }

    // A dialog with a few options (radio buttons). Returns the one chosen, or -1.
    winrt::Windows::Foundation::IAsyncOperation<int32_t> MainWindow::AskChoice(::orbit::app::Choice c)
    {
        auto lifetime = get_strong();
        Controls::ContentDialog dialog;
        dialog.XamlRoot(Root().XamlRoot());
        dialog.RequestedTheme(Root().ActualTheme());
        dialog.Style(Application::Current().Resources().Lookup(box_value(L"DefaultContentDialogStyle")).as<Style>());
        dialog.Title(box_value(hstring(c.title)));
        Controls::StackPanel panel;
        panel.Spacing(10);
        if (!c.body.empty())
        {
            Controls::TextBlock text;
            text.Text(hstring(c.body));
            text.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(text);
        }
        Controls::RadioButtons radios;
        for (const auto& o : c.options) radios.Items().Append(box_value(hstring(o)));
        radios.SelectedIndex(c.preselected);
        panel.Children().Append(radios);
        dialog.Content(panel);
        dialog.PrimaryButtonText(hstring(c.primary));
        dialog.CloseButtonText(L"Cancel");
        dialog.DefaultButton(Controls::ContentDialogButton::Primary);
        const auto answer = co_await dialog.ShowAsync();
        co_return answer == Controls::ContentDialogResult::Primary ? radios.SelectedIndex() : -1;
    }

    winrt::fire_and_forget MainWindow::CleanOptions_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto lifetime = get_strong();
        namespace clean = ::orbit::clean;
        auto opts = std::make_shared<clean::Options>(clean::load_options());
        auto sites = std::make_shared<::orbit::Json>(::orbit::Json::array());   // (filled in the background)

        Controls::ContentDialog dialog;
        dialog.XamlRoot(Root().XamlRoot());
        dialog.RequestedTheme(Root().ActualTheme());
        dialog.Style(Application::Current().Resources().Lookup(box_value(L"DefaultContentDialogStyle")).as<Style>());
        dialog.Resources().Insert(box_value(L"ContentDialogMaxWidth"), box_value(780.0));
        dialog.Title(box_value(L"Cleaning options"));
        dialog.PrimaryButtonText(L"Save");
        dialog.CloseButtonText(L"Cancel");
        dialog.DefaultButton(Controls::ContentDialogButton::Primary);

        Controls::SelectorBar tabs;
        for (auto name : { L"Cookies to keep", L"Your folders", L"Never touch" })
        {
            Controls::SelectorBarItem it;
            it.Text(name);
            tabs.Items().Append(it);
        }
        Controls::TextBlock about;
        about.TextWrapping(TextWrapping::Wrap);
        about.Foreground(Application::Current().Resources().Lookup(box_value(L"TextFillColorSecondaryBrush")).as<Media::Brush>());
        Controls::StackPanel list;
        list.Spacing(4);
        Controls::ScrollViewer scroll;
        scroll.Content(list);
        scroll.Height(340);
        scroll.Padding(ThicknessHelper::FromLengths(0, 0, 14, 0));
        Controls::StackPanel bar;   // the add controls under the list
        bar.Orientation(Controls::Orientation::Horizontal);
        bar.Spacing(8);
        Controls::StackPanel body;
        body.Spacing(12);
        body.Width(700);
        body.Children().Append(tabs);
        body.Children().Append(about);
        body.Children().Append(scroll);
        body.Children().Append(bar);
        dialog.Content(body);

        auto row = [](std::wstring const& title, std::wstring const& sub, UIElement const& right)
        {
            Controls::Grid g;
            g.ColumnSpacing(12);
            g.Padding(ThicknessHelper::FromLengths(4, 6, 4, 6));
            Controls::ColumnDefinition c1, c2;
            c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            c2.Width(GridLengthHelper::Auto());
            g.ColumnDefinitions().Append(c1);
            g.ColumnDefinitions().Append(c2);
            Controls::StackPanel text;
            Controls::TextBlock t;
            t.Text(hstring(title));
            t.TextTrimming(TextTrimming::CharacterEllipsis);
            text.Children().Append(t);
            if (!sub.empty())
            {
                Controls::TextBlock s;
                s.Text(hstring(sub));
                s.Opacity(0.7);
                s.FontSize(12);
                s.TextTrimming(TextTrimming::CharacterEllipsis);
                text.Children().Append(s);
            }
            g.Children().Append(text);
            Controls::Grid::SetColumn(right.as<FrameworkElement>(), 1);
            g.Children().Append(right);
            return g;
        };

        auto render = std::make_shared<std::function<void()>>();
        *render = [this, opts, sites, tabs, about, list, bar, row, render]
        {
            list.Children().Clear();
            bar.Children().Clear();
            int tab = 0;
            for (uint32_t i = 0; i < tabs.Items().Size(); ++i)
                if (tabs.Items().GetAt(i) == tabs.SelectedItem()) tab = static_cast<int>(i);
            auto remove_button = [&](std::function<void()> on_remove)
            {
                Controls::Button b;
                b.Content(box_value(L"Remove"));
                b.Click([on_remove, render](auto&&, auto&&) { on_remove(); (*render)(); });
                return b;
            };
            if (tab == 0)
            {
                about.Text(L"Ticked sites keep their cookies (you stay signed in) when Cleanup cleans cookies in any browser. "
                           L"Subdomains are kept too. Sites come from your browsers' cookies; close a browser to see its sites.");
                std::set<std::string> shown;
                auto add_site = [&](std::string const& site, std::wstring const& sub)
                {
                    shown.insert(site);
                    Controls::CheckBox keep;
                    keep.MinWidth(0);
                    keep.IsChecked(std::find(opts->keep_cookies.begin(), opts->keep_cookies.end(), site) != opts->keep_cookies.end());
                    keep.Click([opts, site](IInspectable const& s, auto&&)
                    {
                        auto& k = opts->keep_cookies;
                        k.erase(std::remove(k.begin(), k.end(), site), k.end());
                        if (s.as<Controls::CheckBox>().IsChecked().Value()) k.push_back(site);
                    });
                    Controls::ToolTipService::SetToolTip(keep, box_value(L"Keep this site's cookies"));
                    list.Children().Append(row(::orbit::fs::wide(site), sub, keep));
                };
                for (const auto& k : opts->keep_cookies) add_site(k, L"Kept");
                for (const auto& s : *sites)
                {
                    const std::string site = s["site"].get<std::string>();
                    if (shown.count(site)) continue;
                    std::wstring browsers;
                    for (const auto& b : s["browsers"]) browsers += (browsers.empty() ? L"" : L", ") + ::orbit::fs::wide(b.get<std::string>());
                    add_site(site, ::orbit::fs::wide(::orbit::plural(s["cookies"].get<std::int64_t>(), "cookie")) + L" · " + browsers);
                }
                if (sites->empty() && opts->keep_cookies.empty())
                {
                    Controls::TextBlock none;
                    none.Text(L"Reading your browsers' cookies…");
                    none.Opacity(0.7);
                    list.Children().Append(none);
                }
                Controls::TextBox box;
                box.PlaceholderText(L"Add a site, e.g. example.com");
                box.Width(300);
                Controls::Button add;
                add.Content(box_value(L"Keep it"));
                add.Click([opts, box, render](auto&&, auto&&)
                {
                    std::string site = ::orbit::fs::utf8(::orbit::fs::py_lower(std::wstring(box.Text())));
                    site.erase(std::remove_if(site.begin(), site.end(), [](unsigned char c) { return !(std::isalnum(c) || c == '.' || c == '-'); }), site.end());
                    while (!site.empty() && site.front() == '.') site.erase(site.begin());
                    if (site.empty()) return;
                    if (std::find(opts->keep_cookies.begin(), opts->keep_cookies.end(), site) == opts->keep_cookies.end()) opts->keep_cookies.push_back(site);
                    (*render)();
                });
                bar.Children().Append(box);
                bar.Children().Append(add);
            }
            else if (tab == 1)
            {
                about.Text(L"Your own folders for Cleanup to clean: the files in them that match the pattern (and in their subfolders, "
                           L"if you choose) are deleted for good when that folder is ticked.");
                for (size_t i = 0; i < opts->include.size(); ++i)
                {
                    const auto in = opts->include[i];
                    list.Children().Append(row(in.path, L"Files matching " + in.pattern + (in.subfolders ? L", subfolders too" : L", this folder only"),
                                               remove_button([opts, i] { opts->include.erase(opts->include.begin() + static_cast<std::ptrdiff_t>(i)); })));
                }
                if (opts->include.empty())
                {
                    Controls::TextBlock none;
                    none.Text(L"No folders yet.");
                    none.Opacity(0.7);
                    list.Children().Append(none);
                }
                Controls::TextBox pattern;
                pattern.Header(box_value(L"Files to clean"));
                pattern.Text(L"*.*");
                pattern.Width(160);
                Controls::CheckBox subs;
                subs.Content(box_value(L"Subfolders too"));
                subs.IsChecked(true);
                subs.VerticalAlignment(VerticalAlignment::Bottom);
                Controls::Button add;
                add.Content(box_value(L"Add a folder…"));
                add.VerticalAlignment(VerticalAlignment::Bottom);
                add.Click([this, opts, pattern, subs, render](auto&&, auto&&)
                {
                    const std::wstring path = PickPath(true);
                    if (path.empty()) return;
                    ::orbit::clean::Include in;
                    in.path = path;
                    in.pattern = pattern.Text().empty() ? L"*" : std::wstring(pattern.Text());
                    in.subfolders = subs.IsChecked() && subs.IsChecked().Value();
                    opts->include.push_back(in);
                    (*render)();
                });
                bar.Children().Append(pattern);
                bar.Children().Append(subs);
                bar.Children().Append(add);
            }
            else
            {
                about.Text(L"Folders and files Cleanup never touches, in any category (caches, temp files, your own folders).");
                for (size_t i = 0; i < opts->exclude.size(); ++i)
                    list.Children().Append(row(opts->exclude[i], L"",
                                               remove_button([opts, i] { opts->exclude.erase(opts->exclude.begin() + static_cast<std::ptrdiff_t>(i)); })));
                if (opts->exclude.empty())
                {
                    Controls::TextBlock none;
                    none.Text(L"Nothing yet.");
                    none.Opacity(0.7);
                    list.Children().Append(none);
                }
                for (const bool folder : { true, false })
                {
                    Controls::Button add;
                    add.Content(box_value(folder ? L"Add a folder…" : L"Add a file…"));
                    add.Click([this, opts, folder, render](auto&&, auto&&)
                    {
                        const std::wstring path = PickPath(folder);
                        if (path.empty()) return;
                        opts->exclude.push_back(path);
                        (*render)();
                    });
                    bar.Children().Append(add);
                }
            }
        };
        tabs.SelectionChanged([render](auto&&, auto&&) { (*render)(); });
        tabs.SelectedItem(tabs.Items().GetAt(0));
        (*render)();

        // the browsers' cookie sites, read in the background
        auto weak = get_weak();
        auto dq = m_dispatcher;
        std::thread([sites, render, weak, dq]
        {
            auto found = std::make_shared<::orbit::Json>(::orbit::Json::array());
            try
            {
                *found = ::orbit::clean::cookie_sites();
            }
            catch (...)
            {
            }
            dq.TryEnqueue([sites, render, weak, found]
            {
                if (!weak.get()) return;
                *sites = *found;
                (*render)();
            });
        }).detach();

        Controls::ContentDialogResult answer = Controls::ContentDialogResult::None;
        try
        {
            answer = co_await dialog.ShowAsync();
        }
        catch (const winrt::hresult_error&)
        {
            co_return;
        }
        if (answer != Controls::ContentDialogResult::Primary) co_return;
        if (::orbit::clean::save_options(*opts))
        {
            SetStatus(L"Cleaning options saved. They apply from the next scan.");
            Tool* t = ToolFor(m_page);
            if (t == &m_tools[0] && t->mode == Tool::Mode::Results) StartScan();   // (so the list reflects them now)
        }
        else
        {
            SetStatus(L"The cleaning options couldn't be saved.");
        }
    }
}
