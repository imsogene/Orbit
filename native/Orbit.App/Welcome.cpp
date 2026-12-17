#include "pch.h"
#include "Welcome.h"

#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <vector>

#include "PlanetHost.h"
#include "ShellData.h"
#include "orbit/render/orbit_view.h"
#include "orbit/render/planets.h"

namespace orbit::app {

using namespace winrt::Microsoft::UI::Xaml;
namespace Controls = winrt::Microsoft::UI::Xaml::Controls;
namespace Media = winrt::Microsoft::UI::Xaml::Media;
namespace Shapes = winrt::Microsoft::UI::Xaml::Shapes;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::Numerics::float3;
using winrt::Windows::UI::Color;

namespace {

// ---- timing ---------------------------------------------------------------------------------

constexpr double kOpen = 5.6;        // the lone star and the Milky Way
constexpr double kScene = 6.4;       // each planet
constexpr int kScenes = 6;
constexpr double kFinale = kOpen + kScenes * kScene;   // every planet into orbit
constexpr double kBeginAt = kFinale + 5.4;             // Begin shows
constexpr double kFlyIn = 1.3, kFlyOut = 1.1;          // a planet arriving and leaving
constexpr double kLand = 1.5;                          // Earth gliding to its page
constexpr double kFade = 0.45;                         // then the film fading away

double scene_start(int i) { return kOpen + i * kScene; }

double clamp01(double x) { return std::clamp(x, 0.0, 1.0); }
double smooth(double x) {
    x = clamp01(x);
    return x * x * (3 - 2 * x);
}
double ease_out(double x) {
    x = clamp01(x);
    return 1 - (1 - x) * (1 - x) * (1 - x);
}
double ease_in(double x) {
    x = clamp01(x);
    return x * x * x;
}
double ease_in_out(double x) {
    x = clamp01(x);
    return x < 0.5 ? 4 * x * x * x : 1 - std::pow(-2 * x + 2, 3) / 2;
}
double back_out(double x) {   // overshoots a little, then settles
    x = clamp01(x);
    const double c1 = 1.70158, c3 = c1 + 1;
    return 1 + c3 * std::pow(x - 1, 3) + c1 * std::pow(x - 1, 2);
}
double bump(double x) {   // 0 -> 1 -> 0
    if (x <= 0 || x >= 1) return 0;
    const double s = std::sin(std::numbers::pi * x);
    return s * s;
}
double lerp(double a, double b, double k) { return a + (b - a) * k; }
// A steady pseudo-random number in [0, 1) for item k (the same every run).
double rnd(int k, int salt) {
    std::uint32_t h = static_cast<std::uint32_t>(k) * 747796405u + static_cast<std::uint32_t>(salt) * 2891336453u + 12345u;
    h ^= h >> 16;
    h *= 2246822519u;
    h ^= h >> 13;
    h *= 3266489917u;
    h ^= h >> 16;
    return (h & 0xFFFFFF) / 16777216.0;
}

bool animations_on() {
    try {
        return winrt::Windows::UI::ViewManagement::UISettings().AnimationsEnabled();
    } catch (...) {
        return true;
    }
}

Color rgb(Rgb8 c, double a = 1.0) {
    return winrt::Microsoft::UI::ColorHelper::FromArgb(static_cast<std::uint8_t>(std::clamp(a, 0.0, 1.0) * 255 + 0.5), c.r, c.g, c.b);
}
Color mix(Rgb8 a, Rgb8 b, double k, double alpha = 1.0) {
    return rgb({static_cast<std::uint8_t>(lerp(a.r, b.r, k) + 0.5), static_cast<std::uint8_t>(lerp(a.g, b.g, k) + 0.5),
                static_cast<std::uint8_t>(lerp(a.b, b.b, k) + 0.5)},
               alpha);
}
constexpr Rgb8 kWhite{0xf4, 0xf6, 0xfb}, kSoft{0xb9, 0xc1, 0xce}, kFaint{0x7d, 0x86, 0x94};

// ---- what each scene says -------------------------------------------------------------------

struct Chip {
    const wchar_t* glyph;
    const wchar_t* label;
};
struct SceneText {
    const wchar_t* planet;   // renderer id
    const wchar_t* title;
    const wchar_t* line;
    std::vector<Chip> chips;
};

const std::array<SceneText, kScenes>& scenes() {
    static const std::array<SceneText, kScenes> s{{
        {L"ocean", L"Clean", L"Temp files, caches, old installers and project leftovers, swept away in one go.",
         {{L"\xE74D", L"Cleanup"}, {L"\xE8B7", L"Purge"}, {L"\xE896", L"Installers"}}},
        {L"rust", L"Apps", L"Remove what you don't use, keep the rest up to date, and choose what starts with Windows.",
         {{L"\xE738", L"Uninstall"}, {L"\xE895", L"Updates"}, {L"\xE7E8", L"Startup"}, {L"\xE8AB", L"Move"}}},
        {L"ice", L"Drivers", L"Newer drivers from Windows Update, Intel, NVIDIA and AMD, with a restore point first.",
         {{L"\xE895", L"Windows Update"}, {L"\xE73E", L"Intel"}, {L"\xE73E", L"NVIDIA"}, {L"\xE73E", L"AMD"}}},
        {L"moon", L"Optimize", L"See what fills your drives, clear registry leftovers, tune up Windows and time a shutdown.",
         {{L"\xE721", L"Analyze"}, {L"\xE8A5", L"Registry"}, {L"\xE90F", L"Maintenance"}, {L"\xE7E8", L"Shutdown"}}},
        {L"io", L"Insights", L"Why it crashed, what slows your startup, who used your camera, and how your hardware is holding up.",
         {{L"\xE7BA", L"Crashes"}, {L"\xE823", L"Boot"}, {L"\xE722", L"Privacy"}, {L"\xE95E", L"Health"}}},
        {L"sun", L"Status", L"Your PC, live. This is it right now:", {}},
    }};
    return s;
}

Rgb8 tint_of(std::wstring_view planet) {
    for (const auto& p : kAboutPlanets)
        if (p.planet == planet) return p.colour;
    return kWhite;
}

constexpr const wchar_t* kOpenLines[2] = {L"Every PC is a small world.", L"Here's what Orbit does for yours."};
constexpr const wchar_t* kTrust = L"Nothing is changed or removed without your OK, and most of it can be undone.";

// ---- where things are -----------------------------------------------------------------------

struct Body {
    std::wstring id;
    double x = 0, y = 0, r = 0, dim = 0, depth = 1;
};
struct Frame {
    std::vector<Body> bodies;
    double sky = 0, pan_x = 0, pan_y = 0, warp = 0, cx = 0, cy = 0;
    double hero_x = 0, hero_y = 0, hero = 0, flare = 0;
    double hole_x = 0, hole_y = 0, shadow = 0;
};

// A planet's resting place in its scene, its size, and which side the words go.
struct Anchor {
    double x, y, r;
    bool right;   // the planet is on the right (the words on the left)
    bool narrow;  // a narrow window: the planet above, the words below
};
Anchor anchor(int i, double W, double H) {
    Anchor a{};
    a.narrow = W < 860;
    a.right = i % 2 == 0;
    if (a.narrow) {
        a.x = W * 0.5;
        a.y = H * 0.30;
        a.r = 0.16 * (std::min)(W, H);
    } else {
        a.x = a.right ? W * 0.70 : W * 0.30;
        a.y = H * 0.5 + 8;
        a.r = (std::min)(0.25 * (std::min)(W, H), 0.2 * W);
    }
    if (i == 5) a.r *= 1.12;   // (the Sun)
    return a;
}

// The finale's orbit: in the space above the words at the bottom.
struct FinaleArea {
    double top, height, words_top;
};
FinaleArea finale_area(double H) {
    const double words = (std::max)(190.0, H * 0.27);
    return {40.0, (std::max)(120.0, H - words - 40.0), H - words};
}
orbit::render::OrbitLayout finale_layout(double t, double W, double H) {
    const FinaleArea fa = finale_area(H);
    std::array<float, orbit::render::kOrbitBodies> health;
    health.fill(-1.f);
    const float angle = 0.4f + static_cast<float>((std::max)(0.0, t - kFinale)) * orbit::render::kOrbitSpeed;
    auto L = orbit::render::orbit_layout(static_cast<float>(W), static_cast<float>(fa.height), angle, health);
    const float dy = static_cast<float>(fa.top + fa.height * 0.5) - L.hole_y;
    L.hole_y += dy;
    for (auto& b : L.bodies) b.y += dy;
    return L;
}

// Where everything is at time t (layout pixels), before any landing.
Frame frame_at(double t, double W, double H) {
    Frame f;
    f.cx = W * 0.5;
    f.cy = H * 0.5;
    f.hole_x = f.cx;   // (the Milky Way is laid out round this point, hole or not)
    f.hole_y = f.cy;
    // the sky: dark until the lone star has flared, then the Milky Way opens up
    f.sky = smooth((t - 3.0) / 2.2);
    f.hero_x = W * 0.5;
    f.hero_y = H * 0.40;
    f.hero = smooth(t / 0.9) * (1 - smooth((t - 4.3) / 1.2));
    f.flare = bump((t - 2.0) / 1.9);
    // the flight: a slow drift, a push at each new planet; the stars stream past at each push
    f.pan_x = t * 5.0;
    f.pan_y = t * 1.5;
    for (int i = 0; i <= kScenes; ++i) {
        const double s = i < kScenes ? scene_start(i) : kFinale;
        const double u = (t - s) / kFlyIn;
        f.pan_x += 240 * smooth(u);
        f.pan_y += 50 * smooth(u);
        f.warp += (i == 0 ? 0.28 : 0.20) * bump(u);
    }
    // the planets, one scene at a time
    for (int i = 0; i < kScenes; ++i) {
        const double s = scene_start(i);
        const double next = i + 1 < kScenes ? scene_start(i + 1) : kFinale;
        if (t < s || t > next + kFlyOut) continue;
        if (i == kScenes - 1 && t > kFinale) continue;   // (the Sun goes into orbit with the rest)
        const Anchor a = anchor(i, W, H);
        Body b;
        b.id = scenes()[static_cast<size_t>(i)].planet;
        if (t < next) {
            const double e = ease_out((t - s) / kFlyIn);
            if (i == kScenes - 1) {
                // the Sun rises from below
                b.x = a.x;
                b.y = lerp(H + a.r * 1.3, a.y, e);
                b.r = a.r;
                b.dim = 0.6 * (1 - e);
            } else {
                const double k = 0.05 + 0.95 * e;   // far away and small, then here
                b.x = f.cx + (a.x - f.cx) * k;
                b.y = f.cy + (a.y - f.cy) * k;
                b.r = a.r * k;
                b.dim = 0.85 * (1 - e);
            }
        } else {
            // it rushes past the view and away
            const double e = ease_in((t - next) / kFlyOut);
            const double k = 1 + 2.4 * e;
            const double side = a.narrow ? (i % 2 == 0 ? 1 : -1) : (a.right ? 1 : -1);
            b.x = f.cx + (a.x - f.cx) * k + side * W * 0.35 * e;
            b.y = f.cy + (a.y - f.cy) * k;
            b.r = a.r * k;
            b.dim = 0.75 * e;
        }
        f.bodies.push_back(b);
    }
    // the finale: the six fall into orbit round the hole as it forms
    if (t >= kFinale) {
        const double ft = t - kFinale;
        const auto L = finale_layout(t, W, H);
        const Anchor sun = anchor(kScenes - 1, W, H);
        for (int k = 0; k < orbit::render::kOrbitBodies; ++k) {
            const auto& o = L.bodies[static_cast<size_t>(k)];
            const double e = ease_out((ft - 0.12 * k) / 1.7);
            Body b;
            b.id = orbit::render::kOrbitPlanetIds[static_cast<size_t>(k)];
            b.depth = o.depth;
            double sx, sy, sr;
            if (k == kScenes - 1) {
                sx = sun.x;
                sy = sun.y;
                sr = sun.r;
            } else {
                // from beyond the edge, on its own side of the hole
                const double dx = o.x - L.hole_x, dy = o.y - L.hole_y;
                const double len = (std::max)(1.0, std::hypot(dx, dy));
                const double reach = (std::max)(W, H) * 0.75;
                sx = L.hole_x + dx / len * reach;
                sy = L.hole_y + dy / len * reach;
                sr = o.r * 2.2;
            }
            b.x = lerp(sx, o.x, e);
            b.y = lerp(sy, o.y, e);
            b.r = lerp(sr, o.r, e);
            b.dim = k == kScenes - 1 ? 0.0 : 0.8 * (1 - e);
            f.bodies.push_back(b);
        }
        f.hole_x = L.hole_x;
        f.hole_y = L.hole_y;
        f.shadow = L.shadow * ease_in_out((ft - 0.4) / 1.5);
    }
    return f;
}

// ---- small drawing helpers --------------------------------------------------------------------

void place(UIElement const& e, double x, double y) {
    Controls::Canvas::SetLeft(e, x);
    Controls::Canvas::SetTop(e, y);
}
void show(UIElement const& e, bool on) {
    const auto v = on ? Visibility::Visible : Visibility::Collapsed;
    if (e.Visibility() != v) e.Visibility(v);
}
// An arc of a circle (degrees, clockwise from the right; 0 sweep: nothing).
struct Arc {
    Shapes::Path path;
    Media::PathFigure figure;
    Media::ArcSegment segment;
};
Arc make_arc(Color c, double thickness) {
    Arc a;
    a.segment.SweepDirection(Media::SweepDirection::Clockwise);
    a.figure.Segments().Append(a.segment);
    a.figure.IsClosed(false);
    Media::PathGeometry g;
    g.Figures().Append(a.figure);
    a.path.Data(g);
    a.path.Stroke(Media::SolidColorBrush(c));
    a.path.StrokeThickness(thickness);
    a.path.StrokeStartLineCap(Media::PenLineCap::Round);
    a.path.StrokeEndLineCap(Media::PenLineCap::Round);
    a.path.IsHitTestVisible(false);
    return a;
}
void set_arc(Arc& a, double cx, double cy, double r, double from_deg, double sweep_deg) {
    sweep_deg = std::clamp(sweep_deg, 0.0, 359.9);
    const double a0 = from_deg * std::numbers::pi / 180, a1 = (from_deg + sweep_deg) * std::numbers::pi / 180;
    a.figure.StartPoint({static_cast<float>(cx + r * std::cos(a0)), static_cast<float>(cy + r * std::sin(a0))});
    a.segment.Point({static_cast<float>(cx + r * std::cos(a1)), static_cast<float>(cy + r * std::sin(a1))});
    a.segment.Size({static_cast<float>(r), static_cast<float>(r)});
    a.segment.IsLargeArc(sweep_deg > 180);
    show(a.path, sweep_deg > 0.05);
}

Controls::FontIcon icon(const wchar_t* glyph, double size, Color c) {
    Controls::FontIcon i;
    i.Glyph(glyph);
    i.FontSize(size);
    i.Foreground(Media::SolidColorBrush(c));
    i.IsHitTestVisible(false);
    return i;
}

Controls::TextBlock text(std::wstring const& s, double size, Rgb8 c, bool strong = false) {
    Controls::TextBlock t;
    t.Text(winrt::hstring(s));
    t.FontSize(size);
    t.Foreground(Media::SolidColorBrush(rgb(c)));
    if (strong) t.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    t.IsHitTestVisible(false);
    return t;
}

// Words that write themselves in: one run per word, each with its own brush.
struct Words {
    Controls::TextBlock block;
    std::vector<Media::SolidColorBrush> brushes;
};
Words words(std::wstring const& s, double size) {
    Words w;
    w.block.FontSize(size);
    w.block.TextWrapping(TextWrapping::Wrap);
    w.block.IsHitTestVisible(false);
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find_first_of(L" \n", at);
        if (end == std::wstring::npos) end = s.size();
        if (end > at) {
            winrt::Microsoft::UI::Xaml::Documents::Run run;
            run.Text(winrt::hstring(s.substr(at, end - at)));
            Media::SolidColorBrush brush(rgb(kWhite, 0));
            run.Foreground(brush);
            w.block.Inlines().Append(run);
            w.brushes.push_back(brush);
        }
        if (end >= s.size()) break;
        if (s[end] == L'\n') {
            w.block.Inlines().Append(winrt::Microsoft::UI::Xaml::Documents::LineBreak());
        } else {
            winrt::Microsoft::UI::Xaml::Documents::Run space;
            space.Text(L" ");
            w.block.Inlines().Append(space);
        }
        at = end + 1;
    }
    return w;
}
// Each word comes in in the planet's colour and settles to `final` (start: when the first begins).
void write_in(Words& w, double t, double start, Rgb8 tint, Rgb8 final, double step = 0.07) {
    for (size_t k = 0; k < w.brushes.size(); ++k) {
        const double u = t - start - static_cast<double>(k) * step;
        const double a = smooth(u / 0.35);
        const double settle = smooth((u - 0.25) / 0.6);
        w.brushes[k].Color(mix(tint, final, settle, a));
    }
}

// A title whose letters land one by one, and catch the light as a glint runs along them.
struct Title {
    Controls::StackPanel panel;
    std::vector<Controls::TextBlock> letters;
    std::vector<Media::SolidColorBrush> brushes;
};
Title title(std::wstring const& s, double size) {
    Title t;
    t.panel.Orientation(Controls::Orientation::Horizontal);
    t.panel.IsHitTestVisible(false);
    for (wchar_t c : s) {
        auto tb = text(std::wstring(1, c), size, kWhite, true);
        Media::SolidColorBrush b(rgb(kWhite, 0));
        tb.Foreground(b);
        tb.Margin({0, 0, size * 0.03, 0});
        t.panel.Children().Append(tb);
        t.letters.push_back(tb);
        t.brushes.push_back(b);
    }
    return t;
}
void land_title(Title& ti, double t, double start, Rgb8 tint) {
    const double n = static_cast<double>(ti.letters.size());
    for (size_t k = 0; k < ti.letters.size(); ++k) {
        const double u = (t - start - static_cast<double>(k) * 0.055) / 0.5;
        const double a = smooth(u);
        const double s = 1.45 - 0.45 * back_out(u);
        auto& L = ti.letters[k];
        L.CenterPoint({static_cast<float>(L.ActualWidth() / 2), static_cast<float>(L.ActualHeight() * 0.6), 0});
        L.Scale({static_cast<float>(s), static_cast<float>(s), 1});
        L.Translation({static_cast<float>((static_cast<double>(k) - n / 2) * (1 - a) * 14), static_cast<float>((1 - a) * 22), 0});
        // the glint: a band of the planet's light running along the letters once they're down
        const double g = (t - start - n * 0.055 - 0.5) / 0.9 * (n + 4) - 2;
        const double glow = std::exp(-std::pow((static_cast<double>(k) - g) / 1.1, 2));
        ti.brushes[k].Color(mix(kWhite, {static_cast<std::uint8_t>(lerp(tint.r, 255, 0.45)), static_cast<std::uint8_t>(lerp(tint.g, 255, 0.45)),
                                         static_cast<std::uint8_t>(lerp(tint.b, 255, 0.45))},
                                glow, a));
    }
}

Controls::Border chip(Chip const& c, Rgb8 tint) {
    Controls::Border b;
    b.CornerRadius({14, 14, 14, 14});
    b.Padding({11, 5, 13, 5});
    b.Background(Media::SolidColorBrush(rgb(tint, 0.16)));
    b.BorderBrush(Media::SolidColorBrush(rgb(tint, 0.55)));
    b.BorderThickness({1, 1, 1, 1});
    b.IsHitTestVisible(false);
    Controls::StackPanel row;
    row.Orientation(Controls::Orientation::Horizontal);
    row.Spacing(7);
    auto i = icon(c.glyph, 13, rgb(tint));
    i.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(i);
    auto l = text(c.label, 13, kWhite);
    l.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(l);
    b.Child(row);
    return b;
}

// A tile, a node or a badge round a planet: a rounded square or circle with a glyph.
Controls::Border tile(const wchar_t* glyph, double size, double corner, Color fill, Color stroke, Color fg, double glyph_size) {
    Controls::Border b;
    b.Width(size);
    b.Height(size);
    b.CornerRadius({corner, corner, corner, corner});
    b.Background(Media::SolidColorBrush(fill));
    b.BorderBrush(Media::SolidColorBrush(stroke));
    b.BorderThickness({1, 1, 1, 1});
    b.IsHitTestVisible(false);
    auto i = icon(glyph, glyph_size, fg);
    i.HorizontalAlignment(HorizontalAlignment::Center);
    i.VerticalAlignment(VerticalAlignment::Center);
    b.Child(i);
    return b;
}
// A four-point glint: two soft bars of light crossing over a bright core.
Controls::Grid glint(double size, Rgb8 c) {
    Controls::Grid g;
    g.Width(size);
    g.Height(size);
    g.IsHitTestVisible(false);
    for (int k = 0; k < 2; ++k) {
        Media::LinearGradientBrush b;
        b.StartPoint(k == 0 ? winrt::Windows::Foundation::Point{0, 0.5f} : winrt::Windows::Foundation::Point{0.5f, 0});
        b.EndPoint(k == 0 ? winrt::Windows::Foundation::Point{1, 0.5f} : winrt::Windows::Foundation::Point{0.5f, 1});
        const double stops[5][2] = {{0, 0}, {0.3, 0.25}, {0.5, 1}, {0.7, 0.25}, {1, 0}};
        for (auto [o, a] : stops) {
            Media::GradientStop st;
            st.Offset(o);
            st.Color(rgb(c, a));
            b.GradientStops().Append(st);
        }
        Shapes::Rectangle bar;
        bar.Width(k == 0 ? size : 2.2);
        bar.Height(k == 0 ? 2.2 : size);
        bar.RadiusX(1.1);
        bar.RadiusY(1.1);
        bar.Fill(b);
        bar.HorizontalAlignment(HorizontalAlignment::Center);
        bar.VerticalAlignment(VerticalAlignment::Center);
        g.Children().Append(bar);
    }
    Media::RadialGradientBrush halo;
    for (auto [o, a] : {std::pair{0.0, 0.9}, std::pair{0.35, 0.35}, std::pair{1.0, 0.0}}) {
        Media::GradientStop st;
        st.Offset(o);
        st.Color(rgb(c, a));
        halo.GradientStops().Append(st);
    }
    Shapes::Ellipse core;
    core.Width(size * 0.34);
    core.Height(size * 0.34);
    core.Fill(halo);
    core.HorizontalAlignment(HorizontalAlignment::Center);
    core.VerticalAlignment(VerticalAlignment::Center);
    g.Children().Append(core);
    return g;
}

// Size and pop: scale about the element's middle.
void pop(UIElement const& e, double size_x, double size_y, double s) {
    e.CenterPoint({static_cast<float>(size_x / 2), static_cast<float>(size_y / 2), 0});
    e.Scale({static_cast<float>(s), static_cast<float>(s), 1});
}

// The processor's use since the last call (0..100), and memory in use (0..100).
struct Gauges {
    ULONGLONG idle = 0, total = 0;
    double cpu = -1, mem = -1;
    void sample() {
        FILETIME fi, fk, fu;
        if (::GetSystemTimes(&fi, &fk, &fu)) {
            auto v = [](FILETIME f) { return (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
            const ULONGLONG i = v(fi), t = v(fk) + v(fu);   // (kernel time includes idle)
            if (total && t > total) cpu = std::clamp(100.0 * (1.0 - static_cast<double>(i - idle) / static_cast<double>(t - total)), 0.0, 100.0);
            idle = i;
            total = t;
        }
        MEMORYSTATUSEX m{sizeof m};
        if (::GlobalMemoryStatusEx(&m)) mem = static_cast<double>(m.dwMemoryLoad);
    }
};

}  // namespace

// ---- the film -------------------------------------------------------------------------------

struct WelcomeFilm::Impl {
    Controls::Grid host{nullptr};
    std::filesystem::path maps;
    Hooks hooks;
    bool still = !animations_on();

