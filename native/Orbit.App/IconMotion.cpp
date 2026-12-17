#include "pch.h"
#include "IconMotion.h"

#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <initializer_list>
#include <utility>

namespace orbit::app::motion {

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using winrt::Microsoft::UI::Composition::Compositor;
using winrt::Microsoft::UI::Composition::CompositionEasingFunction;
using winrt::Microsoft::UI::Composition::Visual;
using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;

namespace {

using Keys = std::initializer_list<std::pair<float, float>>;   // (progress 0..1, value)

void centre(UIElement const& icon, Visual const& v) {
    if (auto fe = icon.try_as<FrameworkElement>()) {
        v.CenterPoint({static_cast<float>(fe.ActualWidth() / 2), static_cast<float>(fe.ActualHeight() / 2), 0.f});
    }
}

CompositionEasingFunction ease_out(Compositor const& c) {
    return c.CreateCubicBezierEasingFunction({0.16f, 1.f}, {0.3f, 1.f});
}
CompositionEasingFunction ease_in_out(Compositor const& c) {
    return c.CreateCubicBezierEasingFunction({0.45f, 0.f}, {0.55f, 1.f});
}

void scalar(Visual const& v, const wchar_t* property, Keys keys, int ms, CompositionEasingFunction const& ease, int delay = 0) {
    auto c = v.Compositor();
    auto a = c.CreateScalarKeyFrameAnimation();
    for (const auto& [t, value] : keys) a.InsertKeyFrame(t, value, ease);
    a.Duration(std::chrono::milliseconds(ms));
    if (delay > 0) {
        a.DelayTime(std::chrono::milliseconds(delay));
        a.DelayBehavior(winrt::Microsoft::UI::Composition::AnimationDelayBehavior::SetInitialValueBeforeDelay);
    }
    v.StartAnimation(property, a);
}

void scale(Visual const& v, Keys keys, int ms, CompositionEasingFunction const& ease, int delay = 0) {
    auto c = v.Compositor();
    auto a = c.CreateVector3KeyFrameAnimation();
    for (const auto& [t, value] : keys) a.InsertKeyFrame(t, {value, value, 1.f}, ease);
    a.Duration(std::chrono::milliseconds(ms));
    if (delay > 0) {
        a.DelayTime(std::chrono::milliseconds(delay));
        a.DelayBehavior(winrt::Microsoft::UI::Composition::AnimationDelayBehavior::SetInitialValueBeforeDelay);
    }
    v.StartAnimation(L"Scale", a);
}

void translate(UIElement const& icon, Visual const& v, Keys xs, Keys ys, int ms, CompositionEasingFunction const& ease) {
    ElementCompositionPreview::SetIsTranslationEnabled(icon, true);
    auto c = v.Compositor();
    auto a = c.CreateVector3KeyFrameAnimation();
    auto x = xs.begin();
    auto y = ys.begin();
    for (; x != xs.end() && y != ys.end(); ++x, ++y) a.InsertKeyFrame(x->first, {x->second, y->second, 0.f}, ease);
    a.Duration(std::chrono::milliseconds(ms));
    v.StartAnimation(L"Translation", a);
}

}  // namespace

namespace {
std::atomic<int> g_choice{0};   // 0 as Windows, 1 always, 2 never
}

void set_choice(const std::string& choice) { g_choice = choice == "on" ? 1 : choice == "off" ? 2 : 0; }

bool enabled() {
    switch (g_choice.load()) {
    case 1: return true;
    case 2: return false;
    default: {
        // Windows' "Animation effects" (what UISettings.AnimationsEnabled reads; this works off the UI thread)
        BOOL on = TRUE;
        if (!::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) return true;
        return on != FALSE;
    }
    }
}

void play(UIElement const& icon, Kind kind) {
    if (!icon || !enabled()) return;
    const Visual v = ElementCompositionPreview::GetElementVisual(icon);
    centre(icon, v);
    const auto c = v.Compositor();
    const CompositionEasingFunction out = ease_out(c), io = ease_in_out(c), lin = c.CreateLinearEasingFunction();
    switch (kind) {
    case Kind::Spin:
        scalar(v, L"RotationAngleInDegrees", {{0.f, 0.f}, {1.f, 360.f}}, 650, out);
        break;
    case Kind::Twist:
        scalar(v, L"RotationAngleInDegrees", {{0.f, 0.f}, {1.f, 90.f}}, 320, out);
        break;
    case Kind::Pop:
        scale(v, {{0.f, 1.f}, {0.35f, 1.22f}, {0.7f, 0.94f}, {1.f, 1.f}}, 420, io);
        break;
    case Kind::Beat:
        scale(v, {{0.f, 1.f}, {0.18f, 1.2f}, {0.36f, 1.f}, {0.54f, 1.12f}, {0.8f, 1.f}, {1.f, 1.f}}, 620, io);
        break;
    case Kind::Wiggle:
        scalar(v, L"RotationAngleInDegrees", {{0.f, 0.f}, {0.2f, -14.f}, {0.42f, 11.f}, {0.62f, -7.f}, {0.82f, 3.f}, {1.f, 0.f}}, 520, io);
        break;
    case Kind::Sweep:
        scalar(v, L"RotationAngleInDegrees", {{0.f, 0.f}, {0.3f, -24.f}, {0.62f, 16.f}, {0.84f, -5.f}, {1.f, 0.f}}, 560, io);
        translate(icon, v, {{0.f, 0.f}, {0.3f, -2.f}, {0.62f, 2.5f}, {1.f, 0.f}}, {{0.f, 0.f}, {0.3f, 0.f}, {0.62f, 0.f}, {1.f, 0.f}}, 560, io);
        break;
    case Kind::Hop:
        translate(icon, v, {{0.f, 0.f}, {0.35f, 0.f}, {0.65f, 0.f}, {0.82f, 0.f}, {1.f, 0.f}},
                  {{0.f, 0.f}, {0.35f, -5.f}, {0.65f, 0.f}, {0.82f, -1.5f}, {1.f, 0.f}}, 480, io);
        break;
    case Kind::Nudge:
        translate(icon, v, {{0.f, 0.f}, {0.4f, 3.5f}, {1.f, 0.f}}, {{0.f, 0.f}, {0.4f, 0.f}, {1.f, 0.f}}, 380, io);
        break;
    case Kind::Glow:
        scale(v, {{0.f, 1.f}, {0.45f, 1.18f}, {1.f, 1.f}}, 700, io);
        break;
    case Kind::PopIn: {
        // pictures that appear together come in one after another, top to bottom
        static auto last = std::chrono::steady_clock::time_point{};
        static int seq = 0;
        const auto now = std::chrono::steady_clock::now();
        seq = now - last > std::chrono::milliseconds(150) ? 0 : seq + 1;
        last = now;
        const int delay = (std::min)(seq, 16) * 28;
        scale(v, {{0.f, 0.55f}, {0.7f, 1.08f}, {1.f, 1.f}}, 380, out, delay);
        scalar(v, L"Opacity", {{0.f, 0.f}, {0.5f, 1.f}, {1.f, 1.f}}, 380, lin, delay);
        break;
    }
    }
}

void on_hover(UIElement const& host, UIElement const& icon, Kind kind) {
    if (!host || !icon) return;
    host.PointerEntered([icon, kind](auto&&, auto&&) { play(icon, kind); });
    host.AddHandler(UIElement::PointerPressedEvent(),
                    box_value(Input::PointerEventHandler([icon, kind](auto&&, auto&&) { play(icon, kind); })), true);
}

void turn_chevron(UIElement const& chevron, bool open) {
    if (!chevron || !enabled()) return;
    const Visual v = ElementCompositionPreview::GetElementVisual(chevron);
    centre(chevron, v);
    // (the glyph has just changed: down when open, right when closed)
    scalar(v, L"RotationAngleInDegrees", {{0.f, open ? -90.f : 90.f}, {1.f, 0.f}}, 220, ease_out(v.Compositor()));
}

}  // namespace orbit::app::motion
