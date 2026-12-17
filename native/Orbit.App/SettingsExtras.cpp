// Phase 10's parts of the window (native/RELEASE_PLAN.md): Settings > Background (the automatic
// check and Autopilot), Settings > Orbit updates, the quiet daily update check with its dot on
// Settings, What's new after an update, the Autopilot report, and pointing the Python app's tasks
// at this Orbit.
#include "pch.h"
#include "MainWindow.xaml.h"

#include <chrono>
#include <ctime>
#include <format>
#include <thread>

#include "orbit/app_info.h"
#include "orbit/background.h"
#include "orbit/fs.h"
#include "orbit/history.h"
#include "orbit/settings.h"
#include "orbit/update.h"
#include "orbit/winutil.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace bg = ::orbit::background;
namespace up = ::orbit::update;

namespace winrt::Orbit::implementation
{
    namespace
    {
        constexpr wchar_t kNs[] = L"xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'";

        double NowS() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
        std::string AppVersion() { return ::orbit::fs::utf8(std::wstring(::orbit::kAppVersion)); }

        // A Settings card: title and one line on the left, a control on the right.
        Controls::Border Card(std::wstring const& title, std::wstring const& sub, FrameworkElement const& control)
        {
            auto card = Markup::XamlReader::Load(hstring(std::format(LR"(<Border {} Style='{{StaticResource SettingsCard}}'>
  <Grid ColumnSpacing='16'>
    <Grid.ColumnDefinitions><ColumnDefinition/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
    <StackPanel VerticalAlignment='Center' Spacing='2'>
      <TextBlock Text='{}' Style='{{StaticResource BodyStrongTextBlockStyle}}'/>
      <TextBlock Text='{}' TextWrapping='Wrap' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}' Style='{{StaticResource CaptionTextBlockStyle}}'/>
    </StackPanel>
  </Grid>
</Border>)", kNs, title, sub))).as<Controls::Border>();
            Controls::Grid::SetColumn(control, 1);
            control.VerticalAlignment(VerticalAlignment::Center);
            card.Child().as<Controls::Grid>().Children().Append(control);
            return card;
        }

        FrameworkElement Heading(std::wstring const& text)
        {
            return Markup::XamlReader::Load(hstring(std::format(
                       L"<TextBlock {} Text='{}' Style='{{StaticResource BodyStrongTextBlockStyle}}' Margin='2,14,0,2'/>", kNs, text)))
                .as<FrameworkElement>();
        }

        std::wstring Lower(std::wstring s)
        {
            if (!s.empty()) s[0] = static_cast<wchar_t>(std::towlower(s[0]));
            return s;
        }
    }

    // ---- Settings > Background ----------------------------------------------------------------

