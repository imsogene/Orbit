// The Status page: see StatusPage.h. The layout is XAML text loaded at run time (so its
// {ThemeResource} colours follow the theme), filled from code once a second.
#include "pch.h"
#include "StatusPage.h"

#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>

#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <thread>
#include <vector>

#include "orbit/cleaner.h"
#include "orbit/format.h"
#include "orbit/fs.h"
#include "orbit/insights.h"
#include "orbit/monitor.h"
#include "orbit/status.h"
#include "orbit/winutil.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace Media = winrt::Microsoft::UI::Xaml::Media;
namespace Shapes = winrt::Microsoft::UI::Xaml::Shapes;
namespace mon = orbit::monitor;
namespace st = orbit::status;

namespace orbit::app {
namespace {

constexpr wchar_t kNs[] =
    L"xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'";

double wall_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
double mono_now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::wstring W(const std::string& s) { return orbit::fs::wide(s); }
std::wstring fmt0(double v) { return std::format(L"{:.0f}", v); }   // (half to even, as Python's f"{v:.0f}")

// split_rate / fmt_rate / fmt_up / StatusPage._gb, as the Python app writes them
std::pair<std::wstring, std::wstring> split_rate(double bps) {
    const wchar_t* units[] = {L"B/s", L"KB/s", L"MB/s", L"GB/s"};
    for (int i = 0; i < 4; ++i) {
        if (bps < 1000 || i == 3) return {bps >= 10 || i == 0 ? fmt0(bps) : std::format(L"{:.1f}", bps), units[i]};
        bps /= 1024.0;
    }
    return {L"0", L"B/s"};
}
std::wstring fmt_rate(std::optional<double> bps) {
    if (!bps) return L"…";
    return *bps >= 1024 ? W(orbit::fmt_bytes(*bps)) + L"/s" : fmt0(*bps) + L" B/s";
}
std::wstring fmt_up(double secs) {
    const long long s = static_cast<long long>(secs);
    const long long d = s / 86400, h = s % 86400 / 3600, m = s % 3600 / 60;
    if (d) return std::format(L"up {} day{}, {} hr", d, d != 1 ? L"s" : L"", h);
    return h ? std::format(L"up {} hr, {} min", h, m) : std::format(L"up {} min", m);
}
std::wstring gb(double n) {
    const double g = n / (1024.0 * 1024 * 1024);
    return g < 1000 ? W(orbit::commas(static_cast<std::int64_t>(std::nearbyint(g)))) + L" GB" : std::format(L"{:.1f} TB", g / 1024);
}
std::wstring state_word(double v) { return v < 10 ? L"idle" : v > 60 ? L"busy" : L"working"; }

double jnum(const Json& j, const char* k, double dflt = 0) {
    if (!j.is_object()) return dflt;
    auto it = j.find(k);
    return it != j.end() && it->is_number() ? it->get<double>() : dflt;
}
std::optional<double> jopt(const Json& j, const char* k) {
    if (!j.is_object()) return std::nullopt;
    auto it = j.find(k);
    return it != j.end() && it->is_number() ? std::optional<double>(it->get<double>()) : std::nullopt;
}
std::string jstr(const Json& j, const char* k) {
    if (!j.is_object()) return {};
    auto it = j.find(k);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

Windows::UI::Color rgb(std::uint32_t hex, std::uint8_t a = 255) {
    return Windows::UI::Color{a, static_cast<std::uint8_t>(hex >> 16), static_cast<std::uint8_t>(hex >> 8), static_cast<std::uint8_t>(hex)};
}
Media::SolidColorBrush brush(std::uint32_t hex, std::uint8_t a = 255) { return Media::SolidColorBrush(rgb(hex, a)); }

// The cards' colours: mid tones that read on both the dark and the light page.
constexpr std::uint32_t kCpu = 0x3d82d6, kGpu = 0x3fae7a, kMem = 0x8b74e0, kDisk = 0xd39a3c, kNet = 0x2fa9b4, kFree = 0xd9774f,
                        kBattery = 0x58b05a, kPower = 0xd6a93b, kCpuTemp = 0xe0604a, kGpuTemp = 0xe39a2f;

// ---- the PC, read on the sampler thread ----------------------------------------------------
struct ProcRow {
    std::uint32_t pid = 0;
    std::wstring exe, label, path;
    double cpu = 0, io = 0, gpu = 0;
    std::uint64_t mem = 0;
    std::uint32_t threads = 0;
};

struct Snap {
    double t = 0;
    bool active = false;
    std::optional<double> cpu;
    std::vector<double> cores;
    Json mem;
    std::map<std::string, double> rates;
    std::optional<Json> gpus, drives, battery, plans, net, specs;
    double uptime = 0;
    bool has_procs = false;
    std::vector<ProcRow> procs;
};

}  // namespace

// ============================================================================================
struct StatusPage::Impl : std::enable_shared_from_this<Impl> {
    Host host;
    const Json& settings;
    Microsoft::UI::Dispatching::DispatcherQueue ui{nullptr};

    // The sampler's state, shared with its thread: closing the page only signals it (the thread
    // ends at its next look and is never waited for, so a slow Windows call can't hold up closing).
    struct Sampler {
        std::mutex mu;
        std::condition_variable cv;
        bool active = false, stop = false, woke = false;
        Microsoft::UI::Dispatching::DispatcherQueue ui{nullptr};
        std::weak_ptr<Impl> owner;
        std::mutex icon_mu;
        std::map<std::wstring, std::vector<std::uint8_t>> icon_px;   // exe path -> 24 px BGRA (empty: none)
    };
    std::shared_ptr<Sampler> sam = std::make_shared<Sampler>();

    // what the alerts and the history keep (UI thread)
    st::Alerts alerts;
    st::History history;
    Json sensors = Json{{"cpu_temp", nullptr}, {"gpus", Json::array()}};
    double cpu_avg = -1;

    // the page's last readings (UI thread)
    Json gpus = Json::array(), drives = Json::array(), battery, plans, net, specs = Json::object();
    double uptime = 0;
    std::vector<ProcRow> procs;
    std::map<std::string, std::vector<double>> minute;   // per-second readings, the last 60 s
    bool on_screen = false;

    // the page
    Controls::ScrollViewer view{nullptr};
    Controls::StackPanel alert_list{nullptr};
    Controls::Grid cards{nullptr};
    std::map<std::string, Controls::Border> card;
    FrameworkElement sun_spot{nullptr};
    Controls::Grid hist_chart{nullptr}, temp_chart{nullptr};
    Controls::StackPanel spans{nullptr};
    std::wstring span = L"minute";
    Controls::StackPanel plan_pills{nullptr};
    Controls::StackPanel rows_panel{nullptr};
    Controls::TextBox search{nullptr};
    Controls::TextBlock procs_head{nullptr};
    Controls::HyperlinkButton show_all{nullptr};
    bool all_rows = false;
    static constexpr size_t kTopRows = 50;
    std::vector<Controls::Button> sort_buttons;
    std::string sort = "mem";
    bool desc = true;
    struct RowUi {
        Controls::Grid root{nullptr};
        Controls::Image icon{nullptr};
        Controls::TextBlock name{nullptr}, cpu{nullptr}, mem{nullptr}, disk{nullptr}, gpu{nullptr}, thr{nullptr}, pid{nullptr};
        FrameworkElement bar{nullptr}, no_icon{nullptr};
        std::wstring shown[7];
        std::wstring icon_path = L"?";
    };
    std::vector<RowUi> row_ui;
    std::vector<ProcRow> shown_rows;
    std::map<std::wstring, Media::ImageSource> icon_cache;
    int layout_cols = 0;

    Impl(Host h, const Json& s) : host(std::move(h)), settings(s) {}

    // ---------------------------------------------------------------- the sampler thread
    void start() {
        ui = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        history.load(wall_now());
        sam->ui = ui;
        sam->owner = shared_from_this();
        std::thread([s = sam] { run(s); }).detach();
    }
    void halt() {
        {
            std::lock_guard g(sam->mu);
            sam->stop = true;
        }
        sam->cv.notify_all();
    }