    Controls::Grid root;
    Controls::SwapChainPanel panel;
    Controls::Canvas fx, words_layer;
    std::unique_ptr<PlanetHost> planets;
    winrt::event_token tick_token{};
    bool ticking = false;

    // The clock both threads read (the render thread draws from it too).
    mutable std::mutex m;
    std::chrono::steady_clock::time_point base = std::chrono::steady_clock::now();
    double offset = 0;
    bool held = false;
    double held_t = 0;
    // landing
    bool land_on = false;
    double land_at = 0;
    Frame land_from;           // where everything was when it began
    WelcomeFilm::Landing land_to;
    double land_spin = -1;     // the page Earth's turn: the film's Earth arrives turned just as far
    bool landed = false, done = false, tinted = false;

    // the cold open's lines, the scenes' words, the finale's
    std::array<Words, 2> open_lines;
    struct Card {
        Controls::StackPanel panel;
        Title title;
        Shapes::Rectangle bar;
        Words line;
        Controls::StackPanel chips;
        std::vector<Controls::Border> chip_items;
        Rgb8 tint{};
    };
    std::vector<Card> cards;
    // the Sun's gauges
    struct Gauge {
        Controls::Grid box;
        Arc track, value;
        Controls::TextBlock number, label;
        double shown = 0;
    };
    std::array<Gauge, 2> gauges;
    Shapes::Polyline pulse;
    Gauges sampler;
    double sampled_at = -1;
    // finale
    Controls::StackPanel finale;
    Controls::Image mark;
    Title finale_title;
    Words finale_poem, finale_trust;
    Controls::Button begin;

