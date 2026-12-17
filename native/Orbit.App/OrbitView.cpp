// The Orbit view's words and pointer: see OrbitView.h. Placed every frame from where the render
// thread says the planets are (PlanetHost::orbit_frame).
#include "pch.h"
#include "OrbitView.h"

#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>

#include <algorithm>
#include <cmath>
#include <format>

#include "IconMotion.h"
#include "ShellData.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace Media = winrt::Microsoft::UI::Xaml::Media;
namespace Shapes = winrt::Microsoft::UI::Xaml::Shapes;
namespace R = orbit::render;

namespace orbit::app {
namespace {

constexpr wchar_t kNs[] =
    L"xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'";

FrameworkElement load(const std::wstring& xaml) { return Markup::XamlReader::Load(hstring(xaml)).as<FrameworkElement>(); }

Windows::UI::Color tone(float h) {   // the page is always dark here: Windows' dark-theme status colours
    return h >= 0.8f ? Windows::UI::Color{255, 0x6c, 0xcb, 0x5f} : h >= 0.5f ? Windows::UI::Color{255, 0xfc, 0xe1, 0x00} : Windows::UI::Color{255, 0xff, 0x99, 0xa4};
}

}  // namespace

OrbitView::OrbitView(std::function<void(int)> open, std::function<void()> replay)
    : open_(std::move(open)), replay_(std::move(replay)) {
    root_ = Controls::Grid();
    root_.Background(Media::SolidColorBrush(Windows::UI::Color{0, 0, 0, 0}));   // (takes the pointer)
    canvas_ = Controls::Canvas();
    canvas_.IsHitTestVisible(false);
    root_.Children().Append(canvas_);
    header_ = load(std::format(LR"(<StackPanel {} HorizontalAlignment='Center' VerticalAlignment='Top' Margin='24,30,24,0' Spacing='8' IsHitTestVisible='False'>
  <TextBlock Text="Your PC's orbit" FontSize='26' FontWeight='SemiBold' HorizontalAlignment='Center' Foreground='{{ThemeResource TextFillColorPrimaryBrush}}'/>
  <TextBlock Text='A planet drifts out and dims when its area needs you. Point at one to see why, click to go there.'
      FontSize='13' TextWrapping='Wrap' TextAlignment='Center' MaxWidth='560' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
</StackPanel>)",
                               kNs));
    root_.Children().Append(header_);
    {
        // the welcome film again: a small play button in the corner
        Controls::Button again;
        again.HorizontalAlignment(HorizontalAlignment::Right);
        again.VerticalAlignment(VerticalAlignment::Top);
        again.Margin({0, 22, 22, 0});
        again.Padding({9, 9, 9, 9});
        if (auto st = Application::Current().Resources().TryLookup(box_value(L"SubtleButtonStyle"))) again.Style(st.as<Style>());
        Controls::FontIcon play;
        play.Glyph(L"\xE768");   // (Play)
        play.FontSize(15);
        again.Content(play);
        Controls::ToolTipService::SetToolTip(again, box_value(L"Watch the welcome film again"));
        Automation::AutomationProperties::SetName(again, L"Watch the welcome film again");
        motion::on_hover(again, play, motion::Kind::Pop);
        again.Click([this](auto&&, auto&&) {
            if (replay_) replay_();
        });
        root_.Children().Append(again);
    }
    for (int i = 0; i < R::kOrbitBodies; ++i) {
        names_[i] = load(std::format(L"<TextBlock {} FontFamily='Cascadia Mono, Consolas' FontSize='11' FontWeight='SemiBold' "
                                     L"CharacterSpacing='60' Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>",
                                     kNs))
                        .as<Controls::TextBlock>();
        std::wstring upper(kSections[static_cast<size_t>(i)].name);
        for (auto& c : upper) c = static_cast<wchar_t>(std::towupper(c));
        names_[i].Text(hstring(upper));
        canvas_.Children().Append(names_[i]);
        Shapes::Path ring;
        ring.StrokeThickness(2.2);
        ring.StrokeStartLineCap(Media::PenLineCap::Round);
        ring.StrokeEndLineCap(Media::PenLineCap::Round);
        ring.Visibility(Visibility::Collapsed);
        rings_[i] = ring;
        canvas_.Children().Append(ring);
    }
    focus_ = load(std::format(LR"(<StackPanel {} Spacing='4' Width='360' Opacity='0'>
  <TextBlock x:Name='Name' FontWeight='SemiBold' HorizontalAlignment='Center' Foreground='{{ThemeResource TextFillColorPrimaryBrush}}'/>
  <TextBlock x:Name='About' FontSize='13' TextWrapping='Wrap' TextAlignment='Center' HorizontalAlignment='Center'
      Foreground='{{ThemeResource TextFillColorSecondaryBrush}}'/>
  <TextBlock x:Name='Health' FontSize='12' FontWeight='SemiBold' HorizontalAlignment='Center' TextAlignment='Center' TextWrapping='Wrap'/>
  <TextBlock x:Name='Go' Text='Click to open' FontFamily='Cascadia Mono, Consolas' FontSize='11' FontWeight='SemiBold' HorizontalAlignment='Center'
      Margin='0,2,0,0' Foreground='{{ThemeResource TextFillColorTertiaryBrush}}'/>
</StackPanel>)",
                              kNs))
                 .as<Controls::StackPanel>();
    f_name_ = focus_.FindName(L"Name").as<Controls::TextBlock>();
    f_about_ = focus_.FindName(L"About").as<Controls::TextBlock>();
    f_health_ = focus_.FindName(L"Health").as<Controls::TextBlock>();
    f_go_ = focus_.FindName(L"Go").as<Controls::TextBlock>();
    canvas_.Children().Append(focus_);

    root_.PointerMoved([this](auto&&, Input::PointerRoutedEventArgs const& e) {
        const auto p = e.GetCurrentPoint(root_).Position();
        inside_ = true;
        px_ = p.X;
        py_ = p.Y;
        hover(hit(p.X, p.Y));
    });
    root_.PointerExited([this](auto&&, auto&&) {
        inside_ = false;
        hover(-1);
    });
    root_.PointerCanceled([this](auto&&, auto&&) {
        inside_ = false;
        hover(-1);
    });
    root_.Tapped([this](auto&&, Input::TappedRoutedEventArgs const& e) {
        const auto p = e.GetPosition(root_);
        const int i = hit(p.X, p.Y);
        if (i >= 0 && open_) open_(i);
    });
}

