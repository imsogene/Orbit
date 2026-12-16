#include "pch.h"
#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <sstream>
#include <string>

#include "ShellData.h"
#include "orbit/app_info.h"
#include "orbit/render/planets.h"
#include "orbit/settings.h"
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
        try
        {
            return winrt::Windows::UI::ViewManagement::UISettings().AnimationsEnabled();
        }
        catch (...)
        {
            return true;
        }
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
        BuildNavigation();
        BuildAbout();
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
        for (size_t i = 0; i < kSections.size(); ++i)
        {
            Controls::NavigationViewItem item;
            item.Content(box_value(hstring(kSections[i].name)));
            item.Tag(box_value(static_cast<int32_t>(i)));
            Controls::FontIcon icon;
            icon.Glyph(hstring(kSections[i].glyph));
            item.Icon(icon);
            Controls::ToolTipService::SetToolTip(item, box_value(hstring(kSections[i].summary)));
            Nav().MenuItems().Append(item);
        }
        if (auto settings = Nav().SettingsItem().try_as<Controls::NavigationViewItem>())
        {
            Controls::ToolTipService::SetToolTip(settings, box_value(L"Appearance, the notification area and About"));
        }
        m_updating = false;
        Nav().SelectedItem(Nav().MenuItems().GetAt(0));   // (shows Clean)
    }

    void MainWindow::BuildAbout()
    {
        std::wstring title = std::wstring(::orbit::kAppName) + L" " + std::wstring(::orbit::kAppVersion);
        AboutTitle().Text(title);
        AboutTagline().Text(hstring(::orbit::app::kAboutTagline));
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
            StatusLabel().Text(L"3D planets unavailable: " + winrt::to_hstring(e.what()));
            return;
        }
        StatusLabel().Text(m_planets->software() ? L"Software rendering (no usable graphics card)" : L"");
        m_planets->set_planet(std::wstring(kPages[m_page].planet));
        ApplyTint();
        UpdatePlacement();
        UpdatePlanetVisibility();
        FadeInPlanet();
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
            ShowSection(unbox_value<int32_t>(item.Tag()));
        }
    }

    void MainWindow::ShowSection(int section)
    {
        if (section < 0)
        {
            ShowSettings();
            return;
        }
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
        if (auto item = Nav().MenuItems().GetAt(static_cast<uint32_t>(section)); Nav().SelectedItem() != item)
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
        UpdatePlacement();
        UpdatePlanetVisibility();
    }

    void MainWindow::ShowSettings()
    {
        m_section = -1;
        SectionView().Visibility(Visibility::Collapsed);
        SettingsView().Visibility(Visibility::Visible);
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
        TraySwitch().IsOn(m_messages && m_messages->tray_shown());
        AwakeSwitch().IsOn(m_awake);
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

    void MainWindow::SaveSettings()
    {
        ::orbit::save_settings(m_settings);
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
        // How far the planet reaches either side of its centre, in planet radii as placed: a ringed
        // planet is drawn at 0.6 and its rings reach 2.27 of that (see Placement).
        const auto* spec = ::orbit::render::find_planet(kPages[m_page].planet);
        const double reach = spec && spec->ringed ? 0.6 * ::orbit::render::kRingOuter : 1.0;
        const double textRight = 36 + 460 + 40;                // the page text's column and a gap
        if (w >= 900)
        {
            // As big as 0.30 of the smaller side, but never over the text: shrunk to fit between the
            // text and the right edge when the window is too narrow for that.
            p.radius = 0.30f;
            double r = p.radius * (std::min)(w, h) * reach;    // how far it reaches either side, in pixels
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
            p.center_y = 0.34f;
            PageText().VerticalAlignment(VerticalAlignment::Bottom);
            PageText().HorizontalAlignment(HorizontalAlignment::Center);
        }
        if (m_planets) m_planets->set_placement(p);
    }

    void MainWindow::UpdatePlanetVisibility()
    {
        const bool show = m_windowVisible && m_section >= 0;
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
    void MainWindow::FadeInPlanet()
    {
        if (m_fade)
        {
            m_fade.Stop();
            m_fade = nullptr;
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
        if (AboutOverlay().Visibility() == Visibility::Visible)
        {
            CloseAbout();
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
}