    void MainWindow::BuildBackgroundSettings()
    {
        auto panel = SettingsView().Content().try_as<Controls::StackPanel>();
        if (!panel) return;
        auto combo = [&](bg::Job job) {
            Controls::ComboBox box;
            box.MinWidth(250);
            box.Items().Append(box_value(L"Off"));
            for (const auto& p : bg::plans(job)) box.Items().Append(box_value(hstring(p.label)));
            box.SelectedIndex(0);
            box.SelectionChanged([this, job, box](auto&&, auto&&)
            {
                if (m_updating || box.SelectedIndex() < 0) return;
                const int i = box.SelectedIndex();
                const std::string plan = i == 0 ? std::string() : bg::plans(job)[static_cast<size_t>(i - 1)].key;
                const std::wstring label = i == 0 ? L"" : bg::plans(job)[static_cast<size_t>(i - 1)].label;
                auto lifetime = get_strong();
                std::thread([this, lifetime, job, plan, label]
                {
                    const auto [ok, why] = bg::set_schedule(job, plan);
                    m_dispatcher.TryEnqueue([this, lifetime, job, plan, label, ok, why]
                    {
                        const bool check = job == bg::Job::Check;
                        if (!ok)
                        {
                            SetStatus(L"Windows Task Scheduler didn't accept it: " + ::orbit::fs::wide(why));
                            if (m_refreshBackground) m_refreshBackground();   // (back to what's really set)
                            return;
                        }
                        m_settings[check ? "check_plan" : "autopilot"] = plan.empty() ? ::orbit::Json(nullptr) : ::orbit::Json(plan);
                        if (plan.empty()) m_settings.erase(check ? "check_plan" : "autopilot");
                        SaveSettings();
                        const std::string what = check ? "Automatic check: " : "Autopilot: ";
                        ::orbit::add_history(what + (plan.empty() ? std::string("turned off") : ::orbit::fs::utf8(Lower(label))), "Settings", "other");
                        SetStatus(plan.empty() ? (check ? L"Automatic check turned off." : L"Autopilot is off.")
                                  : check     ? L"Check everything will run " + Lower(label) + L", even when Orbit is closed."
                                              : L"Autopilot will run " + Lower(label) + L".");
                    });
                }).detach();
            });
            return box;
        };
        m_checkBox = combo(bg::Job::Check);
        m_autopilotBox = combo(bg::Job::Autopilot);
        Controls::ToggleSwitch apUpdates;
        apUpdates.OnContent(box_value(L""));
        apUpdates.OffContent(box_value(L""));
        apUpdates.MinWidth(0);
        apUpdates.Toggled([this, apUpdates](auto&&, auto&&)
        {
            if (m_updating) return;
            m_settings["autopilot_updates"] = apUpdates.IsOn();
            SaveSettings();
        });
        uint32_t at = 4;   // after Keep screen on
        panel.Children().InsertAt(at++, Heading(L"Background"));
        panel.Children().InsertAt(at++, Card(L"Automatic check", L"Checks drivers, apps, startup and clutter on a schedule, even when Orbit is closed, and says what it found",
                                             m_checkBox));
        panel.Children().InsertAt(at++, Card(L"Autopilot", L"While the PC is idle: clears temp files, error reports and browser caches, and checks for app updates. A report waits for you",
                                             m_autopilotBox));
        panel.Children().InsertAt(at++, Card(L"Install app updates in Autopilot", L"Otherwise Autopilot only lists the updates it finds", apUpdates));
        m_refreshBackground = [this, apUpdates]
        {
            m_updating = true;
            apUpdates.IsOn(m_settings.value("autopilot_updates", false));
            m_updating = false;
            auto lifetime = get_strong();
            std::thread([this, lifetime]
            {
                ::orbit::win::com_thread();
                const std::string check = bg::schedule(bg::Job::Check), ap = bg::schedule(bg::Job::Autopilot);
                m_dispatcher.TryEnqueue([this, lifetime, check, ap]
                {
                    auto pick = [this](Controls::ComboBox const& box, bg::Job job, std::string const& plan)
                    {
                        int i = 0;
                        const auto& plans = bg::plans(job);
                        for (size_t k = 0; k < plans.size(); ++k)
                            if (plans[k].key == plan) i = static_cast<int>(k) + 1;
                        m_updating = true;
                        box.SelectedIndex(i);
                        m_updating = false;
                    };
                    pick(m_checkBox, bg::Job::Check, check);
                    pick(m_autopilotBox, bg::Job::Autopilot, ap);
                });
            }).detach();
        };
    }

    // ---- Settings > Orbit updates -------------------------------------------------------------