    static void run(std::shared_ptr<Sampler> sam) {
        orbit::win::com_thread();
        mon::Counters counters;
        mon::Tracker tracker;
        std::optional<std::pair<std::uint64_t, std::uint64_t>> prev_cpu;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> prev_cores;
        double gpu_at = -1e9, drives_at = -1e9, slow_at = -1e9;
        bool was_active = false, have_specs = false;
        std::map<std::uint32_t, std::pair<std::wstring, std::pair<std::wstring, std::wstring>>> who;   // pid -> (exe, (path, label))
        std::map<std::wstring, std::wstring> labels;                                                 // path -> label
        for (;;) {
            bool on;
            {
                std::lock_guard g(sam->mu);
                if (sam->stop) return;
                on = sam->active;
            }
            const double mono = mono_now();
            Snap s;
            s.t = wall_now();
            s.active = on;
            const auto cur = mon::cpu_times();
            if (prev_cpu) s.cpu = mon::usage_from(*prev_cpu, cur);
            prev_cpu = cur;
            s.mem = mon::memory_status();
            auto sample = counters.collect();
            s.rates = std::move(sample.rates);
            if (on || mono - gpu_at >= 60) {   // (the graphics card's driver: every tick on screen, else once a minute)
                s.gpus = mon::gpu_sensors();
                gpu_at = mono;
            }
            if (mono - drives_at >= (on ? 5 : 60)) {
                s.drives = orbit::cleaner::list_drives();
                drives_at = mono;
            }
            if (on) {
                const auto cores = mon::core_times();
                if (prev_cores.size() == cores.size() && was_active)
                    for (size_t i = 0; i < cores.size(); ++i) s.cores.push_back(mon::usage_from(prev_cores[i], cores[i]));
                prev_cores = cores;
                s.battery = mon::battery_status();
                s.uptime = mon::uptime_seconds();
                if (!have_specs) {
                    s.specs = mon::system_specs();
                    have_specs = true;
                }
                if (mono - slow_at >= 5 || !was_active) {
                    s.plans = mon::power_plans();
                    s.net = mon::network();
                    slow_at = mono;
                }
                if (!was_active) tracker = mon::Tracker();   // (CPU % since the page opened, not since it last closed)
                tracker.update(mon::process_snapshot(), mono);
                s.has_procs = was_active;   // (the first look has no CPU % yet)
                std::set<std::uint32_t> alive;
                for (const auto& r : tracker.rows()) {
                    alive.insert(r.pid);
                    auto it = who.find(r.pid);
                    if (it == who.end() || it->second.first != r.exe) {   // a new process: where it runs from, its name
                        const std::wstring path = mon::process_path(r.pid);
                        std::wstring label;
                        if (!path.empty()) {
                            auto l = labels.find(path);
                            if (l == labels.end()) {
                                l = labels.emplace(path, W(orbit::insights::file_description(path))).first;
                                std::vector<std::uint8_t> px = orbit::win::icon_bgra(path, 0, 24);
                                std::lock_guard g(sam->icon_mu);
                                sam->icon_px[path] = std::move(px);
                            }
                            label = l->second;
                        }
                        it = who.insert_or_assign(r.pid, std::make_pair(r.exe, std::make_pair(path, label))).first;
                    }
                    ProcRow p;
                    p.pid = r.pid;
                    p.exe = r.exe;
                    p.path = it->second.second.first;
                    p.label = it->second.second.second;
                    if (p.label.empty()) {
                        p.label = r.exe;
                        if (p.label.size() > 4 && orbit::fs::py_lower(p.label.substr(p.label.size() - 4)) == L".exe")
                            p.label.resize(p.label.size() - 4);
                    }
                    p.cpu = r.cpu;
                    p.io = r.io_rate;
                    p.mem = r.mem;
                    p.threads = r.threads;
                    if (auto g = sample.gpu_by_pid.find(r.pid); g != sample.gpu_by_pid.end()) p.gpu = (std::min)(100.0, g->second);
                    s.procs.push_back(std::move(p));
                }
                for (auto it = who.begin(); it != who.end();) it = alive.count(it->first) ? std::next(it) : who.erase(it);
            }
            was_active = on;
            sam->ui.TryEnqueue([owner = sam->owner, s = std::move(s)]() mutable {
                if (auto self = owner.lock()) self->apply(std::move(s));
            });
            std::unique_lock g(sam->mu);
            sam->cv.wait_for(g, std::chrono::milliseconds(sam->active ? 1000 : 5000), [&] { return sam->stop || sam->woke; });
            sam->woke = false;
        }
    }

    void set_active(bool on) {
        {
            std::lock_guard g(sam->mu);
            if (sam->active == on) return;
            sam->active = on;
            sam->woke = true;
        }
        on_screen = on;
        if (on) minute.clear();
        sam->cv.notify_all();
    }

    // ---------------------------------------------------------------- each reading (UI thread)
    void apply(Snap s) {
        if (s.cpu) cpu_avg = cpu_avg < 0 ? *s.cpu : 0.85 * cpu_avg + 0.15 * *s.cpu;
        if (s.gpus) gpus = *s.gpus;
        if (s.drives) drives = *s.drives;
        if (s.battery) battery = *s.battery;
        if (s.plans) plans = *s.plans;
        if (s.net) net = *s.net;
        if (s.specs) specs = *s.specs;
        if (s.uptime > 0) uptime = s.uptime;
        const auto temp = s.rates.find("cpu_temp");
        sensors = Json{{"cpu_temp", temp != s.rates.end() ? Json(temp->second) : Json(nullptr)}, {"gpus", gpus}};

        // the alerts (as AlertWatcher.check)
        std::vector<st::Alerts::Popup> pops;
        const bool changed = alerts.check(s.t, st::alert_config(settings), s.cpu, jopt(s.mem, "pct"), s.drives ? *s.drives : Json(),
                                          sensors, pops);
        for (const auto& p : pops)
            if (host.notify) host.notify(W(p.title), W(p.text));
        if (changed && view) fill_alerts();

        // the history: one averaged point a minute
        const double nan = std::nan("");
        const auto rate = [&](const char* k) { auto it = s.rates.find(k); return it != s.rates.end() ? it->second : nan; };
        const double gpu_temp = !gpus.empty() && gpus[0].contains("temp") && gpus[0]["temp"].is_number() ? gpus[0]["temp"].get<double>() : nan;
        const double vals[st::History::kN] = {s.cpu ? *s.cpu : nan, jnum(s.mem, "pct", nan), rate("gpu"), rate("cpu_temp"),
                                              s.gpus ? gpu_temp : nan};
        if (history.add(s.t, vals)) {
            history.save();
            if (view && on_screen && span != L"minute") draw_history();
        }
        if (!view || !s.active || !on_screen) return;

        // the last minute, second by second
        auto push = [&](const char* k, double v) {
            auto& b = minute[k];
            b.push_back(v);
            if (b.size() > 60) b.erase(b.begin());
        };
        push("cpu", s.cpu.value_or(nan));
        push("mem", jnum(s.mem, "pct", nan));
        push("gpu", rate("gpu"));
        push("io", rate("disk_read") + rate("disk_write"));
        push("net", rate("net_down"));
        push("up", rate("net_up"));
        push("cpu_temp", rate("cpu_temp"));
        push("gpu_temp", gpu_temp);
        if (!battery.is_null()) push("battery", jnum(battery, "pct", nan));

        fill_cards(s);
        if (span == L"minute") draw_history();
        if (s.has_procs) {
            procs = std::move(s.procs);
            fill_table();
        }
    }

    // ---------------------------------------------------------------- building the page
    static FrameworkElement load(const std::wstring& xaml) {
        return Markup::XamlReader::Load(hstring(xaml)).as<FrameworkElement>();
    }
    template <class T>
    static T part(FrameworkElement const& root, const wchar_t* name) {
        return root.FindName(name).as<T>();
    }

