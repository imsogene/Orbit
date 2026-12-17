#pragma once
// The Status page (native/STATUS_ENGINE_PLAN.md): the PC live in eight cards, a history chart (the
// last minute, hour or day), the live alerts and the program table (End task, Open file location).
// A sampler thread reads the PC once a second while the page is on screen and every 5 s otherwise,
// for the alerts and the 24-hour history (AlertWatcher's job in the Python app).
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "orbit/json.h"

namespace orbit::app {

class StatusPage {
public:
    struct Host {
        std::function<void(const std::wstring&)> status;                         // the window's status line
        std::function<void(const std::wstring& title, const std::wstring& body, const std::wstring& yes,
                           std::function<void()> on_yes)> confirm;               // a dialog; on_yes only if accepted
        std::function<void(const std::wstring& title, const std::wstring& text)> notify;   // a Windows notice
        std::function<void()> moved;                                             // the sun's spot moved
    };
    // UI thread. settings: the app's (read for "alerts"; never written here).
    StatusPage(Host host, const Json& settings);
    ~StatusPage();   // stops the sampler
    StatusPage(const StatusPage&) = delete;
    StatusPage& operator=(const StatusPage&) = delete;

    winrt::Microsoft::UI::Xaml::FrameworkElement root() const;
    void set_active(bool on);   // on screen: sample every second and fill the page
    // Where the sun goes, in `space`'s coordinates: {centre x, centre y, radius} in pixels; none
    // while its card is scrolled partly out of view (or not laid out yet).
    std::optional<std::array<double, 3>> sun(winrt::Microsoft::UI::Xaml::UIElement const& space) const;
    size_t alert_count() const;

    struct Impl;

private:
    std::shared_ptr<Impl> d_;
};

}  // namespace orbit::app
