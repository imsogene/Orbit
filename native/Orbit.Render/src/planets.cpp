#include "orbit/render/planets.h"

#include <array>

namespace orbit::render {
namespace {

// (air colour, strength, gain) from the Python app's PlanetSpin table; bodies it has no entry for
// (the Moon, Mercury, the Sun) have no atmosphere there either. One turn every 24 s, the Sun 30 s.
constexpr std::array<PlanetSpec, 16> kPlanets{{
    {L"ocean", L"Earth", Surface::Earth, {0.16f, 0.36f, 0.85f}, 0.45f, 1.30f, 24.f, false},
    {L"rock", L"Mercury", Surface::Rock, {0.f, 0.f, 0.f}, 0.f, 1.35f, 24.f, false},
    {L"venus", L"Venus", Surface::Rock, {1.0f, 0.86f, 0.6f}, 0.25f, 1.35f, 24.f, false},
    {L"moon", L"the Moon", Surface::Rock, {0.f, 0.f, 0.f}, 0.f, 1.35f, 24.f, false},
    {L"rust", L"Mars", Surface::Rock, {0.85f, 0.5f, 0.3f}, 0.28f, 1.35f, 24.f, false},
    {L"jupiter", L"Jupiter", Surface::Rock, {0.95f, 0.85f, 0.7f}, 0.25f, 1.35f, 24.f, false},
    {L"saturn", L"Saturn", Surface::Rock, {0.95f, 0.88f, 0.7f}, 0.25f, 1.35f, 24.f, true},
    {L"ice", L"Uranus", Surface::Rock, {0.42f, 0.78f, 0.9f}, 0.6f, 1.35f, 24.f, false},
    {L"neptune", L"Neptune", Surface::Rock, {0.55f, 0.7f, 1.0f}, 0.25f, 1.35f, 24.f, false},
    {L"pluto", L"Pluto", Surface::Rock, {0.86f, 0.80f, 0.82f}, 0.25f, 1.35f, 24.f, false},
    {L"io", L"Io", Surface::Rock, {1.0f, 0.9f, 0.55f}, 0.2f, 1.35f, 24.f, false},
    {L"europa", L"Europa", Surface::Rock, {0.85f, 0.9f, 1.0f}, 0.2f, 1.35f, 24.f, false},
    {L"ganymede", L"Ganymede", Surface::Rock, {0.8f, 0.82f, 0.86f}, 0.18f, 1.35f, 24.f, false},
    {L"callisto", L"Callisto", Surface::Rock, {0.8f, 0.76f, 0.7f}, 0.15f, 1.35f, 24.f, false},
    {L"iapetus", L"Iapetus", Surface::Rock, {0.85f, 0.82f, 0.78f}, 0.15f, 1.35f, 24.f, false},
    {L"sun", L"the Sun", Surface::Sun, {1.0f, 0.62f, 0.25f}, 0.f, 1.0f, 30.f, false},
}};

}  // namespace

std::span<const PlanetSpec> planet_catalog() {
    return kPlanets;
}

const PlanetSpec* find_planet(std::wstring_view id) {
    for (const auto& p : kPlanets) {
        if (p.id == id) {
            return &p;
        }
    }
    return nullptr;
}

}  // namespace orbit::render