    Controls::Border make_card(const std::string& key, const wchar_t* glyph, const wchar_t* title, bool clear = false) {
        const std::wstring bg = clear ? L"Transparent" : L"{ThemeResource CardBackgroundFillColorDefaultBrush}";
        auto b = load(std::format(LR"(<Border {} CornerRadius='12' Padding='18,14,18,14' BorderThickness='1' MinHeight='178'
    Background="{}" BorderBrush='{{ThemeResource CardStrokeColorDefaultBrush}}'>
  <Grid RowSpacing='2' ColumnSpacing='8'>
    <Grid.RowDefinitions><RowDefinition Height='Auto'/><RowDefinition Height='Auto'/><RowDefinition Height='*' MinHeight='46'/><RowDefinition Height='Auto'/></Grid.RowDefinitions>
    <Grid.ColumnDefinitions><ColumnDefinition Width='*'/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
    <Grid ColumnSpacing='8' VerticalAlignment='Center'>
      <Grid.ColumnDefinitions><ColumnDefinition Width='Auto'/><ColumnDefinition Width='Auto'/><ColumnDefinition Width='*'/></Grid.ColumnDefinitions>
      <FontIcon x:Name='Icon' FontSize='14' Glyph='{}' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
      <TextBlock Grid.Column='1' Text='{}' FontSize='12' FontWeight='SemiBold' CharacterSpacing='90' VerticalAlignment='Center' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
      <TextBlock x:Name='Name' Grid.Column='2' FontSize='12' TextTrimming='CharacterEllipsis' VerticalAlignment='Center' Margin='2,0,0,0'
          Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
    </Grid>
    <Border x:Name='ChipBox' Grid.Column='1' CornerRadius='10' Padding='9,2,9,3' Visibility='Collapsed'
        Background='{{ThemeResource SubtleFillColorSecondaryBrush}}'>
      <TextBlock x:Name='Chip' FontSize='12' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
    </Border>
    <StackPanel Grid.Row='1' Grid.ColumnSpan='2' Orientation='Horizontal' Spacing='7' Margin='0,6,0,0'>
      <TextBlock x:Name='Big' FontSize='34' FontWeight='SemiBold' Text='…'/>
      <TextBlock x:Name='Unit' FontSize='15' VerticalAlignment='Bottom' Margin='0,0,0,7' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
    </StackPanel>
    <Grid x:Name='Chart' Grid.Row='2' Grid.ColumnSpan='2' Margin='0,8,0,8'/>
    <Grid Grid.Row='3' Grid.ColumnSpan='2' ColumnSpacing='8'>
      <Grid.ColumnDefinitions><ColumnDefinition Width='*'/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
      <TextBlock x:Name='Foot' FontSize='12' TextTrimming='CharacterEllipsis' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
      <TextBlock x:Name='FootRight' Grid.Column='1' FontSize='12' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
    </Grid>
  </Grid>
</Border>)",
                                   kNs, bg, glyph, title))
                     .as<Controls::Border>();
        card.insert_or_assign(key, b);
        return b;
    }
    void set_card(const std::string& key, const std::wstring& big, const std::wstring& unit, const std::wstring& chip,
                  const std::wstring& foot, const std::wstring& foot_right = L"") {
        auto c = card.at(key);
        auto set = [&](const wchar_t* name, const std::wstring& text) {
            auto t = part<Controls::TextBlock>(c, name);
            if (std::wstring_view(t.Text()) != text) t.Text(hstring(text));
        };
        set(L"Big", big);
        set(L"Unit", unit);
        set(L"Chip", chip);
        set(L"Foot", foot);
        set(L"FootRight", foot_right);
        part<FrameworkElement>(c, L"ChipBox").Visibility(chip.empty() ? Visibility::Collapsed : Visibility::Visible);
    }
    Controls::Grid chart_of(const std::string& key) { return part<Controls::Grid>(card.at(key), L"Chart"); }

    FrameworkElement build() {
        auto root = load(std::format(LR"(<ScrollViewer {} HorizontalScrollMode='Disabled' VerticalScrollBarVisibility='Auto' Padding='0,0,14,0'>
  <StackPanel Spacing='14' Padding='0,14,0,8'>
    <StackPanel x:Name='Alerts' Spacing='6'/>
    <Grid x:Name='Cards' ColumnSpacing='12' RowSpacing='12'/>
    <Border CornerRadius='12' Padding='18,14,18,16' BorderThickness='1'
        Background='{{ThemeResource CardBackgroundFillColorDefaultBrush}}' BorderBrush='{{ThemeResource CardStrokeColorDefaultBrush}}'>
      <Grid RowSpacing='8'>
        <Grid.RowDefinitions><RowDefinition Height='Auto'/><RowDefinition Height='Auto'/><RowDefinition Height='150'/><RowDefinition Height='Auto'/><RowDefinition Height='80'/></Grid.RowDefinitions>
        <Grid>
          <StackPanel Orientation='Horizontal' Spacing='8' VerticalAlignment='Center'>
            <FontIcon FontSize='14' Glyph='&#xE81C;' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
            <TextBlock Text='HISTORY' FontSize='12' FontWeight='SemiBold' CharacterSpacing='90' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
          </StackPanel>
          <StackPanel x:Name='Spans' Orientation='Horizontal' Spacing='4' HorizontalAlignment='Right'/>
        </Grid>
        <StackPanel x:Name='Legend' Grid.Row='1' Orientation='Horizontal' Spacing='16'/>
        <Grid x:Name='HistChart' Grid.Row='2'/>
        <StackPanel x:Name='TempLegend' Grid.Row='3' Orientation='Horizontal' Spacing='16' Margin='0,6,0,0'/>
        <Grid x:Name='TempChart' Grid.Row='4'/>
      </Grid>
    </Border>
    <Border CornerRadius='12' Padding='10,12,10,10' BorderThickness='1'
        Background='{{ThemeResource CardBackgroundFillColorDefaultBrush}}' BorderBrush='{{ThemeResource CardStrokeColorDefaultBrush}}'>
      <StackPanel Spacing='4'>
        <Grid Padding='8,0,8,6' ColumnSpacing='12'>
          <Grid.ColumnDefinitions><ColumnDefinition Width='*'/><ColumnDefinition Width='Auto'/></Grid.ColumnDefinitions>
          <StackPanel Orientation='Horizontal' Spacing='8' VerticalAlignment='Center'>
            <FontIcon FontSize='14' Glyph='&#xE71D;' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
            <TextBlock x:Name='ProcsHead' Text='PROGRAMS' FontSize='12' FontWeight='SemiBold' CharacterSpacing='90' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
          </StackPanel>
          <TextBox x:Name='Search' Grid.Column='1' Width='220' PlaceholderText='Find a program'/>
        </Grid>
        <Grid x:Name='Header' Height='30' Padding='10,0,10,0' ColumnSpacing='10'/>
        <StackPanel x:Name='Rows'/>
        <HyperlinkButton x:Name='ShowAll' Margin='10,4,0,2' Visibility='Collapsed'/>
      </StackPanel>
    </Border>
  </StackPanel>
</ScrollViewer>)",
                                     kNs));
        view = root.as<Controls::ScrollViewer>();
        alert_list = part<Controls::StackPanel>(root, L"Alerts");
        cards = part<Controls::Grid>(root, L"Cards");
        hist_chart = part<Controls::Grid>(root, L"HistChart");
        temp_chart = part<Controls::Grid>(root, L"TempChart");
        spans = part<Controls::StackPanel>(root, L"Spans");
        rows_panel = part<Controls::StackPanel>(root, L"Rows");
        search = part<Controls::TextBox>(root, L"Search");
        procs_head = part<Controls::TextBlock>(root, L"ProcsHead");
        show_all = part<Controls::HyperlinkButton>(root, L"ShowAll");
        show_all.Click([this](auto&&, auto&&) {
            all_rows = !all_rows;
            fill_table();
        });

