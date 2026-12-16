#pragma once

#include "MainWindow.g.h"

#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "AppMessageWindow.h"
#include "PlanetHost.h"
#include "orbit/json.h"

namespace winrt::Orbit::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();
        void InitializeComponent();

        hstring VersionText();

        // XAML events
        void Nav_SelectionChanged(winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender,
                                  winrt::Microsoft::UI::Xaml::Controls::NavigationViewSelectionChangedEventArgs const& e);
        void SubTabs_SelectionChanged(winrt::Microsoft::UI::Xaml::Controls::SelectorBar const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::SelectorBarSelectionChangedEventArgs const& e);
        void ContentRoot_SizeChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::SizeChangedEventArgs const& e);
        void Search_Invoked(winrt::Microsoft::UI::Xaml::Input::KeyboardAccelerator const& sender,
                            winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& e);
        void Escape_Invoked(winrt::Microsoft::UI::Xaml::Input::KeyboardAccelerator const& sender,
                            winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& e);
        void SearchBox_TextChanged(winrt::Microsoft::UI::Xaml::Controls::AutoSuggestBox const& sender,
                                   winrt::Microsoft::UI::Xaml::Controls::AutoSuggestBoxTextChangedEventArgs const& e);
        void SearchBox_QuerySubmitted(winrt::Microsoft::UI::Xaml::Controls::AutoSuggestBox const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::AutoSuggestBoxQuerySubmittedEventArgs const& e);
        void SearchBox_GotFocus(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AppearanceBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void TraySwitch_Toggled(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AwakeSwitch_Toggled(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void About_Click(winrt::Windows::Foundation::IInspectable const& sender,
                         winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AboutClose_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void AboutOverlay_Tapped(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const& e);
        void AboutCard_Tapped(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const& e);

        // Navigation (also used by search and the test hooks)
        void ShowSection(int section);   // -1: Settings
        void ShowPage(size_t page);
        void ShowSettings();
        void SetAppearance(std::wstring const& name);   // "system", "dark" or "light"
        void OpenAbout();
        void CloseAbout();
        void OpenFromTray();

    private:
        struct SearchEntry
        {
            std::wstring label, sub, words;
            std::function<void()> run;
        };

        void PlaceWindow();
        void StartPlanets();
        void BuildNavigation();
        void BuildAbout();
        void ApplyTheme();
        void ApplyTint();
        void UpdateTitleBarColours();
        void UpdatePlacement();
        void UpdatePlanetVisibility();
        void FadeInPlanet();
        void SaveSettings();
        std::vector<SearchEntry> SearchEntries();
        void ShowMatches(std::wstring const& query);
        void OnMinimised();

        std::unique_ptr<::orbit::app::PlanetHost> m_planets;
        std::unique_ptr<::orbit::app::AppMessageWindow> m_messages;
        ::orbit::Json m_settings;
        int m_section = 0;                 // -1: Settings
        size_t m_page = 0;                 // index into kPages
        std::vector<size_t> m_lastPage;    // each section's last page
        bool m_updating = false;           // (setting controls from code: ignore their events)
        bool m_windowVisible = true;
        bool m_awake = false;
        std::vector<SearchEntry> m_matches;
        winrt::Microsoft::UI::Xaml::Media::Animation::Storyboard m_fade{ nullptr };
    };
}

namespace winrt::Orbit::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
