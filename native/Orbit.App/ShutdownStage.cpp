// The Shutdown page's Moon stage (driver_updater.py ShutdownView: _stage, _dim, _poem_in,
// stage_veil). While a shutdown (or restart, sleep, hibernate) is armed, the Moon moves to the
// middle of the page and grows; the page text, the tab bar and the sidebar fade away (they come
// back while the pointer is over them, or the search box has focus), and under the Moon are what
// it is for, the countdown and Disarm. Armed and left alone for 5 s, the page dims and a short poem
// for what is scheduled fades in over the Moon, word by word; any input brightens it again.
#include "pch.h"
#include "MainWindow.xaml.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <thread>

#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include "ShellData.h"
#include "orbit/fs.h"
#include "orbit/power.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace Media = winrt::Microsoft::UI::Xaml::Media;
namespace Documents = winrt::Microsoft::UI::Xaml::Documents;
namespace Input = winrt::Microsoft::UI::Xaml::Input;
using ::orbit::app::kPages;

namespace winrt::Orbit::implementation
{
    namespace
    {
        constexpr double kStageS = 0.9;                     // the Moon taking (and leaving) the stage
        constexpr double kIdleS = 5.0;                      // armed and left alone this long: it dims
        constexpr double kDimInS = 1.6, kDimOutS = 0.35;    // (slowly down, quickly back)
        constexpr double kWordWait = 0.9, kWordGap = 0.32, kWordS = 1.1;   // the poem's words
        constexpr double kReachS = 0.25;                    // the bars coming back under the pointer
        constexpr double kBarsH = 64;                       // the tab bar's band at the top of the page

        double Clock() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        double Smooth(double k) { k = std::clamp(k, 0.0, 1.0); return k * k * (3 - 2 * k); }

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

        // POWER_ACTIONS' verbs and POWER_POEMS (driver_updater.py)
        std::wstring Verb(std::string const& a)
        {
            if (a == "restart") return L"restart";
            if (a == "sleep") return L"go to sleep";
            if (a == "hibernate") return L"hibernate";
            return L"shut down";
        }
        std::wstring Poem(std::string const& a)
        {
            if (a == "restart") return L"It shuts its eyes but will not stay:\na moment's dark, a brand-new day.";
            if (a == "sleep") return L"The screen grows dim, the fans fall still;\nit naps a while and wakes at your will.";
            if (a == "hibernate") return L"Like bears beneath the winter snow,\nit keeps your work and sleeps below.";
            return L"The last light dims, the day is through;\nthe house grows still, and so can you.";
        }

        // Where the Moon sits on the stage (content pixels): in the middle, with the countdown block
        // under it.
        struct StageGeom { double cx, cy, r; };
        StageGeom Geom(double w, double h)
        {
            const double below = 24 + 150;                  // the gap, the label, countdown and Disarm
            double r = (std::min)({ 260.0, w * 0.26, (h - 60 - below) / 2 });
            r = (std::max)(r, 60.0);
            const double top = (std::max)(16.0, (h - (2 * r + below)) / 2);
            return { w / 2, top + r, r };
        }

#ifndef NDEBUG
        // Tests: ORBIT_TEST_FAKE_POWER=1 arms and disarms nothing in Windows (Debug builds only).
        // Each call is noted in fake_power.log beside the (throwaway) settings file, so a test can
        // see the fake is in use before it presses Arm.
        struct FakePower final : ::orbit::power::System
        {
            static void note(const char* what)
            {
                wchar_t path[MAX_PATH]{};
                if (!::GetEnvironmentVariableW(L"DRIVER_UPDATER_SETTINGS", path, MAX_PATH)) return;
                const auto log = std::filesystem::path(path).parent_path() / L"fake_power.log";
                if (FILE* f = nullptr; _wfopen_s(&f, log.c_str(), L"a") == 0 && f)
                {
                    std::fprintf(f, "%s\n", what);
                    std::fclose(f);
                }
            }
            std::pair<bool, std::string> start_timer(bool, long long, const std::wstring&) override { note("start_timer"); return { true, "" }; }
            std::pair<bool, std::string> abort_timer() override { note("abort_timer"); return { true, "" }; }
            std::pair<bool, std::string> add_task(const std::wstring&) override { note("add_task"); return { true, "" }; }
            void remove_task() override { note("remove_task"); }
            bool can_hibernate() override { return true; }
        };
#endif
    }

