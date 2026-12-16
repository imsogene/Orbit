#pragma once
// Every planet and moon Orbit shows, with how it is lit. The atmosphere colours, strengths and light
// gain are the Python app's (PlanetSpin's table in driver_updater.py), so the 3D planets keep the
// same look.
#include <span>
#include <string_view>

namespace orbit::render {

enum class Surface {
    Rock,   // lit by the light, no extras
    Earth,  // relief (normal map), shining oceans, drifting clouds, city lights at night
    Sun,    // glows by itself, darker at the edge (limb darkening)
};

struct Rgb {
    float r, g, b;
};

struct PlanetSpec {
    std::wstring_view id;     // the Python app's name for it ("ocean" is the Earth, "rust" Mars, ...)
    std::wstring_view name;   // shown to the user
    Surface surface;
    Rgb air;                  // atmosphere colour at the rim
    float air_k;              // how strong the atmosphere is (0: none)
    float gain;               // light gain
    float day_seconds;        // seconds per turn in the app (the Python app's spin speed)
    bool ringed;              // Saturn's rings
};

std::span<const PlanetSpec> planet_catalog();
const PlanetSpec* find_planet(std::wstring_view id);

// Shared with the shaders (keep in step with shaders/common.hlsli).
inline constexpr float kTilt = 0.32f;                       // the north pole tipped towards the viewer
inline constexpr float kRingInner = 1.24f, kRingOuter = 2.27f;  // Saturn's rings, in planet radii
inline constexpr Rgb kRingTint{1.06f, 0.95f, 0.78f};        // the grey ring strip is sand-coloured
inline constexpr Rgb kGlow{127 / 255.0f, 178 / 255.0f, 1.0f};   // the app's soft blue glow round planets

}  // namespace orbit::render
