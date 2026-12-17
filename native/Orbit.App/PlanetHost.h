#pragma once
// Shows the 3D planet renderer in a SwapChainPanel. The renderer draws on its own thread, paced by
// the swap chain (one frame per screen refresh: 60, 120, 144 Hz...), so the UI thread only lays
// out and handles input. Pauses while the window is minimised or hidden; with Windows animations
// turned off it draws one still frame whenever something changes.
#include <array>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "orbit/render/orbit_view.h"
#include "orbit/render/placement.h"
#include "orbit/render/scene.h"

namespace orbit::render {
class Renderer;   // (kept out of this header: Direct3D's headers clash with WinUI's names in XAML code)
}

namespace orbit::app {

class PlanetHost {
public:
    // Call on the UI thread. maps: the folder with the planet textures.
    PlanetHost(winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel const& panel, std::filesystem::path maps);
    ~PlanetHost();   // stops the render thread
    PlanetHost(const PlanetHost&) = delete;
    PlanetHost& operator=(const PlanetHost&) = delete;

    void set_planet(std::wstring id);                       // UI thread
    void set_placement(const orbit::render::Placement& p);  // UI thread
    void set_visible(bool visible);                         // UI thread (window shown / minimised)
    // The page colour behind the planet (sRGB bytes); it fades over 350 ms, like the window's.
    void set_background(std::uint8_t r, std::uint8_t g, std::uint8_t b);
    bool software() const { return software_; }

    // The Orbit view: the black hole and the sections' planets instead of one planet. Its
    // animation (the orbits, the swirling disc, a planet pointed at pausing everything while its
    // label grows in) runs on the render thread; orbit_frame() says where everything is now (in
    // the panel's layout pixels) for the labels and the pointer.
    void set_orbit(bool on);                                                        // UI thread
    void set_orbit_hover(int body);                                                 // -1: none
    void set_orbit_health(const std::array<float, orbit::render::kOrbitBodies>& h);  // < 0: not checked
    struct OrbitFrame {
        bool on = false;
        orbit::render::OrbitLayout layout;
        float zoom = 0;      // how far the pointed-at planet's label has grown (0..1, eased)
        int focus = -1;      // the planet it grows for
    };
    OrbitFrame orbit_frame() const;

    // The welcome film: while set, the render thread asks the script for the whole scene every
    // frame (target pixels; its `clock` also turns the planets) instead of drawing a page's planet
    // or the Orbit view. The script runs on the render thread. With Windows animations off it is
    // asked again only after redraw().
    using Script = std::function<orbit::render::OrbitScene(UINT width, UINT height, float scale)>;
    void set_script(Script script);                         // UI thread (nullptr: back to normal)
    void redraw();                                          // any thread
    // How far the planet has turned (the seconds it was last drawn at; it carries on from there).
    double spin() const { return spin_.load(); }
    std::wstring error() const;                             // why drawing stopped, if it did

private:
    void update_size();                                     // UI thread
    void loop(std::stop_token stop);                        // render thread
    // When the graphics device is lost (a driver reset or update, the GPU removed), the render
    // thread stops and asks the UI thread to make a new renderer and swap chain and start again
    // with the same planet, placement and colours. A few tries, a second or two apart.
    void recover();                                         // UI thread
    void start_renderer();                                  // UI thread: renderer_, swap chain, thread

    winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel panel_{nullptr};
    std::filesystem::path maps_;
    std::unique_ptr<orbit::render::Renderer> renderer_;
    bool software_ = false;

    // Shared with the render thread (under mutex_).
    mutable std::mutex mutex_;
    UINT width_ = 1, height_ = 1;
    float scale_x_ = 1.f, scale_y_ = 1.f;
    std::wstring planet_;
    orbit::render::Placement placement_;
    bool visible_ = true;
    bool changed_ = true;                                   // something to draw even when still
    float bg_[3] = {0.f, 0.f, 0.f};                         // the colour being faded to (0..1)
    bool has_bg_ = false;
    std::wstring error_;
    bool orbit_on_ = false;
    int orbit_hover_ = -1;
    std::array<float, orbit::render::kOrbitBodies> orbit_health_{-1, -1, -1, -1, -1, -1};
    OrbitFrame orbit_frame_;
    std::shared_ptr<Script> script_;
    std::atomic<double> spin_{0.0};

    winrt::event_token size_token_{}, scale_token_{};
    winrt::Microsoft::UI::Dispatching::DispatcherQueue queue_{nullptr};
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer retry_{nullptr};
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);   // (for work queued to the UI thread)
    int tries_ = 0;                                         // failed tries since the device was lost
    std::vector<std::chrono::steady_clock::time_point> losses_;   // recent losses (stop after many)
    std::jthread thread_;
};

}  // namespace orbit::app
