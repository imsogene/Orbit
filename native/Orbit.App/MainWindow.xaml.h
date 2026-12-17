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
#include "Welcome.h"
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
        void AnimationsBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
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
        void OptionsLink_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void Stop_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void Rescan_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CloseResults_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        winrt::fire_and_forget Action_Click(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void FilterBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void ResultsList_ItemClick(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::Controls::ItemClickEventArgs const& e);
        void ViewBar_SelectionChanged(winrt::Microsoft::UI::Xaml::Controls::SelectorBar const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::SelectorBarSelectionChangedEventArgs const& e);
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
            enum class Mode { Idle, Scanning, Results, Working, Running };   // Running: a one-click job on the planet page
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
        void RunOnPage(size_t page);                                    // a one-click tool's job (Optimize)
        void LaunchJob(size_t page, ::orbit::app::Job job);            // on a worker thread, then JobDone
        ::orbit::app::Progress ProgressFor(size_t page);
        bool Busy() const { return m_busyPage != SIZE_MAX; }
        // The status line (bottom right) belongs to the view it was set on, or to the given tool page:
        // it shows only there, and comes back on returning (a finished scan's "Found 14 updates" doesn't
        // follow to every other page).
        void SetStatus(std::wstring const& text, size_t page = SIZE_MAX);
        void ShowStatus();
        int64_t StatusView() const { return m_section < 0 ? m_section : static_cast<int64_t>(m_page); }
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
        std::wstring m_tileSig, m_viewSig;     // what the tiles and the tabs show now (rebuilt when it changes)
        std::vector<std::string> m_viewKeys;   // the tabs' keys, in order
        bool m_settingView = false;            // (selecting a tab from code)
        void RenderTilesAndViews(::orbit::app::ToolModel& model, bool working);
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
        // After a clean (or anything that goes back to the planet with a note): the poem comes back
        // word by word, then the page and the planet fade in, and the note ("Freed 1.4 GB") rises in,
        // counts up to its number and catches the light once.
        void PlayIntro(bool keepPlanet = false);   // keepPlanet: the planet is already in place (after the welcome film)
        void IntroTick();
        void EndIntro();
        bool m_introKeepPlanet = false;
        // The welcome film ("First Light", Welcome.h): once on a new PC, or again from About. It
        // lands on Clean > Cleanup.
        void StartWelcome();
        std::unique_ptr<::orbit::app::WelcomeFilm> m_welcome;
        bool m_welcomeHides = false;           // the page's planet rests under the film
        ::orbit::render::Placement m_placement;   // where the page's planet is now
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_testTimer{ nullptr };   // (Debug test hooks)
        winrt::event_token m_introToken{};
        bool m_introOn = false;
        size_t m_introPage = SIZE_MAX;
        std::chrono::steady_clock::time_point m_introStart{};
        std::vector<winrt::Microsoft::UI::Xaml::Media::SolidColorBrush> m_introWords;
        winrt::Windows::UI::Color m_introColor{};
        bool m_introRest = false;
        double m_noteAt = -1;                  // when the note's own animation began (s into the intro)
        std::wstring m_noteText;
        winrt::Microsoft::UI::Xaml::Media::Brush m_noteBrush{ nullptr };
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush m_noteShine{ nullptr };
        void SaveSettings();
        std::vector<SearchEntry> SearchEntries();
        void ShowMatches(std::wstring const& query);
        void OnMinimised();

        std::unique_ptr<::orbit::app::PlanetHost> m_planets;
        std::unique_ptr<::orbit::app::AppMessageWindow> m_messages;
        ::orbit::Json m_settings;
        int m_section = 0;                 // -1: Settings
        size_t m_page = 0;                 // index into kPages
        std::wstring m_statusText;         // the status line, and the view it belongs to (see SetStatus)
        int64_t m_statusView = 0;
        std::wstring m_statusNote;         // shown everywhere when no view has a message (no 3D planets)
        std::vector<size_t> m_lastPage;    // each section's last page
        bool m_updating = false;           // (setting controls from code: ignore their events)
        bool m_windowVisible = true;
        bool m_awake = false;
        std::vector<SearchEntry> m_matches;
        winrt::Microsoft::UI::Xaml::Media::Animation::Storyboard m_fade{ nullptr };

        // The Shutdown page's Moon stage (ShutdownStage.cpp): armed, the Moon moves to the middle
        // and grows, the tab bars and the sidebar fade away (back while the pointer is over them),
        // and the countdown and Disarm sit under it. Left alone, it dims and a poem fades in.
        void UpdateStage();                       // after the page or the tool changes
        void StageTick();
        void StageDisarm();
        void BuildStage();
        bool StageWanted();                 // on the Shutdown page at rest, and armed
        ::orbit::render::Placement StagePlacement(::orbit::render::Placement rest, double w, double h) const;
        winrt::Microsoft::UI::Xaml::Controls::Grid m_stage{ nullptr }, m_stagePoemBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel m_stageBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_stageLabel{ nullptr }, m_stageCount{ nullptr }, m_stagePoem{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button m_stageDisarm{ nullptr };
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_stageTimer{ nullptr };
        double m_stageE = 0, m_stageFrom = 0, m_stageWant = -1, m_stageT = 0;   // e: 0 at rest, 1 on stage
        double m_stageDim = 0, m_stageDimFrom = 0, m_stageLast = 0, m_stageDimShown = 0;
        double m_stageInput = 0, m_stageArmedT = -1e9, m_stageReach = 0;
        bool m_stageWasArmed = false, m_stageOverBars = false;
        std::string m_stagePoemFor;
    };
}

namespace winrt::Orbit::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
