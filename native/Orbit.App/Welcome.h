#pragma once
// "First Light": the film a new PC sees once, the first time Orbit opens on it. A lone star flares,
// the Milky Way opens up, and the view flies past each section's planet in turn (Earth, Mars,
// Uranus, the Moon, Io, the Sun), each with its own little show of what that section does and its
// name and line written in. At the end every planet falls into orbit round the black hole, and
// Begin (or Skip, at any time) glides Earth into its place on Clean > Cleanup and the film fades
// away. Everything it shows is drawn, not read from the PC, apart from the live processor and
// memory gauges in the Sun's scene.
//
// It has its own planet renderer (in its own SwapChainPanel over the whole window) while it plays.
// Arrow keys, Space and the dots move between scenes; Esc skips. With Windows' animation effects
// off it shows each scene still, with a Next button.
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "orbit/json.h"

namespace orbit::app {

class WelcomeFilm {
public:
    struct Landing {
        double x = 0, y = 0, r = 0;   // where Clean > Cleanup's Earth rests, in the host's layout pixels
    };
    struct Hooks {
        std::function<Landing()> landing;                       // asked as the film starts to land
        std::function<std::array<std::uint8_t, 3>()> tint;      // the Clean page's colour (the film fades to it)
        std::function<double()> spin;                           // how far the page's Earth has turned (s)
        std::function<void()> on_land;                          // Earth is in place: show the page under the film
        std::function<void()> on_done;                          // the film has faded: remove it (not from inside this call)
    };
    // Adds itself over everything in `host` (a Grid: it spans all its rows and columns) and starts.
    // maps: the planet textures. Throws if no planet renderer can be made.
    WelcomeFilm(winrt::Microsoft::UI::Xaml::Controls::Grid const& host, std::filesystem::path maps, Hooks hooks);
    ~WelcomeFilm();   // takes itself out of the host
    WelcomeFilm(const WelcomeFilm&) = delete;
    WelcomeFilm& operator=(const WelcomeFilm&) = delete;

    void skip();          // land now
    bool landing() const;
    void hold(double t);  // tests: stop the film at this moment (seconds in)

    static double length();   // seconds until Begin shows

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// This PC's Windows machine ID (HKLM\SOFTWARE\Microsoft\Cryptography\MachineGuid), or its name if
// that can't be read. Only read, never written.
std::string machine_id();
// The film is due: it hasn't been shown on this PC (settings' "welcome_pc").
bool welcome_due(const orbit::Json& settings);

}  // namespace orbit::app