    // the shows round the planets
    struct Speck {
        Shapes::Ellipse dot;
        double a0, speed, rf, size;
    };
    std::vector<Speck> specks;
    std::array<Arc, 3> swirl;
    Controls::Grid sparkle{nullptr};
    std::vector<Controls::Border> app_tiles;
    std::vector<Controls::Border> app_badges;
    std::vector<Controls::Border> nodes, ticks;
    std::vector<Shapes::Line> wires;
    std::vector<Controls::TextBlock> node_labels;
    Arc clock_ring;
    std::vector<Shapes::Line> clock_marks;
    Shapes::Ellipse clock_dot;
    std::vector<Shapes::Rectangle> blocks;
    Shapes::Rectangle beam, beam_line;
    Shapes::Polyline trace;
    Shapes::Ellipse trace_dot, trace_ring;
    Controls::FontIcon magnifier{nullptr};

    // controls
    Controls::Button skip_button, next_button;
    Controls::StackPanel dots;
    std::vector<Controls::Border> dot_items;

    Impl(Controls::Grid const& h, std::filesystem::path mp, Hooks hk) : host(h), maps(std::move(mp)), hooks(std::move(hk)) {}

    // ---- the clock ----
    double now() const {
        std::lock_guard lock(m);
        if (held) return held_t;
        return offset + std::chrono::duration<double>(std::chrono::steady_clock::now() - base).count();
    }
    void seek(double t) {
        {
            std::lock_guard lock(m);
            if (held) {
                held_t = t;
            } else {
                offset = t;
                base = std::chrono::steady_clock::now();
            }
        }
        if (planets) planets->redraw();
    }
    // the moment each part rests (animations off: the film shows these, still)
    static double rest_of(int part) {   // 0..5 scenes, 6 the finale
        return part < kScenes ? scene_start(part) + 4.8 : kBeginAt + 1.0;
    }
    int part_at(double t) const {
        if (t < kOpen) return -1;
        if (t >= kFinale) return kScenes;
        return static_cast<int>((t - kOpen) / kScene);
    }
    void go(int part) {
        if (land_on) return;
        part = std::clamp(part, 0, kScenes);
        seek(still ? rest_of(part) : (part < kScenes ? scene_start(part) : kFinale));
    }