    bool MainWindow::StageWanted()
    {
        if (m_section < 0 || m_section == kOrbitSection || SectionView().Visibility() != Visibility::Visible) return false;
        if (kPages[m_page].key != L"Shutdown Scheduler") return false;
        Tool* t = ToolFor(m_page);
        if (!t || t->mode != Tool::Mode::Idle) return false;
        auto at = m_settings.find("shutdown_at");
        if (at == m_settings.end() || !at->is_number()) return false;
        return at->get<double>() > static_cast<double>(std::time(nullptr));
    }

    ::orbit::render::Placement MainWindow::StagePlacement(::orbit::render::Placement rest, double w, double h) const
    {
        if (m_stageE <= 0 || w <= 0 || h <= 0) return rest;
        const auto g = Geom(w, h);
        const float e = static_cast<float>(m_stageE);
        ::orbit::render::Placement p;
        p.center_x = rest.center_x + (static_cast<float>(g.cx / w) - rest.center_x) * e;
        p.center_y = rest.center_y + (static_cast<float>(g.cy / h) - rest.center_y) * e;
        p.radius = rest.radius + (static_cast<float>(g.r / (std::min)(w, h)) - rest.radius) * e;
        p.dim = static_cast<float>(0.8 * m_stageDimShown);   // (as the Python app's veil)
        return p;
    }

    void MainWindow::BuildStage()
    {
        if (m_stage) return;
#ifndef NDEBUG
        if (wchar_t v[8]{}; ::GetEnvironmentVariableW(L"ORBIT_TEST_FAKE_POWER", v, 8) && v[0] == L'1')
            ::orbit::power::set_sys(std::make_shared<FakePower>());
#endif
        m_stage = Controls::Grid();
        m_stage.Visibility(Visibility::Collapsed);
        // the poem, over the Moon
        m_stagePoemBox = Controls::Grid();
        m_stagePoemBox.VerticalAlignment(VerticalAlignment::Top);
        m_stagePoemBox.HorizontalAlignment(HorizontalAlignment::Center);
        m_stagePoemBox.IsHitTestVisible(false);
        m_stagePoem = Controls::TextBlock();
        m_stagePoem.FontSize(22);
        m_stagePoem.FontStyle(winrt::Windows::UI::Text::FontStyle::Italic);
        m_stagePoem.TextAlignment(TextAlignment::Center);
        m_stagePoem.HorizontalAlignment(HorizontalAlignment::Center);
        m_stagePoem.VerticalAlignment(VerticalAlignment::Center);
        m_stagePoem.LineHeight(22 * 1.5);
        m_stagePoemBox.Children().Append(m_stagePoem);
        m_stage.Children().Append(m_stagePoemBox);
        // what it is for, the countdown and Disarm, under the Moon
        m_stageBox = Controls::StackPanel();
        m_stageBox.VerticalAlignment(VerticalAlignment::Top);
        m_stageBox.HorizontalAlignment(HorizontalAlignment::Center);
        m_stageBox.Spacing(4);
        m_stageLabel = Controls::TextBlock();
        m_stageLabel.FontSize(16);
        m_stageLabel.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
        m_stageLabel.HorizontalAlignment(HorizontalAlignment::Center);
        m_stageCount = Controls::TextBlock();
        m_stageCount.FontSize(44);
        m_stageCount.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        m_stageCount.FontFamily(Media::FontFamily(L"Segoe UI Variable Display"));   // (its digits are all one width)
        m_stageCount.HorizontalAlignment(HorizontalAlignment::Center);
        m_stageDisarm = Controls::Button();
        m_stageDisarm.Content(box_value(L"Disarm"));
        m_stageDisarm.Padding(ThicknessHelper::FromLengths(22, 8, 22, 8));
        m_stageDisarm.Margin(ThicknessHelper::FromLengths(0, 10, 0, 0));
        m_stageDisarm.HorizontalAlignment(HorizontalAlignment::Center);
        Controls::ToolTipService::SetToolTip(m_stageDisarm, box_value(L"Cancel it: Windows won't do it after all"));
        m_stageDisarm.Click([this](auto&&, auto&&) { StageDisarm(); });
        m_stageBox.Children().Append(m_stageLabel);
        m_stageBox.Children().Append(m_stageCount);
        m_stageBox.Children().Append(m_stageDisarm);
        m_stage.Children().Append(m_stageBox);
        // above the planet and the page, under the undo bar and the status line
        uint32_t at = 0;
        if (ContentRoot().Children().IndexOf(SectionView(), at)) ContentRoot().Children().InsertAt(at + 1, m_stage);
        else ContentRoot().Children().Append(m_stage);

        // Input: any of it brightens the dimmed page; the pointer over the bars brings them back.
        auto woke = [this] { m_stageInput = Clock(); };
        Root().AddHandler(UIElement::PointerMovedEvent(), box_value(Input::PointerEventHandler(
            [this, woke](IInspectable const&, Input::PointerRoutedEventArgs const& e)
            {
                woke();
                const auto pt = e.GetCurrentPoint(ContentRoot()).Position();
                m_stageOverBars = pt.X < 0 || pt.Y < kBarsH;
            })), true);
        Root().AddHandler(UIElement::PointerExitedEvent(), box_value(Input::PointerEventHandler(
            [this](IInspectable const&, Input::PointerRoutedEventArgs const&) { m_stageOverBars = false; })), true);
        Root().AddHandler(UIElement::PointerPressedEvent(), box_value(Input::PointerEventHandler(
            [woke](IInspectable const&, Input::PointerRoutedEventArgs const&) { woke(); })), true);
        Root().AddHandler(UIElement::PointerWheelChangedEvent(), box_value(Input::PointerEventHandler(
            [woke](IInspectable const&, Input::PointerRoutedEventArgs const&) { woke(); })), true);
        Root().AddHandler(UIElement::KeyDownEvent(), box_value(Input::KeyEventHandler(
            [woke](IInspectable const&, Input::KeyRoutedEventArgs const&) { woke(); })), true);

        m_stageTimer = m_dispatcher.CreateTimer();
        m_stageTimer.Interval(std::chrono::milliseconds(16));
        m_stageTimer.Tick([this](auto&&, auto&&) { StageTick(); });
        Closed([this](auto&&, auto&&) { if (m_stageTimer) m_stageTimer.Stop(); });
        m_stageInput = Clock();
    }