OrbitView::~OrbitView() { set_active(false); }

void OrbitView::set_planets(PlanetHost* planets) {
    planets_ = planets;
    if (planets_) planets_->set_orbit_health(health_);
}

void OrbitView::set_active(bool on) {
    if (on == active_) return;
    active_ = on;
    if (on) {
        rendering_ = Media::CompositionTarget::Rendering([this](auto&&, auto&&) { frame(); });
    } else {
        Media::CompositionTarget::Rendering(rendering_);
        hover(-1);
    }
}

void OrbitView::set_health(const std::array<float, R::kOrbitBodies>& h, const std::array<std::wstring, R::kOrbitBodies>& lines) {
    health_ = h;
    lines_ = lines;
    focus_shown_ = -2;   // (the focus panel's words again)
    if (planets_) planets_->set_orbit_health(h);
}

// The nearest (front) planet under the pointer, within a quarter of its size round it.
int OrbitView::hit(double x, double y) const {
    if (!last_.on) return -1;
    int best = -1;
    float best_depth = -2;
    for (int i = 0; i < R::kOrbitBodies; ++i) {
        const auto& b = last_.layout.bodies[i];
        const double dx = x - b.x, dy = y - b.y, rr = b.r * 1.25;
        if (dx * dx + dy * dy <= rr * rr && b.depth > best_depth) best = i, best_depth = b.depth;
    }
    return best;
}

void OrbitView::hover(int body) {
    if (body == hover_) return;
    hover_ = body;
    if (planets_) planets_->set_orbit_hover(body);
}

void OrbitView::frame() {
    if (!planets_) return;
    last_ = planets_->orbit_frame();
    if (!last_.on) return;
    if (inside_ && hover_ < 0) hover(hit(px_, py_));   // (a planet drifting under a still pointer stops there too)
    const float z = last_.zoom;
    const float k = z * z * (3 - 2 * z);   // smoothstep
    const auto& L = last_.layout;
    header_.Opacity(k < 0.5f ? 1.0 - 2.0 * k : 0.0);
    for (int i = 0; i < R::kOrbitBodies; ++i) {
        const auto& b = L.bodies[i];
        const bool chosen = i == last_.focus && k > 0.02f;
        auto t = names_[i];
        const double a = chosen ? 0.0 : 1.0 - k;
        t.Opacity(a < 0.05 ? 0.0 : a);
        Controls::Canvas::SetLeft(t, b.x - t.ActualWidth() / 2);
        Controls::Canvas::SetTop(t, b.y + b.r + 14);
        // its health: a thin arc round it, from the top, as far round as it is healthy
        auto ring = rings_[i];
        const float h = health_[i];
        if (h < 0) {
            ring.Visibility(Visibility::Collapsed);
            continue;
        }
        ring.Visibility(Visibility::Visible);
        const double rr = b.r * 1.22, sweep = 2 * 3.14159265 * (std::max)(0.04f, (std::min)(h, 0.999f));
        Media::PathGeometry geo;
        Media::PathFigure fig;
        fig.StartPoint({static_cast<float>(b.x), static_cast<float>(b.y - rr)});
        Media::ArcSegment arc;
        arc.Point({static_cast<float>(b.x + rr * std::sin(sweep)), static_cast<float>(b.y - rr * std::cos(sweep))});
        arc.Size({static_cast<float>(rr), static_cast<float>(rr)});
        arc.SweepDirection(Media::SweepDirection::Clockwise);
        arc.IsLargeArc(sweep > 3.14159265);
        fig.Segments().Append(arc);
        fig.IsClosed(false);
        geo.Figures().Append(fig);
        ring.Data(geo);
        ring.Stroke(Media::SolidColorBrush(tone(h)));
        ring.Opacity(0.85);
    }
    // the chosen planet: its name, what it holds, how it is doing, "Click to open"
    const int f = last_.focus;
    if (f >= 0 && f < R::kOrbitBodies && k > 0.02f) {
        if (focus_shown_ != f) {
            focus_shown_ = f;
            f_name_.Text(hstring(kSections[static_cast<size_t>(f)].name));
            f_about_.Text(hstring(kSections[static_cast<size_t>(f)].summary));
            const bool has = health_[f] >= 0 && !lines_[f].empty();
            f_health_.Text(hstring(has ? lines_[f] : L""));
            f_health_.Visibility(has ? Visibility::Visible : Visibility::Collapsed);
            if (has) f_health_.Foreground(Media::SolidColorBrush(tone(health_[f])));
        }
        const auto& b = L.bodies[f];
        f_name_.FontSize(15 + 10 * k);
        focus_.Opacity(k);
        const double w = focus_.Width();
        double left = b.x - w / 2;
        left = std::clamp(left, 8.0, (std::max)(8.0, root_.ActualWidth() - w - 8));
        Controls::Canvas::SetLeft(focus_, left);
        Controls::Canvas::SetTop(focus_, b.y + b.r + 18 + 10 * k);
    } else {
        focus_.Opacity(0);
    }
}

}  // namespace orbit::app