    // ---- the whole scene at time t (layout pixels), landing included ----
    Frame frame(double t, double W, double H) const {
        Frame f;
        bool land;
        double at;
        Frame from;
        WelcomeFilm::Landing to;
        {
            std::lock_guard lock(m);
            land = land_on;
            at = land_at;
            if (land) {
                from = land_from;
                to = land_to;
            }
        }
        if (!land) return frame_at(t, W, H);
        const double g = t - at;
        f = from;
        f.warp = 0;
        f.hero = 0;
        f.sky = from.sky * (1 - smooth(g / 1.3));
        f.shadow = from.shadow * (1 - smooth(g / 0.8));
        f.bodies.clear();
        bool had_earth = false;
        for (const Body& b0 : from.bodies) {
            if (b0.id == L"ocean") {
                had_earth = true;
                continue;
            }
            const double e = ease_in(g / 0.9);
            if (e >= 1) continue;
            Body b = b0;
            b.x = f.cx + (b0.x - f.cx) * (1 + 0.6 * e);
            b.y = f.cy + (b0.y - f.cy) * (1 + 0.6 * e);
            b.r = b0.r * (1 - 0.3 * e);
            b.dim = lerp(b0.dim, 1.0, e);
            f.bodies.push_back(b);
        }
        // Earth glides to where its page will show it
        Body earth;
        earth.id = L"ocean";
        double sx = f.cx, sy = f.cy, sr = 0, sd = 0.8;
        if (had_earth)
            for (const Body& b0 : from.bodies)
                if (b0.id == L"ocean") sx = b0.x, sy = b0.y, sr = b0.r, sd = b0.dim;
        const double e = ease_in_out(g / kLand);
        earth.x = lerp(sx, to.x, e);
        earth.y = lerp(sy, to.y, e);
        earth.r = lerp(sr, to.r, e);
        earth.dim = lerp(sd, 0.0, smooth(g / 0.6));
        earth.depth = 1;
        f.bodies.push_back(earth);
        return f;
    }

    // what the renderer draws (render thread)
    orbit::render::OrbitScene scene(UINT w, UINT h, float scale) const {
        const double s = scale > 0 ? scale : 1.0;
        const double W = w / s, H = h / s;
        const double t = now();
        const Frame f = frame(t, W, H);
        orbit::render::OrbitScene sc;
        sc.clock = static_cast<float>(t);
        {
            // landing: the planets turn as the page's Earth will, so it takes over without a jump
            std::lock_guard lock(m);
            if (land_on && land_spin >= 0) sc.clock = static_cast<float>(land_spin + (t - land_at) - kLand);
        }
        sc.hole_x = static_cast<float>(f.hole_x * s);
        sc.hole_y = static_cast<float>(f.hole_y * s);
        sc.shadow = static_cast<float>(f.shadow * s);
        sc.tilt = orbit::render::kOrbitTilt;
        sc.sky = static_cast<float>(f.sky);
        sc.pan_x = static_cast<float>(f.pan_x * s);
        sc.pan_y = static_cast<float>(f.pan_y * s);
        sc.warp = static_cast<float>(f.warp);
        sc.warp_x = static_cast<float>(f.cx * s);
        sc.warp_y = static_cast<float>(f.cy * s);
        sc.hero_x = static_cast<float>(f.hero_x * s);
        sc.hero_y = static_cast<float>(f.hero_y * s);
        sc.hero = static_cast<float>(f.hero);
        sc.hero_flare = static_cast<float>(f.flare);
        std::vector<Body> order = f.bodies;
        std::stable_sort(order.begin(), order.end(), [](const Body& a, const Body& b) { return a.depth < b.depth; });
        for (const Body& b : order) {
            if (b.r < 0.5) continue;
            sc.bodies.push_back({b.id, static_cast<float>(b.x * s), static_cast<float>(b.y * s), static_cast<float>(b.r * s),
                                 static_cast<float>(std::clamp(b.dim, 0.0, 1.0)), b.depth >= 0});
        }
        return sc;
    }

    // ---- building ----
    void build() {
        root.RequestedTheme(ElementTheme::Dark);
        root.Background(Media::SolidColorBrush(winrt::Microsoft::UI::ColorHelper::FromArgb(255, 6, 6, 9)));
        Controls::Grid::SetRowSpan(root, 99);
        Controls::Grid::SetColumnSpan(root, 99);
        root.IsTabStop(true);
        root.UseSystemFocusVisuals(false);
        root.Children().Append(panel);
        fx.IsHitTestVisible(false);
        words_layer.IsHitTestVisible(false);
        root.Children().Append(fx);
        root.Children().Append(words_layer);

        // the cold open
        for (size_t k = 0; k < 2; ++k) {
            open_lines[k] = words(kOpenLines[k], k == 0 ? 30 : 17);
            open_lines[k].block.TextAlignment(TextAlignment::Center);
            open_lines[k].block.HorizontalTextAlignment(TextAlignment::Center);
            words_layer.Children().Append(open_lines[k].block);
        }
        // a card of words for each planet
        for (size_t i = 0; i < kScenes; ++i) {
            const auto& sc = scenes()[i];
            Card c;
            c.tint = tint_of(sc.planet);
            c.panel.Spacing(14);
            c.panel.IsHitTestVisible(false);
            c.title = title(sc.title, 54);
            c.panel.Children().Append(c.title.panel);
            c.bar.Height(3);
            c.bar.Width(72);
            c.bar.RadiusX(1.5);
            c.bar.RadiusY(1.5);
            c.bar.HorizontalAlignment(HorizontalAlignment::Left);
            c.bar.Fill(Media::SolidColorBrush(rgb(c.tint)));
            c.bar.Margin({2, -6, 0, 2});
            c.panel.Children().Append(c.bar);
            c.line = words(sc.line, 19);
            c.line.block.LineHeight(28);
            c.panel.Children().Append(c.line.block);
            c.chips.Orientation(Controls::Orientation::Horizontal);
            c.chips.Spacing(8);
            c.chips.Margin({0, 6, 0, 0});
            for (const Chip& ch : sc.chips) {
                auto b = chip(ch, c.tint);
                b.Opacity(0);
                c.chips.Children().Append(b);
                c.chip_items.push_back(b);
            }
            c.panel.Children().Append(c.chips);
            if (i == kScenes - 1) build_gauges(c);
            show(c.panel, false);
            words_layer.Children().Append(c.panel);
            cards.push_back(std::move(c));
        }
        build_finale();
        build_shows();
        build_controls();
    }

    void build_gauges(Card& c) {
        Controls::StackPanel row;
        row.Orientation(Controls::Orientation::Horizontal);
        row.Spacing(26);
        row.Margin({0, 4, 0, 0});
        const wchar_t* names[2] = {L"Processor", L"Memory"};
        for (size_t k = 0; k < 2; ++k) {
            Gauge& g = gauges[k];
            g.box.Width(104);
            g.box.Height(118);
            g.track = make_arc(rgb(c.tint, 0.18), 7);
            g.value = make_arc(rgb(c.tint), 7);
            set_arc(g.track, 52, 50, 42, 135, 270);
            set_arc(g.value, 52, 50, 42, 135, 0);
            g.box.Children().Append(g.track.path);
            g.box.Children().Append(g.value.path);
            g.number = text(L"0%", 22, kWhite, true);
            g.number.HorizontalAlignment(HorizontalAlignment::Center);
            g.number.VerticalAlignment(VerticalAlignment::Top);
            g.number.Margin({0, 35, 0, 0});
            g.box.Children().Append(g.number);
            g.label = text(names[k], 13, kSoft);
            g.label.HorizontalAlignment(HorizontalAlignment::Center);
            g.label.VerticalAlignment(VerticalAlignment::Bottom);
            g.box.Children().Append(g.label);
            g.box.Opacity(0);
            row.Children().Append(g.box);
        }
        c.panel.Children().Append(row);
        pulse.Stroke(Media::SolidColorBrush(rgb(c.tint, 0.85)));
        pulse.StrokeThickness(2);
        pulse.StrokeLineJoin(Media::PenLineJoin::Round);
        pulse.Height(40);
        pulse.Width(320);
        pulse.Opacity(0);
        pulse.HorizontalAlignment(HorizontalAlignment::Left);
        c.panel.Children().Append(pulse);
    }

    void build_finale() {
        finale.Spacing(10);
        finale.HorizontalAlignment(HorizontalAlignment::Center);
        Controls::StackPanel head;
        head.Orientation(Controls::Orientation::Horizontal);
        head.Spacing(14);
        head.HorizontalAlignment(HorizontalAlignment::Center);
        mark.Source(Media::Imaging::BitmapImage(winrt::Windows::Foundation::Uri(L"ms-appx:///Assets/OrbitMark.png")));
        mark.Width(46);
        mark.Height(46);
        mark.Opacity(0);
        head.Children().Append(mark);
        finale_title = title(L"Orbit", 44);
        finale_title.panel.VerticalAlignment(VerticalAlignment::Center);
        head.Children().Append(finale_title.panel);
        finale.Children().Append(head);
        finale_poem = words(std::wstring(kAboutTagline), 17);
        finale_poem.block.TextAlignment(TextAlignment::Center);
        finale_poem.block.HorizontalTextAlignment(TextAlignment::Center);
        finale_poem.block.FontStyle(winrt::Windows::UI::Text::FontStyle::Italic);
        finale.Children().Append(finale_poem.block);
        finale_trust = words(kTrust, 13);
        finale_trust.block.TextAlignment(TextAlignment::Center);
        finale_trust.block.HorizontalTextAlignment(TextAlignment::Center);
        finale.Children().Append(finale_trust.block);
        begin.Content(winrt::box_value(L"Begin"));
        begin.Padding({30, 9, 30, 9});
        begin.Margin({0, 6, 0, 0});
        begin.HorizontalAlignment(HorizontalAlignment::Center);
        if (auto st = Application::Current().Resources().TryLookup(winrt::box_value(L"AccentButtonStyle")))
            begin.Style(st.as<Style>());
        begin.Opacity(0);
        begin.IsEnabled(false);
        Controls::ToolTipService::SetToolTip(begin, winrt::box_value(L"Start with Clean: the first place to look"));
        begin.Click([this](auto&&, auto&&) { start_landing(); });
        finale.Children().Append(begin);
        show(finale, false);
        root.Children().Append(finale);   // (above the words layer: Begin takes clicks)
    }

