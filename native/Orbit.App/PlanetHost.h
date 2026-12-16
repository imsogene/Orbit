#pragma once
// Shows the 3D planet renderer in a SwapChainPanel. The renderer draws on its own thread, paced by
// the swap chain (one frame per screen refresh: 60, 120, 144 Hz...), so the UI thread only lays
// out and handles input. Pauses while the window is minimised or hidden; with Windows animations
// turned off it draws one still frame whenever something changes.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "orbit/render/placement.h"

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
    std::wstring error() const;                             // why drawing stopped, if it did

private:
    void update_size();                                     // UI thread
    void loop(std::stop_token stop);                        // render thread

    winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel panel_{nullptr};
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

    winrt::event_token size_token_{}, scale_token_{};
    std::jthread thread_;
};

}  // namespace orbit::app