    void MainWindow::BuildUpdateCard()
    {
        auto panel = SettingsView().Content().try_as<Controls::StackPanel>();
        if (!panel) return;
        auto card = Markup::XamlReader::Load(hstring(std::format(LR"(<Border {} Style='{{StaticResource SettingsCard}}'>
  <Grid ColumnSpacing='16' RowSpacing='8'>
    <Grid.ColumnDefinitions><ColumnDefinition/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
    <Grid.RowDefinitions><RowDefinition Height='Auto'/><RowDefinition Height='Auto'/></Grid.RowDefinitions>
    <StackPanel VerticalAlignment='Center' Spacing='2'>
      <TextBlock Text='Orbit updates' Style='{{StaticResource BodyStrongTextBlockStyle}}'/>
      <TextBlock x:Name='Sub' TextWrapping='Wrap' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}' Style='{{StaticResource CaptionTextBlockStyle}}'
          xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'/>
    </StackPanel>
    <Button x:Name='Go' Grid.Column='1' MinWidth='150' VerticalAlignment='Center' xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'/>
    <StackPanel Grid.Row='1' Grid.ColumnSpan='2' Spacing='6'>
      <ProgressBar x:Name='Bar' Maximum='1' Visibility='Collapsed' xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'/>
      <TextBlock x:Name='Notes' TextWrapping='Wrap' Visibility='Collapsed' Style='{{StaticResource CaptionTextBlockStyle}}'
          xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'/>
    </StackPanel>
  </Grid>
</Border>)", kNs))).as<Controls::Border>();
        m_updSub = card.FindName(L"Sub").as<Controls::TextBlock>();
        m_updNotes = card.FindName(L"Notes").as<Controls::TextBlock>();
        m_updBar = card.FindName(L"Bar").as<Controls::ProgressBar>();
        m_updButton = card.FindName(L"Go").as<Controls::Button>();
        m_updButton.Click([this](auto&&, auto&&) { UpdateButton_Click(); });
        // before About
        uint32_t about = 0;
        panel.Children().IndexOf(VersionLabel(), about);
        panel.Children().InsertAt(about > 0 ? about - 1 : panel.Children().Size(), card);
        UpdateCardState();
    }

    void MainWindow::UpdateCardState()
    {
        if (!m_updSub) return;
        const std::wstring ver = ::orbit::fs::wide(m_updVersion);
        std::wstring sub, button = L"Check for updates";
        bool enabled = true;
        const auto& s = m_updState;
        if (s == "checking") sub = L"Looking for a newer version…", enabled = false;
        else if (s == "current") sub = L"You have the newest version (" + std::wstring(::orbit::kAppVersion) + L")";
        else if (s == "available") sub = L"Version " + ver + L" is ready to download", button = L"Download " + ver;
        else if (s == "downloading") sub = std::format(L"Downloading version {}…  {}%", ver, static_cast<int>(m_updFrac * 100)), button = L"Stop";
        else if (s == "ready") sub = L"Version " + ver + L" is downloaded. Orbit restarts to finish.", button = L"Restart and update";
        else if (s == "error" || s == "none") sub = ::orbit::fs::wide(m_updError);
        else sub = L"You have Orbit " + std::wstring(::orbit::kAppVersion) + L". Orbit looks once a day when it opens.";
        m_updSub.Text(hstring(sub));
        m_updButton.Content(box_value(hstring(button)));
        m_updButton.IsEnabled(enabled);
        m_updBar.Visibility(s == "downloading" ? Visibility::Visible : Visibility::Collapsed);
        m_updBar.Value(m_updFrac);
        std::wstring notes;
        for (const auto& l : m_updNotesLines) notes += (notes.empty() ? L"• " : L"\n• ") + ::orbit::fs::wide(l);
        const bool showNotes = (s == "available" || s == "downloading" || s == "ready") && !notes.empty();
        m_updNotes.Text(hstring(L"What's new:\n" + notes));
        m_updNotes.Visibility(showNotes ? Visibility::Visible : Visibility::Collapsed);
    }

    void MainWindow::CheckForUpdate(bool quiet)
    {
        if (m_updState == "checking" || m_updState == "downloading") return;
        if (!quiet)
        {
            m_updState = "checking";
            UpdateCardState();
        }
        auto lifetime = get_strong();
        std::thread([this, lifetime, quiet]
        {
            std::shared_ptr<up::Release> rel;
            std::string kind, error;
            try
            {
                rel = std::make_shared<up::Release>(up::latest());
            }
            catch (const up::Error& e)
            {
                kind = e.kind;
                error = e.what();
            }
            m_dispatcher.TryEnqueue([this, lifetime, quiet, rel, kind, error]
            {
                m_settings["update_checked"] = NowS();
                if (rel)
                {
                    m_updRelease = rel;
                    m_updVersion = rel->version;
                    m_updNotesLines = rel->notes;
                    const bool newer = up::is_newer(rel->version, AppVersion());
                    m_settings["update_latest"] = rel->version;
                    SetUpdateBadge(newer);
                    if (!quiet || newer) m_updState = newer ? "available" : "current";
                }
                else if (!quiet)
                {
                    m_updState = kind == "none" ? "none" : "error";
                    m_updError = error;
                }
                SaveSettings();
                UpdateCardState();
            });
        }).detach();
    }

    winrt::fire_and_forget MainWindow::UpdateButton_Click()
    {
        auto lifetime = get_strong();
        const std::string s = m_updState;
        if (s == "available" && m_updRelease)
        {
            if (Busy())
            {
                m_updState = "error";
                m_updError = "Another task is running. Update when it has finished.";
                UpdateCardState();
                co_return;
            }
            auto rel = std::static_pointer_cast<up::Release>(m_updRelease);
            m_updState = "downloading";
            m_updFrac = 0;
            m_updCancel = std::make_shared<std::atomic<bool>>(false);
            UpdateCardState();
            auto cancel = m_updCancel;
            std::thread([this, lifetime, rel, cancel]
            {
                std::wstring path;
                std::string kind, error;
                try
                {
                    path = up::download(*rel, [this, lifetime](std::uint64_t done, std::uint64_t total)
                    {
                        const double f = total ? static_cast<double>(done) / static_cast<double>(total) : 0.0;
                        m_dispatcher.TryEnqueue([this, lifetime, f] { m_updFrac = f; UpdateCardState(); });
                    }, cancel.get());
                }
                catch (const up::Error& e)
                {
                    kind = e.kind;
                    error = e.what();
                }
                m_dispatcher.TryEnqueue([this, lifetime, path, kind, error]
                {
                    if (kind == "cancel") m_updState = "available";
                    else if (!error.empty()) m_updState = "error", m_updError = error;
                    else m_updState = "ready", m_updZip = path, m_updFrac = 1;
                    UpdateCardState();
                });
            }).detach();
        }
        else if (s == "downloading")
        {
            if (m_updCancel) *m_updCancel = true;
        }
        else if (s == "ready")
        {
            if (Busy())
            {
                m_updState = "error";
                m_updError = "Another task is running. Update when it has finished.";
                UpdateCardState();
                co_return;
            }
            try
            {
                up::install(up::unpack(m_updZip));
            }
            catch (const up::Error& e)
            {
                m_updState = "error";
                m_updError = e.what();
                UpdateCardState();
                co_return;
            }
            Close();   // (OrbitUpdate takes it from here)
        }
        else
        {
            CheckForUpdate(false);
        }
    }

    // A dot on Settings while a newer Orbit is out.
    void MainWindow::SetUpdateBadge(bool on)
    {
        auto item = Nav().SettingsItem().try_as<Controls::NavigationViewItem>();
        if (!item) return;
        if (on)
        {
            Controls::InfoBadge dot;
            dot.Style(Application::Current().Resources().Lookup(box_value(L"AttentionDotInfoBadgeStyle")).as<Style>());
            item.InfoBadge(dot);
            Controls::ToolTipService::SetToolTip(item, box_value(hstring(L"A new version of Orbit is out (" + ::orbit::fs::wide(m_updVersion) + L")")));
        }
        else
        {
            item.InfoBadge(nullptr);
        }
    }

    // ---- when Orbit opens: the Autopilot report, What's new, the quiet check --------------------

    winrt::fire_and_forget MainWindow::StartupNotes()
    {
        auto lifetime = get_strong();
        co_await winrt::resume_after(std::chrono::seconds(2));   // (let the window settle)
        co_await wil::resume_foreground(m_dispatcher);
        // 1. Autopilot ran while you were away
        const ::orbit::Json rep = bg::load_report();
        if (rep.is_object() && !(rep.contains("seen") && rep["seen"].is_boolean() && rep["seen"].get<bool>()))
        {
            bg::mark_seen();
            std::wstring when;
            if (rep.contains("t") && rep["t"].is_number())
            {
                const std::time_t t = static_cast<std::time_t>(rep["t"].get<double>());
                std::tm lt{};
                localtime_s(&lt, &t);
                wchar_t buf[64]{};
                wcsftime(buf, 64, L"%A %d %B, %H:%M", &lt);
                when = buf;
            }
            std::wstring body = L"When: " + when;
            for (const auto& [label, text] : bg::summary_lines(rep)) body += L"\n" + ::orbit::fs::wide(label) + L": " + ::orbit::fs::wide(text);
            co_await ShowDialog(L"Autopilot ran while you were away", body, L"", L"Close");
        }
        // 2. What's new, the first time this version opens
        const std::string ver = AppVersion();
        if (m_settings.value("seen_version", std::string()) != ver)
        {
            std::shared_ptr<up::Release> rel;
            bool answered = false;
            co_await winrt::resume_background();
            try
            {
                rel = std::make_shared<up::Release>(up::for_version(ver));
                answered = true;
            }
            catch (const up::Error& e)
            {
                answered = e.kind == "none" || e.kind == "fail";   // (no notes for this version: don't ask again)
            }
            co_await wil::resume_foreground(m_dispatcher);
            if (answered)
            {
                m_settings["seen_version"] = ver;
                SaveSettings();
            }
            if (rel && !rel->notes.empty())
            {
                std::wstring body;
                for (const auto& l : rel->notes) body += (body.empty() ? L"• " : L"\n• ") + ::orbit::fs::wide(l);
                co_await ShowDialog(L"What's new in Orbit " + ::orbit::fs::wide(ver), body, L"", L"Close");
            }
        }
        // 3. once a day, quietly: is there a newer Orbit?
        double last = 0;
        if (m_settings.contains("update_checked") && m_settings["update_checked"].is_number()) last = m_settings["update_checked"].get<double>();
        const std::string known = m_settings.value("update_latest", std::string());
        if (!known.empty() && up::is_newer(known, ver))
        {
            m_updVersion = known;
            SetUpdateBadge(true);
        }
        if (NowS() - last >= 86400) CheckForUpdate(true);
    }

    // Tasks the Python app made (the automatic check, Autopilot) start this Orbit from now on.
    // (Never from a build in the source tree's bin folder: a developer's copy doesn't take them.)
    void MainWindow::TakeOverTasks()
    {
        wchar_t self[MAX_PATH * 4]{};
        ::GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
        if (::orbit::fs::normcase(self).find(L"\\bin\\x64\\") != std::wstring::npos) return;
        std::thread([]
        {
            ::orbit::win::com_thread();
            try
            {
                bg::adopt_tasks();
            }
            catch (...)
            {
            }
        }).detach();
    }
}