    void build_shows() {
        // Earth: specks of junk circling, then swept into a swirl
        for (int k = 0; k < 30; ++k) {
            Speck s;
            s.a0 = rnd(k, 1) * 2 * std::numbers::pi;
            s.speed = 0.45 + 0.4 * rnd(k, 2);
            s.rf = 1.22 + 0.5 * rnd(k, 3);
            s.size = 2.5 + 4.0 * rnd(k, 4);
            const Rgb8 cols[3] = {{0x8b, 0x91, 0x9c}, {0xa8, 0x93, 0x78}, {0x6f, 0x76, 0x82}};
            s.dot.Width(s.size);
            s.dot.Height(s.size);
            s.dot.Fill(Media::SolidColorBrush(rgb(cols[k % 3])));
            s.dot.IsHitTestVisible(false);
            show(s.dot, false);
            fx.Children().Append(s.dot);
            specks.push_back(s);
        }
        const Rgb8 earth = tint_of(L"ocean");
        for (auto& a : swirl) {
            a = make_arc(rgb(earth, 0.9), 2);
            fx.Children().Append(a.path);
            show(a.path, false);
        }
        sparkle = glint(44, {0xdc, 0xec, 0xff});
        show(sparkle, false);
        fx.Children().Append(sparkle);

        // Mars: app tiles orbiting, some with an update, one leaving
        const wchar_t* apps[8] = {L"\xE774", L"\xE8D6", L"\xE7FC", L"\xE715", L"\xE91B", L"\xE943", L"\xE8BD", L"\xE714"};
        const Rgb8 mars = tint_of(L"rust");
        for (int k = 0; k < 8; ++k) {
            auto t = tile(apps[k], 36, 10, rgb({0xff, 0xff, 0xff}, 0.12), rgb({0xff, 0xff, 0xff}, 0.25), rgb(kWhite), 17);
            show(t, false);
            fx.Children().Append(t);
            app_tiles.push_back(t);
            auto b = tile(L"\xE74A", 16, 8, rgb(mars), rgb(mars), rgb({0x1a, 0x10, 0x0c}), 9);
            show(b, false);
            fx.Children().Append(b);
            app_badges.push_back(b);
        }

        // Uranus: the hardware, checked one by one
        const wchar_t* hw[6] = {L"\xE7F4", L"\xE701", L"\xE767", L"\xE702", L"\xE88E", L"\xE765"};
        const wchar_t* hw_names[6] = {L"Graphics", L"Wi-Fi", L"Audio", L"Bluetooth", L"USB", L"Keyboard"};
        const Rgb8 ice = tint_of(L"ice");
        for (int k = 0; k < 6; ++k) {
            Shapes::Line w;
            w.Stroke(Media::SolidColorBrush(rgb(ice, 0.55)));
            w.StrokeThickness(1.5);
            w.IsHitTestVisible(false);
            show(w, false);
            fx.Children().Append(w);
            wires.push_back(w);
        }
        for (int k = 0; k < 6; ++k) {
            auto n = tile(hw[k], 42, 21, rgb({0x0c, 0x14, 0x1c}, 0.85), rgb(ice, 0.8), rgb(kWhite), 18);
            show(n, false);
            fx.Children().Append(n);
            nodes.push_back(n);
            auto tk = tile(L"\xE73E", 17, 8.5, rgb(ice), rgb(ice), rgb({0x06, 0x1a, 0x1e}), 9);
            show(tk, false);
            fx.Children().Append(tk);
            ticks.push_back(tk);
            auto l = text(hw_names[k], 12, kSoft);
            show(l, false);
            fx.Children().Append(l);
            node_labels.push_back(l);
        }

        // the Moon: a clock ring draws itself; a drive's blocks slot together, then some clear
        const Rgb8 moon = tint_of(L"moon");
        clock_ring = make_arc(rgb(moon, 0.85), 2);
        fx.Children().Append(clock_ring.path);
        show(clock_ring.path, false);
        for (int k = 0; k < 12; ++k) {
            Shapes::Line l;
            l.Stroke(Media::SolidColorBrush(rgb(moon, 0.7)));
            l.StrokeThickness(k % 3 == 0 ? 2.5 : 1.5);
            l.IsHitTestVisible(false);
            show(l, false);
            fx.Children().Append(l);
            clock_marks.push_back(l);
        }
        clock_dot.Width(9);
        clock_dot.Height(9);
        clock_dot.Fill(Media::SolidColorBrush(rgb({0xff, 0xff, 0xff})));
        clock_dot.IsHitTestVisible(false);
        show(clock_dot, false);
        fx.Children().Append(clock_dot);
        for (int k = 0; k < 7; ++k) {
            Shapes::Rectangle r;
            r.RadiusX(3);
            r.RadiusY(3);
            r.Fill(Media::SolidColorBrush(rgb(moon, 0.30 + 0.09 * (k % 4))));
            r.Stroke(Media::SolidColorBrush(rgb(moon, 0.6)));
            r.StrokeThickness(1);
            r.IsHitTestVisible(false);
            show(r, false);
            fx.Children().Append(r);
            blocks.push_back(r);
        }

        // Io: a scanning beam, and a timeline that finds the moment it went wrong
        const Rgb8 io = tint_of(L"io");
        Media::LinearGradientBrush band;
        band.StartPoint({0, 0.5});
        band.EndPoint({1, 0.5});
        for (double a : {0.0, 0.35, 0.0}) {
            Media::GradientStop st;
            st.Color(rgb(io, a));
            st.Offset(a > 0 ? 0.5 : (band.GradientStops().Size() == 0 ? 0.0 : 1.0));
            band.GradientStops().Append(st);
        }
        beam.Fill(band);
        beam.IsHitTestVisible(false);
        show(beam, false);
        fx.Children().Append(beam);
        beam_line.Fill(Media::SolidColorBrush(rgb({0xff, 0xf4, 0xc8}, 0.55)));
        beam_line.Width(1.2);
        beam_line.RadiusX(0.6);
        beam_line.RadiusY(0.6);
        beam_line.IsHitTestVisible(false);
        show(beam_line, false);
        fx.Children().Append(beam_line);
        trace.Stroke(Media::SolidColorBrush(rgb(io, 0.9)));
        trace.StrokeThickness(2);
        trace.StrokeLineJoin(Media::PenLineJoin::Round);
        trace.IsHitTestVisible(false);
        show(trace, false);
        fx.Children().Append(trace);
        const Rgb8 alarm{0xff, 0x6b, 0x6b};
        trace_ring.Stroke(Media::SolidColorBrush(rgb(alarm)));
        trace_ring.StrokeThickness(2);
        trace_ring.IsHitTestVisible(false);
        show(trace_ring, false);
        fx.Children().Append(trace_ring);
        trace_dot.Width(10);
        trace_dot.Height(10);
        trace_dot.Fill(Media::SolidColorBrush(rgb(alarm)));
        trace_dot.IsHitTestVisible(false);
        show(trace_dot, false);
        fx.Children().Append(trace_dot);
        magnifier = icon(L"\xE721", 26, rgb(kWhite));
        show(magnifier, false);
        fx.Children().Append(magnifier);
    }

    void build_controls() {
        skip_button.Content(winrt::box_value(L"Skip"));
        skip_button.HorizontalAlignment(HorizontalAlignment::Right);
        skip_button.VerticalAlignment(VerticalAlignment::Top);
        skip_button.Margin({0, 52, 20, 0});
        skip_button.Padding({16, 6, 16, 6});
        if (auto st = Application::Current().Resources().TryLookup(winrt::box_value(L"SubtleButtonStyle")))
            skip_button.Style(st.as<Style>());
        Controls::ToolTipService::SetToolTip(skip_button, winrt::box_value(L"Skip the welcome and start with Clean (Esc)"));
        skip_button.Click([this](auto&&, auto&&) { start_landing(); });
        root.Children().Append(skip_button);

        next_button.Content(winrt::box_value(L"Next"));
        next_button.HorizontalAlignment(HorizontalAlignment::Right);
        next_button.VerticalAlignment(VerticalAlignment::Bottom);
        next_button.Margin({0, 0, 24, 22});
        next_button.Padding({20, 7, 20, 7});
        Controls::ToolTipService::SetToolTip(next_button, winrt::box_value(L"The next planet (Right arrow)"));
        next_button.Click([this](auto&&, auto&&) { go(part_at(now()) + 1); });
        show(next_button, still);
        root.Children().Append(next_button);

        dots.Orientation(Controls::Orientation::Horizontal);
        dots.Spacing(8);
        dots.HorizontalAlignment(HorizontalAlignment::Center);
        dots.VerticalAlignment(VerticalAlignment::Bottom);
        dots.Margin({0, 0, 0, 30});
        for (int k = 0; k <= kScenes; ++k) {
            const bool fin = k == kScenes;
            const Rgb8 c = fin ? kWhite : tint_of(scenes()[static_cast<size_t>(k)].planet);
            Controls::Border hit;   // (a bigger target than the dot)
            hit.Padding({4, 8, 4, 8});
            hit.Background(Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent()));
            Controls::Border d;
            d.Height(8);
            d.Width(8);
            d.CornerRadius({4, 4, 4, 4});
            d.Background(Media::SolidColorBrush(rgb(c, 0.45)));
            hit.Child(d);
            Controls::ToolTipService::SetToolTip(hit, winrt::box_value(fin ? L"Orbit" : scenes()[static_cast<size_t>(k)].title));
            hit.Tapped([this, k](auto&&, Input::TappedRoutedEventArgs const& e) {
                e.Handled(true);
                go(k);
            });
            dots.Children().Append(hit);
            dot_items.push_back(d);
        }
        root.Children().Append(dots);

