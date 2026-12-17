#pragma once
// Plain data, no Direct3D: safe to include from UI code.

namespace orbit::render {

// Where the planet sits in the target, as fractions of its size.
struct Placement {
    float center_x = 0.5f;   // 0 left .. 1 right
    float center_y = 0.5f;   // 0 top .. 1 bottom
    float radius = 0.34f;    // the planet's radius, as a fraction of the target's smaller side
                             // (a ringed planet is drawn at 0.6 of it, so its rings fit)
    float dim = 0.f;         // how far it fades towards the page colour (0: not; the Shutdown stage)
};

}  // namespace orbit::render