        // the cards
        auto health = make_card("health", L"&#xE95E;", L"HEALTH", true);
        sun_spot = load(std::format(L"<Border {} Width='104' Height='104' HorizontalAlignment='Right' VerticalAlignment='Center' "
                                    L"Margin='0,-58,0,-30'/>",
                                    kNs));
        Controls::Grid::SetRow(sun_spot, 1);
        Controls::Grid::SetRowSpan(sun_spot, 2);
        Controls::Grid::SetColumnSpan(sun_spot, 2);
        health.Child().as<Controls::Grid>().Children().Append(sun_spot);
        make_card("cpu", L"&#xE9D9;", L"CPU");
        make_card("gpu", L"&#xE7F4;", L"GPU");
        make_card("memory", L"&#xE964;", L"MEMORY");
        make_card("disk", L"&#xEDA2;", L"DISK");
        make_card("free", L"&#xE8B7;", L"FREE SPACE");
        make_card("net", L"&#xE774;", L"NETWORK");
        make_card("power", L"&#xE945;", L"POWER PLAN");
        for (const char* k : {"health", "cpu", "gpu", "memory", "disk", "free", "net", "power"}) cards.Children().Append(card[k]);
        plan_pills = Controls::StackPanel();
        plan_pills.Orientation(Controls::Orientation::Horizontal);
        plan_pills.Spacing(6);
        plan_pills.VerticalAlignment(VerticalAlignment::Center);
        chart_of("power").Children().Append(plan_pills);

        // the history's spans and legends
        for (auto [key, label] : {std::pair{L"minute", L"Minute"}, {L"hour", L"Hour"}, {L"day", L"Day"}}) {
            Controls::Primitives::ToggleButton b;
            b.Content(box_value(hstring(label)));
            b.Padding(ThicknessHelper::FromLengths(12, 3, 12, 4));
            b.IsChecked(span == key);
            const std::wstring k = key;
            b.Click([this, k](auto&&, auto&&) {
                span = k;
                for (auto const& c : spans.Children()) {
                    auto t = c.as<Controls::Primitives::ToggleButton>();
                    t.IsChecked(unbox_value<hstring>(t.Content()) == (k == L"minute" ? L"Minute" : k == L"hour" ? L"Hour" : L"Day"));
                }
                draw_history();
            });
            spans.Children().Append(b);
        }
        legend(part<Controls::StackPanel>(root, L"Legend"), {{kCpu, L"CPU %"}, {kMem, L"Memory %"}, {kGpu, L"Graphics %"}});
        legend(part<Controls::StackPanel>(root, L"TempLegend"), {{kCpuTemp, L"CPU °C"}, {kGpuTemp, L"Graphics card °C"}});

        // the table's header
        auto header = part<Controls::Grid>(root, L"Header");
        columns(header);
        const std::pair<const char*, const wchar_t*> cols[] = {{"name", L"NAME"}, {"cpu", L"CPU"},  {"mem", L"MEMORY"}, {"io", L"DISK"},
                                                               {"gpu", L"GPU"},   {"thr", L"THREADS"}, {"pid", L"PID"}};
        int col = 1;
        for (auto [k, label] : cols) {
            Controls::Button b;
            b.Style(Application::Current().Resources().Lookup(box_value(L"SubtleButtonStyle")).as<Style>());
            b.Padding(ThicknessHelper::FromLengths(4, 2, 4, 2));
            b.HorizontalAlignment(col == 1 ? HorizontalAlignment::Left : HorizontalAlignment::Right);
            b.FontSize(12);
            b.Tag(box_value(hstring(W(k))));
            const std::string key = k;
            const std::wstring text = label;
            b.Click([this, key](auto&&, auto&&) {
                if (sort == key) desc = !desc;
                else sort = key, desc = key != "name";
                label_sort();
                fill_table();
            });
            b.Content(box_value(hstring(text)));
            Controls::Grid::SetColumn(b, col);
            header.Children().Append(b);
            sort_buttons.push_back(b);
            ++col;
        }
        label_sort();
        search.TextChanged([this](auto&&, auto&&) { fill_table(); });

        // layout and the sun
        root.SizeChanged([this](auto&&, SizeChangedEventArgs const& e) { arrange(e.NewSize().Width); });
        view.ViewChanged([this](auto&&, auto&&) {
            if (host.moved) host.moved();
        });
        health.SizeChanged([this](auto&&, auto&&) {
            if (host.moved) host.moved();
        });
        hist_chart.SizeChanged([this](auto&&, auto&&) { draw_history(); });
        root.ActualThemeChanged([this](auto&&, auto&&) {
            draw_history();
            icon_cache.clear();
        });
        fill_alerts();
        return root;
    }

    static void legend(Controls::StackPanel const& panel, std::initializer_list<std::pair<std::uint32_t, const wchar_t*>> items) {
        for (auto [colour, text] : items) {
            Controls::StackPanel p;
            p.Orientation(Controls::Orientation::Horizontal);
            p.Spacing(6);
            Shapes::Rectangle r;
            r.Width(12);
            r.Height(3);
            r.RadiusX(1.5);
            r.RadiusY(1.5);
            r.Fill(brush(colour));
            r.VerticalAlignment(VerticalAlignment::Center);
            p.Children().Append(r);
            auto t = load(std::format(L"<TextBlock {} FontSize='12' Text='{}' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>", kNs, text));
            p.Children().Append(t);
            panel.Children().Append(p);
        }
    }

    // The table's columns: icon, name, CPU, memory, disk, GPU, threads, PID, the menu.
    static void columns(Controls::Grid const& g) {
        for (double w : {22.0, -1.0, 120.0, 84.0, 84.0, 52.0, 66.0, 62.0, 34.0}) {
            Controls::ColumnDefinition c;
            c.Width(w < 0 ? GridLengthHelper::FromValueAndType(1, GridUnitType::Star) : GridLengthHelper::FromPixels(w));
            g.ColumnDefinitions().Append(c);
        }
    }

    void label_sort() {
        static const std::map<std::string, std::wstring> names = {{"name", L"NAME"}, {"cpu", L"CPU"}, {"mem", L"MEMORY"}, {"io", L"DISK"},
                                                                  {"gpu", L"GPU"},   {"thr", L"THREADS"}, {"pid", L"PID"}};
        for (auto& b : sort_buttons) {
            const std::string k = orbit::fs::utf8(std::wstring(unbox_value<hstring>(b.Tag())));
            b.Content(box_value(hstring(names.at(k) + (k == sort ? (desc ? L" ▾" : L" ▴") : L""))));
            b.FontWeight(k == sort ? winrt::Microsoft::UI::Text::FontWeights::SemiBold() : winrt::Microsoft::UI::Text::FontWeights::Normal());
        }
    }

    // Four cards a row when wide, two when narrower, one on a phone-narrow window.
    void arrange(double width) {
        const int n = width >= 1080 ? 4 : width >= 540 ? 2 : 1;
        if (n == layout_cols) return;
        layout_cols = n;
        cards.ColumnDefinitions().Clear();
        cards.RowDefinitions().Clear();
        for (int i = 0; i < n; ++i) cards.ColumnDefinitions().Append(Controls::ColumnDefinition());
        for (int i = 0; i < (8 + n - 1) / n; ++i) {
            Controls::RowDefinition r;
            r.Height(GridLengthHelper::Auto());
            cards.RowDefinitions().Append(r);
        }
        int i = 0;
        for (auto const& c : cards.Children()) {
            auto e = c.as<FrameworkElement>();
            Controls::Grid::SetRow(e, i / n);
            Controls::Grid::SetColumn(e, i % n);
            ++i;
        }
        if (host.moved) host.moved();
    }

    // ---------------------------------------------------------------- the alerts
    void fill_alerts() {
        alert_list.Children().Clear();
        for (const auto& [key, a] : alerts.active()) {
            Controls::InfoBar bar;
            bar.Severity(Controls::InfoBarSeverity::Warning);
            bar.Title(hstring(W(jstr(a, "title"))));
            bar.Message(hstring(W(jstr(a, "sub")) + L". " + W(jstr(a, "detail"))));
            bar.IsClosable(false);
            bar.IsOpen(true);
            alert_list.Children().Append(bar);
        }
        alert_list.Visibility(alerts.active().empty() ? Visibility::Collapsed : Visibility::Visible);
    }

