#pragma once
// Plain data, no Direct3D: safe to include from UI code.
#include <string>
#include <vector>

namespace orbit::render {

// The Orbit view: the black hole with the sections' planets round it, instead of one planet
// (while `on`). Positions are target pixels; bodies are drawn in the order given (furthest first),
// those not `front` before the hole and the rest after it.
struct OrbitDraw {
    std::wstring id;
    float x = 0, y = 0, r = 0;
    float dim = 0;        // how far it fades towards the page (0..1)
    bool front = false;   // in front of the hole
};
struct OrbitScene {
    bool on = false;
    float hole_x = 0, hole_y = 0, shadow = 0, tilt = 0;
    float clock = 0;          // the disc's and stars' time (s)
    float px_per_unit = 1;    // target pixels per layout pixel (DPI)
    std::vector<OrbitDraw> bodies;
    // The welcome film (the Orbit view leaves these alone). A shadow under half a pixel: no hole.
    float sky = 1;                      // the sky's brightness (0: black)
    float pan_x = 0, pan_y = 0;         // how far the view has travelled (px; the Milky Way, further off, moves less)
    float warp = 0;                     // stars stream behind as the view flies (0: none, 0.3: fast)
    float warp_x = 0, warp_y = 0;       // the point it flies towards (px)
    float hero_x = 0, hero_y = 0;       // a lone bright star (px)
    float hero = 0, hero_flare = 0;     // its brightness (0: none) and its flare (0..1)
};

}  // namespace orbit::render