        root.KeyDown([this](IInspectable const&, Input::KeyRoutedEventArgs const& e) {
            using winrt::Windows::System::VirtualKey;
            const int part = part_at(now());
            switch (e.Key()) {
                case VirtualKey::Escape: start_landing(); break;
                case VirtualKey::Right:
                case VirtualKey::Space:
                case VirtualKey::PageDown: go(part + 1); break;
                case VirtualKey::Left:
                case VirtualKey::PageUp: {
                    // back to the start of this planet, or (just after it began) the one before
                    const double began = part < 0 ? 0.0 : part < kScenes ? scene_start(part) : kFinale;
                    go(still || now() - began < 1.5 ? part - 1 : part);
                    break;
                }
                case VirtualKey::Enter:
                    if (now() >= kBeginAt || still) start_landing();
                    else go(part + 1);
                    break;
                default: return;
            }
            e.Handled(true);
        });
    }

    // ---- every frame (UI thread) ----
    void tick() {
        const double W = root.ActualWidth(), H = root.ActualHeight();
        if (W <= 0 || H <= 0) return;
        const double t = now();
        bool land;
        double g = 0;
        {
            std::lock_guard lock(m);
            land = land_on;
            if (land) g = t - land_at;
        }
        const Frame f = frame(t, W, H);
        const double ui = land ? 1 - smooth(g / 0.4) : 1.0;   // the words and shows fade as it lands
        words_layer.Opacity(ui);
        fx.Opacity(ui);
        finale.Opacity(ui);
        skip_button.Opacity(ui);
        dots.Opacity(ui);
        next_button.Opacity(ui);

        tick_open(t, W, H);
        for (int i = 0; i < kScenes; ++i) tick_card(i, t, W, H);
        tick_earth(t, f);
        tick_mars(t, f);
        tick_uranus(t, f, W, H);
        tick_moon(t, f, H);
        tick_io(t, f, H);
        tick_sun(t);
        tick_finale(t, W, H);
        // the dots: the one playing is long
        const int part = part_at(t);
        for (int k = 0; k <= kScenes; ++k) {
            auto& d = dot_items[static_cast<size_t>(k)];
            const bool on = k == part;
            d.Width(on ? 22 : 8);
            d.Opacity(on ? 1.0 : (k < part ? 0.75 : 0.45));
        }
        show(skip_button, !land);
        show(dots, t < kBeginAt - 0.6);   // (the finale's words and Begin take the bottom)
        show(next_button, still && !land && part < kScenes);
        if (land) tick_landing(g);
    }

    void tick_open(double t, double W, double H) {
        const double out = 1 - smooth((t - 4.4) / 0.8);
        for (size_t k = 0; k < 2; ++k) {
            auto& w = open_lines[k];
            const bool on = t < 5.4;
            show(w.block, on);
            if (!on) continue;
            const double width = (std::min)(W - 48, 620.0);
            w.block.Width(width);
            place(w.block, (W - width) / 2, H * (k == 0 ? 0.52 : 0.52 + 0.075));
            write_in(w, t, k == 0 ? 0.8 : 2.4, {0xc8, 0xd8, 0xff}, k == 0 ? kWhite : kSoft, 0.12);
            w.block.Opacity(out);
            w.block.Translation({0, static_cast<float>(-12 * (1 - out)), 0});
        }
    }

    void tick_card(int i, double t, double W, double H) {
        Card& c = cards[static_cast<size_t>(i)];
        const double s = scene_start(i);
        const double end = s + kScene;
        const bool on = t > s + 0.6 && t < end;
        show(c.panel, on);
        if (!on) return;
        const Anchor a = anchor(i, W, H);
        // beside the planet and what circles it, never over them
        const double clear = a.r * 1.45 + 28;
        double width = a.narrow ? (std::min)(W - 48, 520.0) : (std::min)(450.0, W * 0.40);
        double x0 = 0;
        if (!a.narrow) {
            x0 = a.right ? (std::max)(40.0, W * 0.07) : (std::max)(W * 0.53, a.x + clear);
            const double room = a.right ? a.x - clear - x0 : W - 32 - x0;
            width = std::clamp(room, 260.0, width);
        }
        c.panel.Width(width);
        const double title_size = a.narrow ? 40 : (W < 1100 ? 46 : 54);
        for (auto& L : c.title.letters) L.FontSize(title_size);
        double x, y;
        const double ph = c.panel.ActualHeight();
        double fit = 1;
        if (a.narrow) {
            y = (std::max)(a.y + a.r + 20, H - ph - 62);
            if (ph > 0 && y + ph > H - 52) fit = (std::max)(0.62, (H - 52 - y) / ph);   // (too tall: a little smaller)
            x = (W - width * fit) / 2;
        } else {
            x = x0;
            y = (H - ph) / 2 + 8;
        }
        place(c.panel, x, y);
        c.panel.CenterPoint({0, 0, 0});
        c.panel.Scale({static_cast<float>(fit), static_cast<float>(fit), 1});
        land_title(c.title, t, s + 0.9, c.tint);
        const double bar = ease_out((t - s - 1.45) / 0.6);
        c.bar.Width(72 * bar + 0.01);
        c.bar.Opacity(bar > 0.01 ? 1.0 : 0.0);
        write_in(c.line, t, s + 1.7, c.tint, kSoft);
        for (size_t k = 0; k < c.chip_items.size(); ++k) {
            auto& ch = c.chip_items[k];
            const double u = (t - s - 2.7 - 0.09 * static_cast<double>(k)) / 0.45;
            ch.Opacity(smooth(u * 1.6));
            pop(ch, ch.ActualWidth(), ch.ActualHeight(), 0.6 + 0.4 * back_out(u));
        }
        // and away, up a little, before the next planet
        const double away = smooth((t - (end - 0.6)) / 0.55);
        c.panel.Opacity(1 - away);
        c.panel.Translation({0, static_cast<float>(-16 * away), 0});
    }

    static const Body* body(const Frame& f, std::wstring_view id) {
        for (const Body& b : f.bodies)
            if (b.id == id) return &b;
        return nullptr;
    }
    // how far into scene i, and whether its show is on
    static bool in_scene(int i, double t, double& u) {
        u = t - scene_start(i);
        return u >= 0 && u < kScene + 0.3;
    }

    void tick_earth(double t, const Frame& f) {
        double u;
        const Body* p = body(f, L"ocean");
        const bool on = in_scene(0, t, u) && p && p->r > 4;
        for (auto& s : specks) show(s.dot, on);
        for (auto& a : swirl) show(a.path, on && u > 3.0 && u < 5.0);
        show(sparkle, on && u > 4.4 && u < 5.3);
        if (!on) return;
        const double R = p->r;
        const double side = anchor(0, root.ActualWidth(), root.ActualHeight()).right ? 1 : -1;
        const double vx = p->x + side * R * 1.25, vy = p->y - R * 1.0;   // the swirl, out beside the planet
        const double tilt = -0.32, ct = std::cos(tilt), st = std::sin(tilt);
        for (size_t k = 0; k < specks.size(); ++k) {
            Speck& s = specks[k];
            const double a = s.a0 + s.speed * u;
            const double ox = std::cos(a) * s.rf * R, oy = std::sin(a) * s.rf * R * 0.30;
            double x = p->x + ox * ct - oy * st, y = p->y + ox * st + oy * ct;
            const bool behind = std::sin(a) < 0;
            double op = smooth((u - 1.0 - 0.02 * static_cast<double>(k)) / 0.5) * (behind ? 0.55 : 1.0);
            if (behind && std::hypot(x - p->x, y - p->y) < R * 0.98) op = 0;
            double size = s.size;
            // swept away: each spirals into the swirl and is gone
            const double e = ease_in((u - 3.3 - 0.035 * static_cast<double>(k)) / 1.1);
            if (e > 0) {
                const double r0 = std::hypot(x - vx, y - vy), a0 = std::atan2(y - vy, x - vx);
                const double r = r0 * (1 - e), ang = a0 + e * 4.5;
                x = vx + r * std::cos(ang);
                y = vy + r * std::sin(ang);
                size *= 1 - 0.7 * e;
                op *= 1 - smooth((e - 0.75) / 0.25);
            }
            s.dot.Width(size);
            s.dot.Height(size);
            s.dot.Opacity(op);
            place(s.dot, x - size / 2, y - size / 2);
        }
        // the swirl: three arcs turning, gathering, then closing to nothing
        const double grow = smooth((u - 3.0) / 0.5) * (1 - smooth((u - 4.4) / 0.4));
        for (size_t k = 0; k < swirl.size(); ++k) {
            const double r = (10 + 8.0 * static_cast<double>(k)) * grow;
            set_arc(swirl[k], vx, vy, (std::max)(0.5, r), u * (260 + 90.0 * static_cast<double>(k)) + 120.0 * static_cast<double>(k), 120 * grow);
            swirl[k].path.Opacity(0.85 - 0.2 * static_cast<double>(k));
        }
        // and a sparkle where it was
        const double sp = bump((u - 4.4) / 0.9);
        place(sparkle, vx - 22, vy - 22);
        pop(sparkle, 44, 44, 0.2 + 1.1 * sp);
        sparkle.Rotation(static_cast<float>(u * 90));
        sparkle.Opacity(sp);
    }