    // ---------------------------------------------------------------- the cards
    void fill_cards(const Snap& s) {
        const auto rate = [&](const char* k) -> std::optional<double> {
            auto it = s.rates.find(k);
            return it != s.rates.end() ? std::optional<double>(it->second) : std::nullopt;
        };
        const Json* sys = nullptr;
        const std::string sys_letter = orbit::fs::utf8(orbit::fs::py_lower(orbit::fs::env_or(L"SystemDrive", L"C:")));
        for (const auto& d : drives)
            if (orbit::fs::utf8(orbit::fs::py_lower(W(jstr(d, "letter")))) == sys_letter) sys = &d;
        const Json g0 = gpus.empty() ? Json() : gpus[0];
        const auto cpu_temp = rate("cpu_temp");
        const auto gpu_temp = jopt(g0, "temp");

        // health
        st::LiveReadings lr;
        lr.cpu_avg = (std::max)(0.0, cpu_avg);
        lr.mem_pct = jopt(s.mem, "pct");
        if (sys) lr.drive_pct = jopt(*sys, "pct");
        lr.cpu_temp = cpu_temp;
        lr.gpu_temp = gpu_temp;
        const auto [score, word] = st::live_health(lr);
        // under the sun: this PC's name (as Settings > System shows it; the processor is on its card)
        static const std::wstring pc_name = [] {
            wchar_t buf[256]{};
            DWORD n = static_cast<DWORD>(std::size(buf));
            if (::GetComputerNameExW(ComputerNamePhysicalDnsHostname, buf, &n)) return std::wstring(buf, n);
            n = static_cast<DWORD>(std::size(buf));
            return ::GetComputerNameW(buf, &n) ? std::wstring(buf, n) : std::wstring();
        }();
        set_card("health", std::to_wstring(score), W(word), L"", fmt_up(uptime), pc_name);

        // CPU
        const double cpu = s.cpu.value_or(0);
        const auto ncores = jopt(specs, "cores");
        set_card("cpu", fmt0(cpu), L"%", cpu_temp ? fmt0(*cpu_temp) + L"°C" : L"",
                 state_word(cpu) + L" · " +
                     (ncores ? std::format(L"{} cores", static_cast<int>(*ncores)) : std::format(L"{} threads", s.cores.size())) +
                     std::format(L" · {} processes", procs.size()));
        set_name("cpu", W(jstr(specs, "cpu")));
        draw_cores(s.cores);

        // GPU
        const auto gpu = rate("gpu");
        std::wstring gchip = gpu_temp ? fmt0(*gpu_temp) + L"°C" : L"";
        if (auto fan = jopt(g0, "fan"); fan && !gchip.empty()) gchip += L" · fan " + fmt0(*fan) + L"%";
        std::wstring gfoot = state_word(gpu.value_or(0));
        if (auto used = jopt(g0, "mem_used")) gfoot += L" · " + W(orbit::fmt_bytes(*used * 1024 * 1024)) + L" VRAM";
        {   // its name: the card the readings come from, else the first one Windows lists
            std::string gname = g0.is_object() ? jstr(g0, "name") : std::string();
            if ((gname.empty() || gname == "NVIDIA graphics") && !specs.value("gpus", Json::array()).empty() && specs["gpus"][0].is_string())
                gname = specs["gpus"][0].get<std::string>();
            static const std::wregex marks(LR"(\s*\((R|TM|r|tm)\))"), vendor(LR"(^(NVIDIA|AMD|Intel)\s+)");
            const std::wstring full = std::regex_replace(W(gname), marks, L"");
            set_name("gpu", std::regex_replace(full, vendor, L""), full);   // ("GeForce RTX 4090" fits beside the chip)
        }
        const auto watts = jopt(g0, "power");
        set_card("gpu", gpu ? fmt0(*gpu) : L"—", gpu ? L"%" : L"", gchip, gfoot, watts ? std::format(L"{:.0f} W", *watts) : L"");
        draw_area("gpu", minute["gpu"], 100, kGpu, false);

        // memory
        const double pct = jnum(s.mem, "pct");
        const auto swap = rate("swap");
        set_card("memory", fmt0(pct), L"%", pct < 75 ? L"Pressure normal" : pct < 90 ? L"Pressure high" : L"Pressure critical",
                 W(orbit::fmt_bytes(jnum(s.mem, "used"))) + (swap ? L" · " + fmt0(*swap) + L"% swap" : L""),
                 L"of " + W(orbit::fmt_bytes(jnum(s.mem, "total"))));
        draw_area("memory", minute["mem"], 100, kMem, true);

        // the battery (a laptop) or the disk
        if (!battery.is_null()) {
            const bool plugged = battery.value("plugged", true), charging = battery.value("charging", false);
            const auto left = jopt(battery, "secs_left");
            std::wstring when;
            if (left && *left > 0) {
                const long long sl = static_cast<long long>(*left);
                when = std::format(L"{}:{:02} left", sl / 3600, sl % 3600 / 60);
            } else if (charging) {
                when = L"charging";
            }
            set_card("disk", fmt0(jnum(battery, "pct")), L"%", charging ? L"Charging" : plugged ? L"Plugged in" : L"On battery",
                     std::wstring(plugged ? L"Plugged in" : L"On battery") + (when.empty() ? L"" : L", " + when));
            retitle("disk", L"\xE83F", L"BATTERY");
            draw_area("disk", minute["battery"], 100, kBattery, true);
        } else {
            const auto busy = rate("disk_busy");
            const double rd = rate("disk_read").value_or(0), wr = rate("disk_write").value_or(0);
            const auto [num, unit] = split_rate(rd + wr);
            set_card("disk", num, unit, busy ? fmt0((std::min)(100.0, *busy)) + L"% busy" : L"",
                     L"Read " + fmt_rate(rd) + L" · Write " + fmt_rate(wr));
            double top = 1024.0 * 1024;
            for (double v : minute["io"])
                if (std::isfinite(v)) top = (std::max)(top, v);
            draw_area("disk", minute["io"], top * 1.15, kDisk, true);
        }

        // free space on the system drive
        if (sys) {
            set_card("free", W(orbit::commas(static_cast<std::int64_t>(std::nearbyint(jnum(*sys, "free") / (1024.0 * 1024 * 1024))))), L"GB",
                     gb(jnum(*sys, "total")), gb(jnum(*sys, "used")) + L" used · " + fmt0(jnum(*sys, "pct")) + L"%",
                     W(jstr(*sys, "letter")));
            draw_bar("free", jnum(*sys, "pct") / 100, kFree);
        }

        // network
        const auto [dn, dunit] = split_rate(rate("net_down").value_or(0));
        set_card("net", dn, dunit, W(jstr(net, "name")), L"Upload " + fmt_rate(rate("net_up")), W(jstr(net, "ip")));
        {
            double top = 64.0 * 1024;
            for (const char* k : {"net", "up"})
                for (double v : minute[k])
                    if (std::isfinite(v)) top = (std::max)(top, v);
            auto chart = chart_of("net");
            chart.Children().Clear();
            draw_area_into(chart, minute["net"], top * 1.15, kNet, true);
            draw_area_into(chart, minute["up"], top * 1.15, kPower, false, false);
        }

        // the power plan
        fill_power();
    }

    // the hardware's name beside a card's title (the processor, the graphics card); the whole of it
    // in a tooltip when it doesn't fit
    void set_name(const std::string& key, const std::wstring& name, const std::wstring& full = L"") {
        auto t = part<Controls::TextBlock>(card.at(key), L"Name");
        if (std::wstring_view(t.Text()) == name) return;
        t.Text(hstring(name));
        const std::wstring tip = full.empty() ? name : full;
        Controls::ToolTipService::SetToolTip(t, tip.empty() ? nullptr : box_value(hstring(tip)));
    }
    void retitle(const std::string& key, const wchar_t* glyph, const wchar_t* title) {
        auto c = card.at(key);
        auto icon = part<Controls::FontIcon>(c, L"Icon");
        if (icon.Glyph() != glyph) icon.Glyph(glyph);
        auto row = icon.Parent().as<Controls::Panel>();
        auto t = row.Children().GetAt(1).as<Controls::TextBlock>();
        if (t.Text() != title) t.Text(title);
    }