    void MainWindow::UpdateStage()
    {
        BuildStage();
        if (StageWanted() || m_stageE > 0 || m_stageDim > 0)
        {
            if (!m_stageTimer.IsRunning()) m_stageTimer.Start();
            StageTick();
        }
    }

    void MainWindow::StageTick()
    {
        const double now = Clock();
        const bool anim = AnimationsOn();
        const bool armed = StageWanted();
        const bool onPage = m_section >= 0 && SectionView().Visibility() == Visibility::Visible &&
                            kPages[m_page].key == L"Shutdown Scheduler";
        const double last = m_stageLast > 0 ? m_stageLast : now;
        m_stageLast = now;

        // e: the stage (an eased run from where it was to where it's going)
        const double want = armed ? 1.0 : 0.0;
        if (m_stageWant != want)
        {
            m_stageFrom = m_stageWant < 0 ? want : m_stageE;
            m_stageWant = want;
            m_stageT = now;
        }
        double e = !onPage || !anim ? want : m_stageFrom + (want - m_stageFrom) * Smooth((now - m_stageT) / kStageS);
        if (!onPage) m_stageFrom = e;   // (another page: no animation, it's not seen)

        // dim: armed, settled on the stage, and left alone (or just armed: the poem comes at once;
        // the clicks of arming it don't wake it, only input a moment after the Moon has settled)
        if (armed && !m_stageWasArmed) m_stageArmedT = now;
        m_stageWasArmed = armed;
        const bool fresh = now - m_stageArmedT < 60 && m_stageInput < m_stageArmedT + 2.5;
        const double dimWant = armed && e >= 1.0 && (fresh || now - m_stageInput > kIdleS) ? 1.0 : 0.0;
        double v = m_stageDim;
        if (!anim || !onPage)
        {
            if (dimWant > 0 && v <= 0) m_stageDimFrom = now - 1e3;   // (no animation: the poem shows at once)
            v = dimWant;
        }
        else if (dimWant > v)
        {
            if (v <= 0) m_stageDimFrom = now;
            v = (std::min)(dimWant, v + (now - last) / kDimInS);
        }
        else
        {
            v = (std::max)(dimWant, v - (now - last) / kDimOutS);
        }
        m_stageDim = v;
        const double dim = Smooth(v), lit = 1.0 - 0.75 * dim;

        // the bars: away on the stage, back while reached for
        bool searching = false;   // (the search box or its text has the focus)
        for (auto f = Input::FocusManager::GetFocusedElement(Root().XamlRoot()).try_as<DependencyObject>(); f && !searching;
             f = Media::VisualTreeHelper::GetParent(f))
            searching = f == SearchBox().as<DependencyObject>();
        const double reachWant = m_stageOverBars || searching ? 1.0 : 0.0;
        m_stageReach = !anim ? reachWant
                             : reachWant > m_stageReach ? (std::min)(reachWant, m_stageReach + (now - last) / kReachS)
                                                        : (std::max)(reachWant, m_stageReach - (now - last) / kReachS);
        const double bars = 1.0 - e * (1.0 - Smooth(m_stageReach));

        double left = 0;   // seconds until it happens
        if (auto at = m_settings.find("shutdown_at"); at != m_settings.end() && at->is_number())
            left = at->get<double>() - std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        const bool moved = std::abs(e - m_stageE) > 1e-6;
        m_stageE = e;
        auto veil = [&](UIElement const& el, double o)
        {
            if (!el) return;
            if (std::abs(el.Opacity() - o) > 0.002) el.Opacity(o);
            const bool hit = o > 0.5;
            if (el.IsHitTestVisible() != hit) el.IsHitTestVisible(hit);
        };
        veil(SubTabs(), bars);
        for (auto const& item : Nav().MenuItems())
            if (auto el = item.try_as<UIElement>()) veil(el, bars);
        if (auto s = Nav().SettingsItem().try_as<UIElement>()) veil(s, bars);
        veil(SearchBox(), (std::max)(bars, searching ? 1.0 : 0.0));
        veil(PageText(), 1.0 - e);

        // the Moon: placed, and dimmed towards the page (by the renderer: the panel's own opacity
        // would show the window's backdrop through it, not the page)
        const bool dimMoved = std::abs(dim - m_stageDimShown) > 1e-4;
        m_stageDimShown = dim;
        if (moved || dimMoved) UpdatePlacement();

        // the stage's words
        m_stage.Visibility(e > 0.001 ? Visibility::Visible : Visibility::Collapsed);
        if (e > 0.001)
        {
            const double w = ContentRoot().ActualWidth(), h = ContentRoot().ActualHeight();
            const auto g = Geom(w, h);
            m_stageBox.Margin(ThicknessHelper::FromLengths(0, g.cy + g.r + 24, 0, 0));
            m_stageBox.Opacity(e);
            const std::string action = [&] {
                auto a = m_settings.find("shutdown_action");
                return a != m_settings.end() && a->is_string() && ::orbit::power::valid_action(a->get<std::string>())
                           ? a->get<std::string>() : std::string("shutdown");
            }();
            m_stageLabel.Text(hstring(L"Your PC will " + Verb(action) + L" in"));
            m_stageLabel.Opacity(0.8 * lit);
            // the countdown: red, the last minute pulsing
            const long long secs = (std::max)(0LL, static_cast<long long>(std::ceil(left)));
            const long long hh = secs / 3600, mm = secs % 3600 / 60, ss = secs % 60;
            wchar_t buf[32];
            if (hh) swprintf_s(buf, L"%lld:%02lld:%02lld", hh, mm, ss);
            else swprintf_s(buf, L"%02lld:%02lld", mm, ss);
            if (m_stageCount.Text() != buf) m_stageCount.Text(buf);
            const bool dark = Root().ActualTheme() == ElementTheme::Dark;
            double rr = dark ? 0xFF : 0xC4, gg = dark ? 0x99 : 0x2B, bb = dark ? 0xA4 : 0x1C;   // (SystemFillColorCritical)
            if (left <= 60 && anim)
            {
                const double k = 0.35 * std::exp(-((1.0 - std::fmod((std::max)(left, 0.0), 1.0)) * 6.0));
                rr += (255 - rr) * k, gg += (255 - gg) * k, bb += (255 - bb) * k;
            }
            m_stageCount.Foreground(Media::SolidColorBrush(winrt::Windows::UI::Color{ 255, static_cast<uint8_t>(rr), static_cast<uint8_t>(gg), static_cast<uint8_t>(bb) }));
            m_stageCount.Opacity(lit);
            m_stageDisarm.Opacity(lit);
            m_stageDisarm.IsEnabled(!Busy());
            // the poem over the Moon, word by word
            m_stagePoemBox.Margin(ThicknessHelper::FromLengths(0, g.cy - g.r, 0, 0));
            m_stagePoemBox.Height(2 * g.r);
            m_stagePoemBox.Width((std::min)(w - 32, 2 * g.r * 1.7));
            const std::string key = action + (dark ? "/d" : "/l");
            if (m_stagePoemFor != key)
            {
                m_stagePoemFor = key;
                m_stagePoem.Inlines().Clear();
                std::wistringstream lines(Poem(action));
                std::wstring line;
                bool first = true;
                while (std::getline(lines, line))
                {
                    if (!first) m_stagePoem.Inlines().Append(Documents::LineBreak());
                    first = false;
                    std::wistringstream words(line);
                    std::wstring word;
                    bool firstWord = true;
                    while (words >> word)
                    {
                        Documents::Run run;
                        run.Text(hstring((firstWord ? L"" : L" ") + word));
                        firstWord = false;
                        m_stagePoem.Inlines().Append(run);
                    }
                }
            }
            const double since = now - m_stageDimFrom;
            const uint8_t tr = dark ? 255 : 0x1c, tg = dark ? 255 : 0x1b, tb = dark ? 255 : 0x22;
            int n = 0;
            for (auto const& inl : m_stagePoem.Inlines())
            {
                auto run = inl.try_as<Documents::Run>();
                if (!run) continue;
                const double a = armed && dim > 0.01 ? Smooth((since - kWordWait - n * kWordGap) / kWordS) * dim : 0.0;
                run.Foreground(Media::SolidColorBrush(winrt::Windows::UI::Color{ static_cast<uint8_t>(std::lround(255 * a)), tr, tg, tb }));
                ++n;
            }
        }

        // done: everything as it was, and no more frames
        if (!armed && e <= 0 && m_stageDim <= 0)
        {
            m_stageReach = 0;
            m_stageLast = 0;
            m_stageTimer.Stop();
            return;
        }
        // (fewer frames when nothing moves: still, or hidden)
        const bool busy = anim && m_windowVisible && (moved || (v > 0 && v < 1) || (m_stageReach > 0 && m_stageReach < 1) ||
                                                      (armed && dim > 0 && now - m_stageDimFrom < kWordWait + 40 * kWordGap + kWordS) ||
                                                      (armed && left <= 61));   // (the last minute pulses)
        const auto interval = std::chrono::milliseconds(busy ? 16 : m_windowVisible ? 100 : 500);
        if (m_stageTimer.Interval() != interval) m_stageTimer.Interval(interval);
    }