    void tick_mars(double t, const Frame& f) {
        double u;
        const Body* p = body(f, L"rust");
        const bool on = in_scene(1, t, u) && p && p->r > 4;
        for (size_t k = 0; k < app_tiles.size(); ++k) {
            show(app_tiles[k], on);
            show(app_badges[k], on && (k == 1 || k == 4 || k == 6));
        }
        if (!on) return;
        const double R = p->r;
        const double tilt = 0.18, ct = std::cos(tilt), st = std::sin(tilt);
        for (size_t k = 0; k < app_tiles.size(); ++k) {
            auto& tl = app_tiles[k];
            const double a = 2 * std::numbers::pi * static_cast<double>(k) / 8 + u * 0.33;
            const double ox = std::cos(a) * R * 1.34, oy = std::sin(a) * R * 1.34 * 0.36;
            double x = p->x + ox * ct - oy * st, y = p->y + ox * st + oy * ct;
            const bool behind = std::sin(a) < 0;
            const double appear = (u - 1.0 - 0.08 * static_cast<double>(k)) / 0.5;
            double op = smooth(appear * 1.5) * (behind ? 0.45 : 1.0);
            if (behind && std::hypot(x - p->x, y - p->y) < R) op = 0;
            double sc = (0.4 + 0.6 * back_out(appear)) * (behind ? 0.85 : 1.0);
            double rot = 0;
            // an update: the badge pops on, and the tile hops
            const bool upd = k == 1 || k == 4 || k == 6;
            const double ut = u - 2.9 - 0.18 * static_cast<double>(k % 3);
            if (upd) y -= 7 * bump(ut / 0.5);
            // one is uninstalled: it drifts away, turning, and fades
            if (k == 3) {
                const double e = ease_in((u - 4.0) / 1.2);
                x += (x - p->x) * 0.9 * e;
                y += (y - p->y) * 0.9 * e - 20 * e;
                rot = -40 * e;
                op *= 1 - e;
                sc *= 1 - 0.3 * e;
            }
            tl.Opacity(op);
            place(tl, x - 18, y - 18);
            pop(tl, 36, 36, sc);
            tl.Rotation(static_cast<float>(rot));
            auto& b = app_badges[k];
            if (upd) {
                b.Opacity(op * smooth(ut / 0.25));
                place(b, x + 9, y - 25);
                pop(b, 16, 16, 0.3 + 0.7 * back_out(ut / 0.4));
            }
        }
    }

    void tick_uranus(double t, const Frame& f, double W, double H) {
        double u;
        const Body* p = body(f, L"ice");
        const bool on = in_scene(2, t, u) && p && p->r > 4;
        for (size_t k = 0; k < nodes.size(); ++k) {
            show(nodes[k], on);
            show(ticks[k], on);
            show(wires[k], on);
            show(node_labels[k], on);
        }
        if (!on) return;
        const double R = p->r;
        const Anchor an = anchor(2, W, H);
        for (size_t k = 0; k < nodes.size(); ++k) {
            // round the planet, leaving a gap on the words' side
            double deg = an.narrow ? -90.0 + 60.0 * static_cast<double>(k) : -125.0 + 50.0 * static_cast<double>(k);
            if (!an.narrow && !an.right) deg = 180.0 - deg;
            const double a = deg * std::numbers::pi / 180;
            const double rr = R * 1.5;
            const double nx = p->x + std::cos(a) * rr, ny = p->y + std::sin(a) * rr * 0.92;
            const double sx = p->x + std::cos(a) * R * 1.02, sy = p->y + std::sin(a) * R * 1.02 * 0.92;
            const double st = u - 1.3 - 0.24 * static_cast<double>(k);
            const double draw = ease_out(st / 0.35);
            auto& w = wires[k];
            w.X1(sx);
            w.Y1(sy);
            w.X2(lerp(sx, nx, draw));
            w.Y2(lerp(sy, ny, draw));
            w.Opacity(draw > 0 ? 1.0 : 0.0);
            auto& n = nodes[k];
            const double np = (st - 0.3) / 0.45;
            n.Opacity(smooth(np * 1.5));
            place(n, nx - 21, ny - 21);
            pop(n, 42, 42, 0.4 + 0.6 * back_out(np));
            auto& tk = ticks[k];
            const double tp = (st - 0.75) / 0.4;
            tk.Opacity(smooth(tp * 1.5));
            place(tk, nx + 11, ny - 25);
            pop(tk, 17, 17, 0.2 + 0.8 * back_out(tp));
            auto& l = node_labels[k];
            l.Opacity(smooth((st - 0.6) / 0.4) * 0.9);
            place(l, nx - l.ActualWidth() / 2, ny + 24);
        }
    }

    void tick_moon(double t, const Frame& f, double H) {
        double u;
        const Body* p = body(f, L"moon");
        const bool on = in_scene(3, t, u) && p && p->r > 4;
        const bool narrow = root.ActualWidth() < 860;
        show(clock_ring.path, on);
        show(clock_dot, on && u > 2.4);
        for (auto& l : clock_marks) show(l, on);
        for (auto& b : blocks) show(b, on && !narrow);
        if (!on) return;
        const double R = p->r, cr = R * 1.22;
        // the ring draws itself round, the hour marks follow, a light runs round it
        set_arc(clock_ring, p->x, p->y, cr, -90, 360 * ease_in_out((u - 1.2) / 1.2));
        for (size_t k = 0; k < clock_marks.size(); ++k) {
            const double a = (-90 + 30.0 * static_cast<double>(k)) * std::numbers::pi / 180;
            const double r1 = cr + 5, r2 = cr + (k % 3 == 0 ? 14 : 10);
            auto& l = clock_marks[k];
            l.X1(p->x + std::cos(a) * r1);
            l.Y1(p->y + std::sin(a) * r1);
            l.X2(p->x + std::cos(a) * r2);
            l.Y2(p->y + std::sin(a) * r2);
            l.Opacity(smooth((u - 2.0 - 0.04 * static_cast<double>(k)) / 0.3));
        }
        const double da = (-90 + (u - 2.4) * 75) * std::numbers::pi / 180;
        place(clock_dot, p->x + std::cos(da) * cr - 4.5, p->y + std::sin(da) * cr - 4.5);
        clock_dot.Opacity(smooth((u - 2.4) / 0.3));
        if (narrow) return;
        // a drive's blocks slot together under it, then the last two clear away
        const double widths[7] = {0.28, 0.18, 0.14, 0.12, 0.1, 0.1, 0.08};
        const double total = R * 2.3, bh = 18;
        const double by = (std::min)(p->y + cr + 30, H - 110.0);
        double bx = p->x - total / 2;
        for (size_t k = 0; k < blocks.size(); ++k) {
            const double w = total * widths[k] - 3;
            const double e = back_out((u - 2.5 - 0.1 * static_cast<double>(k)) / 0.6);
            const double from_x = (rnd(static_cast<int>(k), 9) - 0.5) * 160, from_y = 60 + rnd(static_cast<int>(k), 10) * 50;
            auto& b = blocks[k];
            b.Width((std::max)(1.0, w));
            b.Height(bh);
            double op = smooth((u - 2.5 - 0.1 * static_cast<double>(k)) / 0.3);
            double sc = 1;
            if (k >= 5) {
                const double c = ease_in((u - 4.3 - 0.15 * static_cast<double>(k - 5)) / 0.5);
                op *= 1 - c;
                sc = 1 - 0.5 * c;
            }
            b.Opacity(op);
            place(b, bx + from_x * (1 - e), by + from_y * (1 - e));
            b.Rotation(static_cast<float>((rnd(static_cast<int>(k), 11) - 0.5) * 50 * (1 - e)));
            pop(b, w, bh, sc);
            bx += total * widths[k];
        }
    }

    void tick_io(double t, const Frame& f, double H) {
        double u;
        const Body* p = body(f, L"io");
        const bool on = in_scene(4, t, u) && p && p->r > 4;
        const bool narrow = root.ActualWidth() < 860;
        show(beam, on && u > 1.1 && u < 4.1);
        show(beam_line, on && u > 1.1 && u < 4.1);
        show(trace, on && !narrow);
        show(trace_dot, on && !narrow && u > 3.4);
        show(trace_ring, on && !narrow && u > 3.4);
        show(magnifier, on && !narrow && u > 3.4);
        if (!on) return;
        const double R = p->r;
        // the beam: across the planet and back
        const double sweep = u < 2.6 ? ease_in_out((u - 1.2) / 1.4) : 1 - ease_in_out((u - 2.7) / 1.3);
        const double dx = lerp(-R, R, sweep);
        const double half = std::sqrt((std::max)(0.0, R * R - dx * dx));
        beam.Width(34);
        beam.Height((std::max)(1.0, 2 * half));
        place(beam, p->x + dx - 17, p->y - half);
        beam_line.Height((std::max)(1.0, 2 * half));
        place(beam_line, p->x + dx - 0.75, p->y - half);
        const double bo = smooth((u - 1.1) / 0.2) * (1 - smooth((u - 3.8) / 0.3));
        beam.Opacity(bo);
        beam_line.Opacity(bo);
        if (narrow) return;
        // the timeline draws itself; one spike stands out
        const int n = 44;
        const double w = R * 2.6, h = R * 0.42;
        const double x0 = p->x - w / 2, y0 = (std::min)(p->y + R + 34 + h, H - 96.0);
        const double drawn = ease_in_out((u - 1.9) / 1.4);
        Media::PointCollection pts;
        int big = 31;
        double big_x = 0, big_y = 0;
        for (int k = 0; k < n; ++k) {
            const double fx_ = static_cast<double>(k) / (n - 1);
            if (fx_ > drawn + 1e-6) break;
            double v = 0.18 + 0.12 * rnd(k, 21) + 0.06 * std::sin(k * 0.7);
            if (k == 14) v = 0.5;
            if (k == big) v = 1.0;
            const double px = x0 + fx_ * w, py = y0 - v * h;
            pts.Append({static_cast<float>(px), static_cast<float>(py)});
            if (k == big) big_x = px, big_y = py;
        }
        trace.Points(pts);
        trace.Opacity(smooth((u - 1.9) / 0.2));
        if (big_x == 0) {
            big_x = x0 + static_cast<double>(big) / (n - 1) * w;
            big_y = y0 - h;
        }
        const double found = u - 3.4;
        place(trace_dot, big_x - 5, big_y - 5);
        pop(trace_dot, 10, 10, 0.3 + 0.7 * back_out(found / 0.35));
        const double ring = std::fmod((std::max)(0.0, found), 1.2) / 1.2;
        const double rs = 10 + 26 * ease_out(ring);
        trace_ring.Width(rs);
        trace_ring.Height(rs);
        place(trace_ring, big_x - rs / 2, big_y - rs / 2);
        trace_ring.Opacity(1 - ring);
        // the magnifier comes to look
        const double mv = ease_in_out((found - 0.2) / 0.7);
        const double mx = lerp(p->x + R * 0.3, big_x + 8, mv), my = lerp(p->y + R * 0.2, big_y - 34, mv);
        place(magnifier, mx - 13, my - 13);
        magnifier.Opacity(smooth(found / 0.3));
    }