    void fill_power() {
        static const std::map<std::string, std::pair<std::wstring, std::wstring>> short_name = {
            {"a1841308-3541-4fab-bc81-f71556f20b4a", {L"Saver", L""}},
            {"381b4222-f694-41f0-9685-ff5bb260df2e", {L"Balanced", L""}},
            {"8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c", {L"Best", L"performance"}},
            {"e9a42b02-d5df-448d-aa00-03f14749eb61", {L"Ultimate", L"performance"}}};
        const std::string active = jstr(plans, "active");
        auto it = short_name.find(active);
        const std::wstring big = it != short_name.end() ? it->second.first : jstr(plans, "name").empty() ? L"…" : W(jstr(plans, "name"));
        set_card("power", big, it != short_name.end() ? it->second.second : L"",
                 !battery.is_null() && !battery.value("plugged", true) ? L"On battery" : L"Plugged in", L"Managed by Windows");
        static const std::pair<const wchar_t*, const char*> pills[] = {{L"Saver", "a1841308-3541-4fab-bc81-f71556f20b4a"},
                                                                       {L"Balanced", "381b4222-f694-41f0-9685-ff5bb260df2e"},
                                                                       {L"Best", "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c"}};
        const Json have = plans.is_object() && plans.contains("plans") ? plans["plans"] : Json::object();
        if (plan_pills.Children().Size() == 0)
            for (auto [label, guid] : pills) {
                Controls::Primitives::ToggleButton b;
                b.Content(box_value(hstring(label)));
                b.CornerRadius(CornerRadiusHelper::FromUniformRadius(14));
                b.Padding(ThicknessHelper::FromLengths(12, 3, 12, 4));
                b.FontSize(12);
                const std::string g = guid;
                b.Click([this, g](winrt::Windows::Foundation::IInspectable const& sender, auto&&) {
                    sender.as<Controls::Primitives::ToggleButton>().IsChecked(jstr(plans, "active") == g);   // (chosen once Windows switched)
                    choose_plan(g);
                });
                plan_pills.Children().Append(b);
            }
        for (size_t i = 0; i < std::size(pills); ++i) {
            auto b = plan_pills.Children().GetAt(static_cast<uint32_t>(i)).as<Controls::Primitives::ToggleButton>();
            const bool on = active == pills[i].second, there = have.contains(pills[i].second);
            if (b.IsChecked().Value() != on) b.IsChecked(on);
            b.IsEnabled(there && !on);
            Controls::ToolTipService::SetToolTip(b, box_value(hstring(on ? L"The plan Windows uses now"
                                                                         : there ? L"Switch Windows to this power plan"
                                                                                 : L"This PC doesn't have this plan")));
        }
    }

    // Switches Windows' power plan (only from the user's click on a pill).
    void choose_plan(const std::string& guid) {
        std::weak_ptr<Impl> weak = weak_from_this();
        std::thread([weak, guid, ui = ui] {
            const bool ok = mon::set_power_plan(guid);
            Json now = mon::power_plans();
            ui.TryEnqueue([weak, ok, now] {
                auto self = weak.lock();
                if (!self) return;
                self->plans = now;
                self->fill_power();
                if (self->host.status)
                    self->host.status(ok ? L"Power plan: " + W(jstr(now, "name")) + L"." : L"Windows didn't switch the power plan.");
            });
        }).detach();
    }

    // ---------------------------------------------------------------- drawing
    Media::Brush line_brush() const {   // the theme's faint stroke (from a card, so it follows the theme)
        return card.at("cpu").BorderBrush();
    }

    void draw_cores(const std::vector<double>& vals) {
        auto chart = chart_of("cpu");
        const double w = chart.ActualWidth(), h = chart.ActualHeight();
        if (vals.empty() || w <= 0 || h <= 0) return;
        Controls::Canvas canvas = chart.Children().Size() ? chart.Children().GetAt(0).try_as<Controls::Canvas>() : nullptr;
        if (!canvas) {
            chart.Children().Clear();
            canvas = Controls::Canvas();
            chart.Children().Append(canvas);
        }
        const size_t n = vals.size();
        const double step = w / n, bw = (std::max)(1.0, step - (std::max)(1.0, (std::min)(4.0, step * 0.18)));
        while (canvas.Children().Size() < n) {
            Shapes::Rectangle r;
            r.RadiusX(1);
            r.RadiusY(1);
            canvas.Children().Append(r);
        }
        while (canvas.Children().Size() > n) canvas.Children().RemoveAtEnd();
        const auto busy = brush(kCpu), calm = brush(kCpu, 90);
        for (size_t i = 0; i < n; ++i) {
            auto r = canvas.Children().GetAt(static_cast<uint32_t>(i)).as<Shapes::Rectangle>();
            const double bh = (std::max)(2.0, h * (std::min)(1.0, vals[i] / 60.0));
            r.Width(bw);
            r.Height(bh);
            Controls::Canvas::SetLeft(r, i * step);
            Controls::Canvas::SetTop(r, h - bh);
            r.Fill(vals[i] >= 12 ? busy : calm);
        }
    }

    void draw_area(const std::string& key, const std::vector<double>& vals, double top, std::uint32_t colour, bool fill) {
        auto chart = chart_of(key);
        chart.Children().Clear();
        draw_area_into(chart, vals, top, colour, fill);
    }

    // A line over the last 60 s (newest at the right), filled below when `fill`.
    static void draw_area_into(Controls::Grid const& chart, const std::vector<double>& vals, double top, std::uint32_t colour, bool fill,
                               bool solid = true) {
        const double w = chart.ActualWidth(), h = chart.ActualHeight();
        if (vals.size() < 2 || w <= 0 || h <= 0 || top <= 0) return;
        Controls::Canvas canvas;
        Shapes::Polyline line;
        Media::PointCollection pts, area;
        const double step = w / 59.0, x0 = w - step * static_cast<double>(vals.size() - 1);
        bool started = false;
        for (size_t i = 0; i < vals.size(); ++i) {
            if (!std::isfinite(vals[i])) continue;
            const float x = static_cast<float>(x0 + step * static_cast<double>(i));
            const float y = static_cast<float>(h - 2 - (h - 4) * (std::min)(1.0, (std::max)(0.0, vals[i] / top)));
            if (!started) area.Append({x, static_cast<float>(h)});
            started = true;
            pts.Append({x, y});
            area.Append({x, y});
        }
        if (pts.Size() < 2) return;
        if (fill) {
            area.Append({pts.GetAt(pts.Size() - 1).X, static_cast<float>(h)});
            Shapes::Polygon poly;
            poly.Points(area);
            poly.Fill(brush(colour, 46));
            canvas.Children().Append(poly);
        }
        line.Points(pts);
        line.Stroke(brush(colour));
        line.StrokeThickness(solid ? 1.8 : 1.4);
        line.StrokeLineJoin(Media::PenLineJoin::Round);
        if (!solid) {
            Media::DoubleCollection dash;
            dash.Append(3);
            dash.Append(2);
            line.StrokeDashArray(dash);
        }
        canvas.Children().Append(line);
        chart.Children().Append(canvas);
    }

