#pragma once
// The Orbit view's words and pointer (the planets themselves are drawn in 3D by PlanetHost): the
// greeting at the top, each section's name under its planet with its health as a thin ring round
// it, and, for the planet pointed at, its name, what it holds and how it is doing, growing in as
// the Python app's BlackHoleWelcome does. Clicking a planet opens its section.
#include <array>
#include <functional>
#include <string>

#include "PlanetHost.h"

namespace orbit::app {

class OrbitView {
public:
    // open: a planet was clicked; replay: the little play button (top right) was pressed, to watch
    // the welcome film again.
    OrbitView(std::function<void(int section)> open, std::function<void()> replay);   // UI thread
    ~OrbitView();
    OrbitView(const OrbitView&) = delete;
    OrbitView& operator=(const OrbitView&) = delete;

    winrt::Microsoft::UI::Xaml::FrameworkElement root() const { return root_; }
    void set_planets(PlanetHost* planets);   // once the renderer runs (nullptr: none)
    void set_active(bool on);                // on screen: follows the planets every frame
    // Each section's health (< 0: not checked yet) and its one line, in the sidebar's order.
    void set_health(const std::array<float, orbit::render::kOrbitBodies>& h, const std::array<std::wstring, orbit::render::kOrbitBodies>& lines);

private:
    void frame();
    void hover(int body);
    int hit(double x, double y) const;

    std::function<void(int)> open_;
    std::function<void()> replay_;
    PlanetHost* planets_ = nullptr;
    bool active_ = false;
    winrt::Microsoft::UI::Xaml::Controls::Grid root_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Canvas canvas_{nullptr};
    winrt::Microsoft::UI::Xaml::FrameworkElement header_{nullptr};
    std::array<winrt::Microsoft::UI::Xaml::Controls::TextBlock, orbit::render::kOrbitBodies> names_{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    std::array<winrt::Microsoft::UI::Xaml::Shapes::Path, orbit::render::kOrbitBodies> rings_{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    winrt::Microsoft::UI::Xaml::Controls::StackPanel focus_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock f_name_{nullptr}, f_about_{nullptr}, f_health_{nullptr}, f_go_{nullptr};
    int focus_shown_ = -2;
    int hover_ = -1;
    bool inside_ = false;          // the pointer is over the view
    double px_ = 0, py_ = 0;       // where it is
    std::array<float, orbit::render::kOrbitBodies> health_{-1, -1, -1, -1, -1, -1};
    std::array<std::wstring, orbit::render::kOrbitBodies> lines_;
    PlanetHost::OrbitFrame last_;
    winrt::event_token rendering_{};
};

}  // namespace orbit::app