    void tick_sun(double t) {
        double u;
        const bool on = in_scene(5, t, u);
        if (!on) return;
        // (read twice a second by the wall clock: the processor's use needs two readings)
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (sampled_at < 0 || wall - sampled_at > 0.5) {
            sampler.sample();
            sampled_at = wall;
        }
        const double count = ease_out((u - 2.7) / 1.3);
        for (size_t k = 0; k < 2; ++k) {
            Gauge& g = gauges[k];
            const double live = k == 0 ? sampler.cpu : sampler.mem;
            const double target = live < 0 ? 0 : live;
            g.shown += (target - g.shown) * 0.08;   // (follows the live value smoothly)
            const double v = g.shown * count;
            set_arc(g.value, 52, 50, 42, 135, 270 * v / 100);
            g.number.Text(live < 0 ? winrt::hstring(L"\x2013") : winrt::hstring(std::to_wstring(static_cast<int>(v + 0.5)) + L"%"));
            const double ap = (u - 2.5 - 0.15 * static_cast<double>(k)) / 0.5;
            g.box.Opacity(smooth(ap * 1.5));
            pop(g.box, 104, 118, 0.7 + 0.3 * back_out(ap));
        }
        // a pulse line: the beat your PC keeps
        Media::PointCollection pts;
        const double w = 320, h = 40;
        for (int k = 0; k <= 80; ++k) {
            const double x = w * k / 80.0;
            const double ph = std::fmod(x / w * 2.0 - u * 0.9 + 10.0, 1.0);
            double y = 0;
            if (ph > 0.40 && ph < 0.44) y = -0.25;
            else if (ph >= 0.44 && ph < 0.48) y = 0.9;
            else if (ph >= 0.48 && ph < 0.52) y = -0.55;
            else if (ph >= 0.56 && ph < 0.62) y = 0.18;
            pts.Append({static_cast<float>(x), static_cast<float>(h / 2 - y * h / 2)});
        }
        pulse.Points(pts);
        pulse.Opacity(smooth((u - 3.3) / 0.5) * 0.9);
        show(pulse, root.ActualWidth() >= 860);   // (a narrow window has no room for it)
    }

    void tick_finale(double t, double W, double H) {
        const double ft = t - kFinale;
        const bool on = ft >= 1.2;
        show(finale, on);
        if (!on) {
            begin.IsEnabled(false);
            return;
        }
        const FinaleArea fa = finale_area(H);
        const double width = (std::min)(W - 48, 620.0);
        finale.Width(width);
        finale.Margin({0, fa.words_top - 6, 0, 0});
        finale.VerticalAlignment(VerticalAlignment::Top);
        const double mk = (ft - 1.6) / 0.6;
        mark.Opacity(smooth(mk * 1.4));
        pop(mark, 46, 46, 0.3 + 0.7 * back_out(mk));
        mark.Rotation(static_cast<float>(-120 * (1 - ease_out(mk))));
        land_title(finale_title, t, kFinale + 1.8, {0xc8, 0xd8, 0xff});
        write_in(finale_poem, t, kFinale + 2.7, {0xc8, 0xd8, 0xff}, kSoft, 0.1);
        write_in(finale_trust, t, kFinale + 4.6, {0xc8, 0xd8, 0xff}, kFaint, 0.03);
        const double bp = (t - kBeginAt) / 0.5;
        begin.Opacity(smooth(bp * 1.5));
        pop(begin, begin.ActualWidth(), begin.ActualHeight(), 0.6 + 0.4 * back_out(bp));
        const bool ready = t >= kBeginAt;
        if (begin.IsEnabled() != ready) {
            begin.IsEnabled(ready);
            if (ready) begin.Focus(FocusState::Programmatic);
        }
    }

    // ---- landing ----
    void start_landing() {
        if (!planets) {
            finish_now();
            return;
        }
        const double W = root.ActualWidth(), H = root.ActualHeight();
        {
            std::lock_guard lock(m);
            if (land_on) return;
        }
        const double t = now();
        const Frame from = frame_at(t, W, H);
        WelcomeFilm::Landing to = hooks.landing ? hooks.landing() : WelcomeFilm::Landing{W * 0.66, H * 0.52, H * 0.3};
        const double spin = hooks.spin ? hooks.spin() : -1;
        {
            std::lock_guard lock(m);
            if (held) {   // (a test holding the film: let the landing play)
                held = false;
                offset = held_t;
                base = std::chrono::steady_clock::now();
            }
            land_on = true;
            land_at = t;
            land_from = from;
            land_to = to;
            land_spin = spin;
        }
        planets->redraw();
        if (still) {
            // no motion: straight to the page
            finish_now();
        }
    }
    void tick_landing(double g) {
        if (!tinted && g >= 0.35) {
            tinted = true;
            if (hooks.tint) {
                const auto c = hooks.tint();
                planets->set_background(c[0], c[1], c[2]);
            }
        }
        if (!landed && g >= kLand) {
            landed = true;
            if (hooks.on_land) hooks.on_land();
        }
        root.Opacity(1 - smooth((g - kLand - 0.1) / kFade));
        if (!done && g >= kLand + 0.1 + kFade) {
            done = true;
            stop_ticking();
            if (hooks.on_done) hooks.on_done();
        }
    }
    void finish_now() {
        if (done) return;
        if (!landed) {
            landed = true;
            if (hooks.on_land) hooks.on_land();
        }
        done = true;
        stop_ticking();
        root.Opacity(0);
        if (hooks.on_done) hooks.on_done();
    }
    void stop_ticking() {
        if (ticking) {
            Media::CompositionTarget::Rendering(tick_token);
            ticking = false;
        }
    }
};

WelcomeFilm::WelcomeFilm(Controls::Grid const& host, std::filesystem::path maps, Hooks hooks)
    : d_(std::make_unique<Impl>(host, std::move(maps), std::move(hooks))) {
    Impl& d = *d_;
    d.build();
    if (d.still) d.seek(Impl::rest_of(0));
    host.Children().Append(d.root);
    // the renderer needs the panel's size: start it once laid out
    d.panel.Loaded([this](auto&&, auto&&) {
        Impl& f = *d_;
        if (f.planets || f.done) return;
        try {
            f.planets = std::make_unique<PlanetHost>(f.panel, f.maps);
        } catch (...) {
            f.finish_now();   // (no planets, no film)
            return;
        }
        f.planets->set_background(6, 6, 9);
        f.planets->set_planet(L"ocean");
        f.planets->set_script([impl = d_.get()](UINT w, UINT h, float s) { return impl->scene(w, h, s); });
        f.root.Focus(FocusState::Programmatic);
    });
    d.tick_token = Media::CompositionTarget::Rendering([this](auto&&, auto&&) { d_->tick(); });
    d.ticking = true;
}

WelcomeFilm::~WelcomeFilm() {
    Impl& d = *d_;
    d.stop_ticking();
    d.planets.reset();   // (stops its render thread before the script's owner goes)
    uint32_t i = 0;
    if (d.host && d.host.Children().IndexOf(d.root, i)) d.host.Children().RemoveAt(i);
}

void WelcomeFilm::skip() { d_->start_landing(); }

bool WelcomeFilm::landing() const {
    std::lock_guard lock(d_->m);
    return d_->land_on;
}

void WelcomeFilm::hold(double t) {
    {
        std::lock_guard lock(d_->m);
        d_->held = true;
        d_->held_t = t;
    }
    if (d_->planets) d_->planets->redraw();
}

double WelcomeFilm::length() { return kBeginAt; }

std::string machine_id() {
    wchar_t buf[128]{};
    DWORD size = sizeof buf;
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
                       nullptr, buf, &size) == ERROR_SUCCESS &&
        buf[0]) {
        return winrt::to_string(buf);
    }
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    if (::GetComputerNameW(name, &n)) return "name:" + winrt::to_string(name);
    return "unknown";
}

bool welcome_due(const orbit::Json& settings) {
    const std::string id = machine_id();
    return !(settings.contains("welcome_pc") && settings["welcome_pc"].is_string() && settings["welcome_pc"].get<std::string>() == id);
}

}  // namespace orbit::app