    void draw_bar(const std::string& key, double frac, std::uint32_t colour) {
        auto chart = chart_of(key);
        if (chart.Children().Size() == 0) {
            auto g = load(std::format(LR"(<Grid {} Height='10' VerticalAlignment='Bottom' Margin='0,0,0,4'>
  <Border CornerRadius='5' Background='{{ThemeResource ControlFillColorTertiaryBrush}}'/>
  <Border x:Name='Fill' CornerRadius='5' HorizontalAlignment='Left'/>
</Grid>)",
                                      kNs));
            chart.Children().Append(g);
            g.SizeChanged([this, key](auto&&, auto&&) { draw_bar_now(key); });
        }
        bar_frac[key] = frac;
        bar_colour[key] = colour;
        draw_bar_now(key);
    }
    std::map<std::string, double> bar_frac;
    std::map<std::string, std::uint32_t> bar_colour;
    void draw_bar_now(const std::string& key) {
        auto chart = chart_of(key);
        if (chart.Children().Size() == 0) return;
        auto g = chart.Children().GetAt(0).as<FrameworkElement>();
        auto f = part<Controls::Border>(g, L"Fill");
        const double w = g.ActualWidth();
        if (w <= 0) return;
        f.Width((std::max)(10.0, w * (std::min)(1.0, bar_frac[key])));
        f.Background(brush(bar_colour[key]));
    }

    // The history: the last 60 s (the page's own readings), hour or day (the saved minutes).
    void draw_history() {
        if (!hist_chart) return;
        std::vector<double> t;
        std::vector<std::vector<double>> v(st::History::kN);
        const double now = wall_now();
        double span_s = 60;
        if (span == L"minute") {
            const char* keys[] = {"cpu", "mem", "gpu", "cpu_temp", "gpu_temp"};
            const size_t n = minute["cpu"].size();
            for (size_t i = 0; i < n; ++i) t.push_back(now - static_cast<double>(n - 1 - i));
            for (size_t k = 0; k < st::History::kN; ++k) {
                v[k] = minute[keys[k]];
                v[k].resize(n, std::nan(""));
            }
        } else {
            span_s = span == L"hour" ? 3600 : 86400;
            for (const auto& p : history.since(now - span_s)) {
                t.push_back(p.t + 30);
                for (size_t k = 0; k < st::History::kN; ++k) v[k].push_back(p.v[k]);
            }
        }
        plot(hist_chart, t, {{v[0], kCpu}, {v[1], kMem}, {v[2], kGpu}}, now - span_s, now, 0, 100, {0, 50, 100}, L"%",
             span == L"minute" ? 1.5 : 90);
        plot(temp_chart, t, {{v[3], kCpuTemp}, {v[4], kGpuTemp}}, now - span_s, now, 20, 100, {20, 60, 100}, L"°",
             span == L"minute" ? 1.5 : 90);
    }

    // Lines over time; a gap longer than `gap` seconds breaks a line. Grid lines at `ticks`.
    void plot(Controls::Grid const& chart, const std::vector<double>& t, std::vector<std::pair<std::vector<double>, std::uint32_t>> series,
              double t0, double t1, double lo, double hi, std::initializer_list<double> ticks, const wchar_t* unit, double gap) {
        chart.Children().Clear();
        const double w = chart.ActualWidth(), h = chart.ActualHeight();
        if (w <= 0 || h <= 0) return;
        const double left = 34;
        Controls::Canvas canvas;
        for (double tk : ticks) {
            const double y = h - (tk - lo) / (hi - lo) * h;
            Shapes::Line l;
            l.X1(left);
            l.X2(w);
            l.Y1(y);
            l.Y2(y);
            l.Stroke(line_brush());
            l.StrokeThickness(1);
            canvas.Children().Append(l);
            auto label = load(std::format(L"<TextBlock {} FontSize='11' Text='{}{}' Foreground='{{ThemeResource TextFillColorTertiaryBrush}}'/>",
                                          kNs, static_cast<int>(tk), unit));
            Controls::Canvas::SetLeft(label, 0);
            Controls::Canvas::SetTop(label, (std::max)(-2.0, (std::min)(y - 8, h - 14)));
            canvas.Children().Append(label);
        }
        const double pw = w - left;
        for (auto& [vals, colour] : series) {
            Media::PointCollection pts;
            double last_t = -1e18;
            auto flush = [&] {
                if (pts.Size() >= 2) {
                    Shapes::Polyline line;
                    line.Points(pts);
                    line.Stroke(brush(colour));
                    line.StrokeThickness(1.6);
                    line.StrokeLineJoin(Media::PenLineJoin::Round);
                    canvas.Children().Append(line);
                } else if (pts.Size() == 1) {
                    Shapes::Ellipse dot;
                    dot.Width(3);
                    dot.Height(3);
                    dot.Fill(brush(colour));
                    Controls::Canvas::SetLeft(dot, pts.GetAt(0).X - 1.5);
                    Controls::Canvas::SetTop(dot, pts.GetAt(0).Y - 1.5);
                    canvas.Children().Append(dot);
                }
                pts = Media::PointCollection();
            };
            for (size_t i = 0; i < t.size() && i < vals.size(); ++i) {
                if (!std::isfinite(vals[i])) {
                    flush();
                    continue;
                }
                if (t[i] - last_t > gap) flush();
                last_t = t[i];
                const double x = left + pw * (std::clamp)((t[i] - t0) / (t1 - t0), 0.0, 1.0);
                const double y = h - (std::clamp)((vals[i] - lo) / (hi - lo), 0.0, 1.0) * (h - 2) - 1;
                pts.Append({static_cast<float>(x), static_cast<float>(y)});
            }
            flush();
        }
        if (t.empty()) {
            auto note = load(std::format(L"<TextBlock {} FontSize='12' Text='{}' Foreground='{{ThemeResource TextFillColorTertiaryBrush}}'/>", kNs,
                                         span == L"minute" ? L"Reading…" : L"Orbit keeps a point a minute while it runs: the chart fills as it goes."));
            Controls::Canvas::SetLeft(note, left + 8);
            Controls::Canvas::SetTop(note, h / 2 - 9);
            canvas.Children().Append(note);
        }
        chart.Children().Append(canvas);
    }

    // ---------------------------------------------------------------- the program table
    void fill_table() {
        if (!rows_panel) return;
        const std::wstring q = orbit::fs::py_lower(std::wstring(search.Text()));
        shown_rows.clear();
        for (const auto& r : procs) {
            if (!q.empty() && orbit::fs::py_lower(r.label).find(q) == std::wstring::npos && orbit::fs::py_lower(r.exe).find(q) == std::wstring::npos &&
                q != std::to_wstring(r.pid))
                continue;
            shown_rows.push_back(r);
        }
        auto key = [&](const ProcRow& r) -> double {
            return sort == "cpu" ? r.cpu : sort == "io" ? r.io : sort == "gpu" ? r.gpu : sort == "thr" ? r.threads : sort == "pid" ? r.pid : static_cast<double>(r.mem);
        };
        std::stable_sort(shown_rows.begin(), shown_rows.end(), [&](const ProcRow& a, const ProcRow& b) {
            if (sort == "name") {
                const auto la = orbit::fs::py_lower(a.label), lb = orbit::fs::py_lower(b.label);
                return desc ? lb < la : la < lb;
            }
            const double ka = key(a), kb = key(b);
            if (ka != kb) return desc ? ka > kb : ka < kb;
            return desc ? a.mem > b.mem : a.mem < b.mem;
        });
        procs_head.Text(hstring(std::format(L"PROGRAMS ({})", shown_rows.size())));
        const size_t total = shown_rows.size();
        if (!all_rows && shown_rows.size() > kTopRows) shown_rows.resize(kTopRows);   // (the busiest by the chosen column)
        show_all.Visibility(total > kTopRows ? Visibility::Visible : Visibility::Collapsed);
        show_all.Content(box_value(hstring(all_rows ? std::wstring(L"Show the top 50") : std::format(L"Show all {} programs", total))));
        while (row_ui.size() < shown_rows.size()) row_ui.push_back(make_row(row_ui.size()));
        auto kids = rows_panel.Children();
        while (kids.Size() > shown_rows.size()) kids.RemoveAtEnd();
        while (kids.Size() < shown_rows.size()) kids.Append(row_ui[kids.Size()].root);
        for (size_t i = 0; i < shown_rows.size(); ++i) fill_row(row_ui[i], shown_rows[i]);
        if (shown_rows.empty() && !q.empty()) procs_head.Text(L"PROGRAMS (none match)");
    }

    RowUi make_row(size_t index) {
        RowUi u;
        u.root = load(std::format(LR"(<Grid {} Height='34' Padding='10,0,10,0' ColumnSpacing='10' Background='Transparent' CornerRadius='6'>
  <Border x:Name='NoIco' Width='18' Height='18' CornerRadius='4' VerticalAlignment='Center' Background='{{ThemeResource ControlFillColorTertiaryBrush}}'/>
  <Image x:Name='Ico' Width='20' Height='20' VerticalAlignment='Center'/>
  <TextBlock x:Name='Name' Grid.Column='1' VerticalAlignment='Center' TextTrimming='CharacterEllipsis'/>
  <Grid Grid.Column='2' ColumnSpacing='8'>
    <Grid.ColumnDefinitions><ColumnDefinition Width='56'/><ColumnDefinition Width='*'/></Grid.ColumnDefinitions>
    <Border Height='5' CornerRadius='2.5' VerticalAlignment='Center' Background='{{ThemeResource ControlFillColorTertiaryBrush}}'/>
    <Border x:Name='Bar' Height='5' Width='0' CornerRadius='2.5' HorizontalAlignment='Left' VerticalAlignment='Center'
        Background='{{ThemeResource TextFillColorSecondaryBrush}}'/>
    <TextBlock x:Name='Cpu' Grid.Column='1' HorizontalAlignment='Right' VerticalAlignment='Center'/>
  </Grid>
  <TextBlock x:Name='Mem' Grid.Column='3' HorizontalAlignment='Right' VerticalAlignment='Center'/>
  <TextBlock x:Name='Disk' Grid.Column='4' HorizontalAlignment='Right' VerticalAlignment='Center' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
  <TextBlock x:Name='Gpu' Grid.Column='5' HorizontalAlignment='Right' VerticalAlignment='Center' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
  <TextBlock x:Name='Thr' Grid.Column='6' HorizontalAlignment='Right' VerticalAlignment='Center' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
  <TextBlock x:Name='Pid' Grid.Column='7' HorizontalAlignment='Right' VerticalAlignment='Center' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
  <Button x:Name='More' Grid.Column='8' Style='{{StaticResource SubtleButtonStyle}}' Padding='6,4' HorizontalAlignment='Right'
      ToolTipService.ToolTip='More'>
    <FontIcon FontSize='14' Glyph='&#xE712;'/>
  </Button>
</Grid>)",
                                  kNs))
                     .as<Controls::Grid>();
        columns(u.root);
        u.icon = part<Controls::Image>(u.root, L"Ico");
        u.name = part<Controls::TextBlock>(u.root, L"Name");
        u.cpu = part<Controls::TextBlock>(u.root, L"Cpu");
        u.mem = part<Controls::TextBlock>(u.root, L"Mem");
        u.disk = part<Controls::TextBlock>(u.root, L"Disk");
        u.gpu = part<Controls::TextBlock>(u.root, L"Gpu");
        u.thr = part<Controls::TextBlock>(u.root, L"Thr");
        u.pid = part<Controls::TextBlock>(u.root, L"Pid");
        u.bar = part<FrameworkElement>(u.root, L"Bar");
        u.no_icon = part<FrameworkElement>(u.root, L"NoIco");
        // the row's menu (on the … button, and on a right-click)
        Controls::MenuFlyout menu;
        Controls::MenuFlyoutItem open, end;
        open.Text(L"Open file location");
        Controls::FontIcon oi;
        oi.Glyph(L"\xE838");
        open.Icon(oi);
        end.Text(L"End task");
        Controls::FontIcon ei;
        ei.Glyph(L"\xE711");
        end.Icon(ei);
        open.Click([this, index](auto&&, auto&&) {
            if (index < shown_rows.size()) open_location(shown_rows[index]);
        });
        end.Click([this, index](auto&&, auto&&) {
            if (index < shown_rows.size()) end_task(shown_rows[index]);
        });
        menu.Items().Append(open);
        menu.Items().Append(end);
        menu.Opening([this, index, open](auto&&, auto&&) {
            open.IsEnabled(index < shown_rows.size() && !shown_rows[index].path.empty());
        });
        part<Controls::Button>(u.root, L"More").Flyout(menu);
        u.root.ContextFlyout(menu);
        return u;
    }

    void fill_row(RowUi& u, const ProcRow& r) {
        const std::wstring texts[7] = {r.label,
                                       r.cpu >= 0.05 ? std::format(L"{:.1f}%", r.cpu) : L"0%",
                                       W(orbit::fmt_bytes(static_cast<double>(r.mem))),
                                       r.io >= 1 ? fmt_rate(r.io) : L"—",
                                       r.gpu >= 0.5 ? fmt0(r.gpu) + L"%" : L"—",
                                       std::to_wstring(r.threads),
                                       std::to_wstring(r.pid)};
        Controls::TextBlock blocks[7] = {u.name, u.cpu, u.mem, u.disk, u.gpu, u.thr, u.pid};
        for (int i = 0; i < 7; ++i)
            if (u.shown[i] != texts[i]) {
                u.shown[i] = texts[i];
                blocks[i].Text(hstring(texts[i]));
            }
        u.bar.Width((std::min)(1.0, r.cpu / 25.0) * 56);
        if (u.icon_path != r.path) {
            u.icon_path = r.path;
            auto img = icon_for(r.path);
            u.icon.Source(img);
            u.no_icon.Visibility(img ? Visibility::Collapsed : Visibility::Visible);
        }
    }

    Media::ImageSource icon_for(const std::wstring& path) {
        if (path.empty()) return nullptr;
        if (auto it = icon_cache.find(path); it != icon_cache.end()) return it->second;
        Media::ImageSource out{nullptr};
        std::vector<std::uint8_t> px;
        {
            std::lock_guard g(sam->icon_mu);
            if (auto it = sam->icon_px.find(path); it != sam->icon_px.end()) px = it->second;
        }
        if (px.size() == 24 * 24 * 4) {
            Media::Imaging::WriteableBitmap bmp(24, 24);
            auto buf = bmp.PixelBuffer();
            std::memcpy(buf.data(), px.data(), px.size());
            buf.Length(static_cast<uint32_t>(px.size()));
            bmp.Invalidate();
            out = bmp;
        }
        icon_cache.emplace(path, out);
        return out;
    }

    void open_location(const ProcRow& r) {
        if (r.path.empty()) return;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(r.path.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
            CoTaskMemFree(pidl);
        }
    }

    void end_task(const ProcRow& r) {
        if (!host.confirm) return;
        const std::uint32_t pid = r.pid;
        const std::wstring name = r.label, exe = r.exe;
        std::weak_ptr<Impl> weak = weak_from_this();
        host.confirm(L"End " + name + L"?",
                     L"Orbit stops " + exe + L" (process " + std::to_wstring(pid) + L") straight away. Anything unsaved in it is lost.",
                     L"End task", [weak, pid, name] {
                         auto self = weak.lock();
                         if (!self) return;
                         bool ok = false;
                         if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
                             ok = TerminateProcess(h, 1) != FALSE;
                             CloseHandle(h);
                         }
                         if (self->host.status)
                             self->host.status(ok ? L"Ended " + name + L"."
                                                  : L"Windows didn't let Orbit end " + name + L" (it may need administrator rights).");
                     });
    }
};

