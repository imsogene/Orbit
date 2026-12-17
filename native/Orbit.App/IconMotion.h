#pragma once
// Little motions that give the icons some life without changing them: the refresh arrow turns, the
// close cross twists, the broom sweeps, a list hops, a bulb glows bigger, the pulse beats... Each is
// a short Composition animation on the icon's own visual, played when the pointer comes onto the
// icon's button or item (and when it's clicked). With Windows' animation effects off, nothing moves.

namespace orbit::app::motion {

enum class Kind {
    Spin,      // a full turn (refresh, the Orbit globe)
    Twist,     // a quarter turn (the close cross: it looks the same after)
    Pop,       // grows a little and settles back
    Beat,      // two quick beats (a pulse)
    Wiggle,    // shakes its head
    Sweep,     // a broom's swish
    Hop,       // a small jump
    Nudge,     // leans to the right and back (open, go)
    Glow,      // swells slowly and settles (a bulb lighting up)
    PopIn,     // appears: grows from small (a row's picture)
};

bool enabled();   // Windows' animation effects are on

// Plays it once on this element (an icon, a picture).
void play(winrt::Microsoft::UI::Xaml::UIElement const& icon, Kind kind);

// Plays it on `icon` whenever the pointer comes onto `host` and when `host` is pressed.
void on_hover(winrt::Microsoft::UI::Xaml::UIElement const& host, winrt::Microsoft::UI::Xaml::UIElement const& icon, Kind kind);

// The chevron of a fold that just opened (open) or closed: it turns into place from where it was.
void turn_chevron(winrt::Microsoft::UI::Xaml::UIElement const& chevron, bool open);

}  // namespace orbit::app::motion