    // Disarm on the stage: the Shutdown tool's own disarm job, without opening its list.
    void MainWindow::StageDisarm()
    {
        const size_t page = m_page;
        Tool* t = ToolFor(page);
        if (!t || Busy() || !StageWanted()) return;
        auto job = t->model->job();
        m_busyPage = page;
        m_stageDisarm.IsEnabled(false);
        SetStatus(L"Cancelling…", page);
        auto weak = get_weak();
        auto dq = m_dispatcher;
        std::thread([job, weak, dq, page]
        {
            auto result = std::make_shared<::orbit::Json>();
            std::string error;
            try
            {
                *result = job([](const std::wstring&, double) {});
            }
            catch (const std::exception& e)
            {
                error = *e.what() ? e.what() : "unknown error";
            }
            dq.TryEnqueue([weak, page, result, error]
            {
                auto self = weak.get();
                if (!self) return;
                self->m_busyPage = SIZE_MAX;
                Tool* tool = self->ToolFor(page);
                if (!tool) return;
                if (!error.empty())
                {
                    self->SetStatus(L"It didn't finish: " + ::orbit::fs::wide(error), page);
                    self->ShowDialog(L"It didn't finish", ::orbit::fs::wide(error), L"", L"Close");
                }
                else
                {
                    auto done = tool->model->finish(*result);
                    self->SetStatus(done.status, page);
                    if (done.warning) self->ShowDialog(done.warning->title, done.warning->body, L"", L"Close");
                }
                self->RenderTool();
            });
        }).detach();
    }
}
