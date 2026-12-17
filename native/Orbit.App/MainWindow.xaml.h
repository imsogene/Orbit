#pragma once

#include "MainWindow.g.h"

#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>

#include <functional>
#include <array>
#include <map>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>

#include "AppMessageWindow.h"
#include "PlanetHost.h"
#include "StatusPage.h"
#include "OrbitView.h"
#include "ToolPages.h"
#include "orbit/insights.h"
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

        // The Clean tools
        void Start_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void Stop_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void Rescan_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CloseResults_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        winrt::fire_and_forget Action_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void FilterBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void ResultsList_ItemClick(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::Controls::ItemClickEventArgs const& e);
        void ResultsList_ContainerContentChanging(winrt::Microsoft::UI::Xaml::Controls::ListViewBase const& sender,
                                                  winrt::Microsoft::UI::Xaml::Controls::ContainerContentChangingEventArgs const& e);
        void Rescan_Invoked(winrt::Microsoft::UI::Xaml::Input::KeyboardAccelerator const& sender,
                            winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& e);
        winrt::fire_and_forget CleanOptions_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // Undo
        winrt::fire_and_forget Undo_Invoked(winrt::Microsoft::UI::Xaml::Input::KeyboardAccelerator const& sender,
                                            winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& e);
        void Undo_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void UndoBar_PointerEntered(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void UndoBar_PointerExited(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);

        // Navigation (also used by search and the test hooks)
        void ShowSection(int section);   // -1: Settings
        void ShowPage(size_t page);
        void ShowSettings();
        void SetAppearance(std::wstring const& name);   // "system", "dark" or "light"
        void OpenAbout();
        void CloseAbout();
        void OpenFromTray();

        // The tools (also used by the test hooks)
        void StartScan();
        void StartScanOn(size_t page);
        void StopScan();
        void CloseResults();

    private:
        struct Tool
        {
            enum class Mode { Idle, Scanning, Results, Working };
            std::unique_ptr<::orbit::app::ToolModel> model;
            Mode mode = Mode::Idle;
            std::shared_ptr<std::atomic<bool>> cancel;
            std::wstring line;          // what the scan or action is doing
            double frac = -1;           // how far (< 0: unknown)
            std::wstring note;          // on the planet screen afterwards ("Freed 2.8 GB")
        };

        Tool* ToolFor(size_t page);
        void BuildTools();
        void RenderTool();
        void RefreshList(bool reset);
        void FillRow(winrt::Microsoft::UI::Xaml::Controls::Grid const& root, ::orbit::app::ToolRow const& row);
        void HookRow(winrt::Microsoft::UI::Xaml::Controls::Grid const& root);
        void RowChanged();
        std::int64_t KeyOf(winrt::Windows::Foundation::IInspectable const& element);
        void ScanDone(size_t page, ::orbit::Json result, std::string error);
        void JobDone(size_t page, ::orbit::Json result, std::string error, double started);
        ::orbit::app::Progress ProgressFor(size_t page);
        bool Busy() const { return m_busyPage != SIZE_MAX; }
        void SetStatus(std::wstring const& text);
        winrt::Windows::Foundation::IAsyncOperation<winrt::Microsoft::UI::Xaml::Controls::ContentDialogResult>
        ShowDialog(std::wstring const& title, std::wstring const& body, std::wstring const& primary, std::wstring const& close);
        std::wstring PickPath(bool folder);
        std::wstring PickFile(::orbit::app::Pick const& pick);
        winrt::fire_and_forget RunAction(std::string key);
        winrt::Windows::Foundation::IAsyncOperation<int32_t> AskChoice(::orbit::app::Choice c);
        winrt::Microsoft::UI::Xaml::Media::ImageSource IconFor(std::int64_t key);
        void OfferUndo(::orbit::Json const& entry);
        void RunUndo(::orbit::Json entry);
        void UndoFinished(::orbit::Json entry, bool ok, std::string msg);

        std::array<Tool, 16> m_tools;          // Cleanup, Purge, Installers, Uninstaller, Updates, Startup, Move, Drivers,
                                               // Analyze, Registry, Maintenance, Shutdown, Crashes, Boot, Privacy, Health
        std::unique_ptr<::orbit::insights::PrivacyWatch> m_privacyWatch;   // the live privacy alert, while on
        void SetPrivacyAlert(bool on);
        void RecordResults(::orbit::app::ToolModel const& model, bool failed);
        std::unique_ptr<::orbit::app::StatusPage> m_status;   // the Status page (its sampler runs all the time)
        bool OnStatusPage() const;      // the Status page's cards are open (after View)
        bool m_statusOpen = false;      // View was pressed (back to the sun page when Status is left)
        // The Orbit view (the landing page): the black hole and the sections' planets
        static constexpr int kOrbitSection = -2;
        std::unique_ptr<::orbit::app::OrbitView> m_orbit;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_healthTimer{ nullptr };
        bool m_healthBusy = false;
        void BuildOrbit();
        void ShowOrbit();
        void HideOrbit();
        void RefreshHealth();
        void QuietCrashCheck();
        void BuildAlertSettings();
        // Phase 10 (SettingsExtras.cpp): the background jobs' settings, Orbit's own updates, the
        // quiet daily update check, What's new, the Autopilot report, and taking over old tasks.
        void BuildBackgroundSettings();
        std::function<void()> m_refreshBackground;
        winrt::Microsoft::UI::Xaml::Controls::ComboBox m_checkBox{ nullptr }, m_autopilotBox{ nullptr };
        void BuildUpdateCard();
        void UpdateCardState();
        winrt::fire_and_forget UpdateButton_Click();
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_updSub{ nullptr }, m_updNotes{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ProgressBar m_updBar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button m_updButton{ nullptr };
        std::string m_updState = "idle";      // idle, checking, current, available, downloading, ready, error, none
        std::string m_updVersion, m_updError;
        std::vector<std::string> m_updNotesLines;
        std::wstring m_updZip;
        double m_updFrac = 0;
        std::shared_ptr<std::atomic<bool>> m_updCancel;
        std::shared_ptr<void> m_updRelease;   // (an orbit::update::Release)
        void CheckForUpdate(bool quiet);
        void SetUpdateBadge(bool on);
        winrt::fire_and_forget StartupNotes();
        void TakeOverTasks();
        std::function<void()> m_refreshAlerts;   // the alert rows show the saved settings
        void BuildStatus();
        winrt::fire_and_forget Confirm(std::wstring title, std::wstring body, std::wstring yes, std::function<void()> onYes);
        double m_healthAt = 0;                 // when the Orbit view's section health was last read
        std::map<std::int64_t, winrt::Microsoft::UI::Xaml::Media::ImageSource> m_iconCache;   // the list's icons
        size_t m_iconPage = SIZE_MAX;
        size_t m_busyPage = SIZE_MAX;          // the page whose scan or action is running
        bool m_toolsBuilt = false;
        std::vector<::orbit::app::ToolRow> m_rows;
        std::unordered_map<std::int64_t, size_t> m_rowIndex;
        winrt::Windows::Foundation::Collections::IObservableVector<winrt::Windows::Foundation::IInspectable> m_listItems{ nullptr };
        size_t m_listPage = SIZE_MAX;          // the page the list shows
        winrt::Microsoft::UI::Dispatching::DispatcherQueue m_dispatcher{ nullptr };
        ::orbit::Json m_undoEntry;             // what the undo bar offers
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_undoTimer{ nullptr };
        bool m_undoHover = false;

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
