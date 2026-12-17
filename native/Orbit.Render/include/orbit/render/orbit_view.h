#pragma once
// The Orbit view's geometry (plain data, no Direct3D: safe to include from UI code): the black hole
// in the middle and the six sections' planets going round it, as the Python app's BlackHoleWelcome
// lays them out (its world(), SLOTS6, ORBIT_TILT and sizes), so both apps look the same.
#include <array>
#include <cmath>
#include <string_view>

namespace orbit::render {

inline constexpr int kOrbitBodies = 6;
inline constexpr float kOrbitTilt = -0.34906585f;   // ORBIT_TILT: -20 degrees (y points down the screen)
inline constexpr float kOrbitSpeed = 0.22f;         // radians a second: one lap in about 29 s
inline constexpr int kOrbitSlots[kOrbitBodies] = {0, 3, 1, 4, 2, 5};   // SLOTS6: each planet's fixed place round the hole
// HOLE_PLANETS: each section's planet, in the sidebar's order (Clean, Apps, Drivers, Optimize, Insights, Status)
inline constexpr std::wstring_view kOrbitPlanetIds[kOrbitBodies] = {L"ocean", L"rust", L"ice", L"moon", L"io", L"sun"};

struct OrbitBody {
    float x = 0, y = 0;   // centre (same units as the size given)
    float r = 0;          // radius
    float depth = 0;      // sin of its angle round the hole: < 0 behind the hole, > 0 in front
};

struct OrbitLayout {
    float hole_x = 0, hole_y = 0;   // the hole's centre
    float shadow = 0;               // its dark middle's radius on screen
    float unit = 0;                 // U: the layout's unit
    std::array<OrbitBody, kOrbitBodies> bodies{};
};

// w, h: the view's size; orbit: how far round they all are (radians); health: each section's 0..1,
// or < 0 where nothing was checked (a neglected section drifts outwards).
inline OrbitLayout orbit_layout(float w, float h, float orbit, const std::array<float, kOrbitBodies>& health) {
    OrbitLayout L;
    const float u = std::fmin(w * 0.10f, h * 0.165f);
    L.unit = u;
    L.hole_x = w / 2;
    L.hole_y = h * 0.56f;
    L.shadow = u * 0.52f * 1.2f;
    const float ca = std::cos(kOrbitTilt), sa = std::sin(kOrbitTilt);
    const float pr0 = u * 0.36f;
    for (int i = 0; i < kOrbitBodies; ++i) {
        float a = u * (1.85f + 0.62f * 4.f / 5.f * static_cast<float>(i));
        if (health[i] >= 0) a *= 1.f + 0.10f * (1.f - health[i]);
        const float ang = orbit + 2.f * 3.14159265f * static_cast<float>(kOrbitSlots[i]) / kOrbitBodies;
        const float x = a * std::cos(ang), y = a * 0.30f * std::sin(ang);
        OrbitBody& b = L.bodies[i];
        b.x = L.hole_x + x * ca - y * sa;
        b.y = L.hole_y + x * sa + y * ca;
        b.depth = std::sin(ang);
        b.r = pr0 * (0.86f + 0.14f * (b.depth + 1.f) / 2.f);
    }
    return L;
}

// A neglected section's planet dims towards the page (0: as it is).
inline float orbit_dim(float health) { return health < 0 ? 0.f : 0.55f * (1.f - health); }

}  // namespace orbit::render