// ============================================================================================
StatusPage::StatusPage(Host host, const Json& settings) : d_(std::make_shared<Impl>(std::move(host), settings)) {
    d_->build();
    d_->start();
}

StatusPage::~StatusPage() { d_->halt(); }

FrameworkElement StatusPage::root() const { return d_->view; }

void StatusPage::set_active(bool on) { d_->set_active(on); }

size_t StatusPage::alert_count() const { return d_->alerts.active().size(); }

std::optional<std::array<double, 3>> StatusPage::sun(UIElement const& space) const {
    auto spot = d_->sun_spot;
    if (!spot || !d_->view) return std::nullopt;
    const double w = spot.ActualWidth(), h = spot.ActualHeight();
    if (w <= 0 || h <= 0 || d_->view.Visibility() != Visibility::Visible) return std::nullopt;
    // the spot inside the scrolling area, whole?
    const auto in_view = spot.TransformToVisual(d_->view).TransformPoint({0, 0});
    if (in_view.Y < 0 || in_view.Y + h > d_->view.ActualHeight() || in_view.X < 0 || in_view.X + w > d_->view.ActualWidth()) return std::nullopt;
    const auto p = spot.TransformToVisual(space).TransformPoint({0, 0});
    return std::array<double, 3>{p.X + w / 2, p.Y + h / 2, (std::min)(w, h) / 2};
}

}  // namespace orbit::app
