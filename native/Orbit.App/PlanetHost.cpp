#include "pch.h"
#include "PlanetHost.h"

#include "orbit/render/renderer.h"

#include <microsoft.ui.xaml.media.dxinterop.h>   // ISwapChainPanelNative

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>

namespace orbit::app {

using winrt::Microsoft::UI::Xaml::Controls::SwapChainPanel;

namespace {

bool animations_on() {
    BOOL on = TRUE;
    if (!::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) {
        return true;
    }
    return on != FALSE;
}

}  // namespace

PlanetHost::PlanetHost(SwapChainPanel const& panel, std::filesystem::path maps) : panel_(panel) {
    renderer_ = std::make_unique<orbit::render::Renderer>(std::move(maps));
    software_ = renderer_->software();
    planet_ = std::wstring(renderer_->planet().id);

    const float sx = panel_.CompositionScaleX() > 0 ? panel_.CompositionScaleX() : 1.f;
    const float sy = panel_.CompositionScaleY() > 0 ? panel_.CompositionScaleY() : 1.f;
    const auto w = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualWidth() * sx)));
    const auto h = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualHeight() * sy)));
    auto chain = renderer_->create_swap_chain(w, h);
    renderer_->set_composition_scale(sx, sy);
    width_ = w;
    height_ = h;
    scale_x_ = sx;
    scale_y_ = sy;
    winrt::check_hresult(panel_.as<ISwapChainPanelNative>()->SetSwapChain(chain.Get()));

    size_token_ = panel_.SizeChanged([this](auto&&, auto&&) { update_size(); });
    scale_token_ = panel_.CompositionScaleChanged([this](auto&&, auto&&) { update_size(); });
    thread_ = std::jthread([this](std::stop_token st) { loop(st); });
}

PlanetHost::~PlanetHost() {
    if (panel_) {
        panel_.SizeChanged(size_token_);
        panel_.CompositionScaleChanged(scale_token_);
    }
    thread_.request_stop();
    if (thread_.joinable()) {
        thread_.join();
    }
    if (panel_) {
        panel_.as<ISwapChainPanelNative>()->SetSwapChain(nullptr);
    }
    renderer_.reset();
}

void PlanetHost::update_size() {
    const float sx = panel_.CompositionScaleX() > 0 ? panel_.CompositionScaleX() : 1.f;
    const float sy = panel_.CompositionScaleY() > 0 ? panel_.CompositionScaleY() : 1.f;
    const auto w = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualWidth() * sx)));
    const auto h = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualHeight() * sy)));
    std::lock_guard lock(mutex_);
    width_ = w;
    height_ = h;
    scale_x_ = sx;
    scale_y_ = sy;
    changed_ = true;
}

void PlanetHost::set_planet(std::wstring id) {
    std::lock_guard lock(mutex_);
    planet_ = std::move(id);
    changed_ = true;
}

void PlanetHost::set_placement(const orbit::render::Placement& p) {
    std::lock_guard lock(mutex_);
    placement_ = p;
    changed_ = true;
}

void PlanetHost::set_visible(bool visible) {
    std::lock_guard lock(mutex_);
    visible_ = visible;
    changed_ = true;
}

void PlanetHost::set_background(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::lock_guard lock(mutex_);
    bg_[0] = r / 255.f;
    bg_[1] = g / 255.f;
    bg_[2] = b / 255.f;
    has_bg_ = true;
    changed_ = true;
}

std::wstring PlanetHost::error() const {
    std::lock_guard lock(mutex_);
    return error_;
}

void PlanetHost::loop(std::stop_token stop) {
    // WIC (map loading) needs COM on this thread.
    const HRESULT co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    double paused_for = 0.0;              // seconds spent hidden (the spin carries on where it was)
    auto paused_at = clock::time_point{};
    bool waited = false;                  // has the swap chain's waitable been consumed since the last present?
    std::wstring shown_planet;
    UINT shown_w = 0, shown_h = 0;
    float shown_sx = 0.f, shown_sy = 0.f;
    bool still = !animations_on();
    float shown_bg[3] = {0.f, 0.f, 0.f};
    bool shown_has_bg = false;
    auto last_frame = clock::now();
    auto checked_animations = clock::now();

    try {
        while (!stop.stop_requested()) {
            if (!waited) {
                // Blocks until the compositor is ready for the next frame (paces to the refresh rate).
                ::WaitForSingleObjectEx(renderer_->frame_waitable(), 1000, TRUE);
                waited = true;
            }
            UINT w, h;
            float sx, sy;
            std::wstring planet;
            orbit::render::Placement placement;
            bool visible, changed, has_bg;
            float bg[3];
            {
                std::lock_guard lock(mutex_);
                w = width_;
                h = height_;
                sx = scale_x_;
                sy = scale_y_;
                planet = planet_;
                placement = placement_;
                visible = visible_;
                changed = changed_;
                has_bg = has_bg_;
                bg[0] = bg_[0];
                bg[1] = bg_[1];
                bg[2] = bg_[2];
                changed_ = false;
            }
            const auto now = clock::now();
            if (now - checked_animations > std::chrono::seconds(1)) {
                const bool s = !animations_on();
                if (s != still) {
                    still = s;
                    changed = true;
                }
                checked_animations = now;
            }
            if (!visible) {
                if (paused_at == clock::time_point{}) {
                    paused_at = now;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            if (paused_at != clock::time_point{}) {
                paused_for += std::chrono::duration<double>(now - paused_at).count();
                paused_at = {};
            }
            // The background colour eases to the new one over about 350 ms (at once when still).
            bool fading = false;
            if (has_bg) {
                if (!shown_has_bg || still) {
                    std::copy(bg, bg + 3, shown_bg);
                    shown_has_bg = true;
                } else {
                    const double dt = std::chrono::duration<double>(now - last_frame).count();
                    const float k = static_cast<float>(std::clamp(dt / 0.35 * 3.0, 0.0, 1.0));   // (about 95% in 350 ms)
                    for (int c = 0; c < 3; ++c) {
                        shown_bg[c] += (bg[c] - shown_bg[c]) * k;
                        if (std::abs(bg[c] - shown_bg[c]) > 0.5f / 255.f) fading = true;
                        else shown_bg[c] = bg[c];
                    }
                }
                renderer_->set_background(shown_bg[0], shown_bg[1], shown_bg[2]);
            }
            last_frame = now;
            if (still && !changed && !fading) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                continue;
            }
            if (w != shown_w || h != shown_h) {
                renderer_->resize(w, h);
                shown_w = w;
                shown_h = h;
            }
            if (sx != shown_sx || sy != shown_sy) {
                renderer_->set_composition_scale(sx, sy);
                shown_sx = sx;
                shown_sy = sy;
            }
            if (planet != shown_planet) {
                renderer_->set_planet(planet);
                shown_planet = planet;
            }
            renderer_->set_placement(placement);
            const double seconds = still ? 0.0 : std::chrono::duration<double>(now - start).count() - paused_for;
            renderer_->render(seconds);
            waited = false;
        }
    } catch (const std::exception& e) {
        std::lock_guard lock(mutex_);
        error_ = winrt::to_hstring(e.what()).c_str();
        ::OutputDebugStringW((L"Orbit: planet rendering stopped: " + error_ + L"\n").c_str());
    } catch (const winrt::hresult_error& e) {
        std::lock_guard lock(mutex_);
        error_ = e.message().c_str();
        ::OutputDebugStringW((L"Orbit: planet rendering stopped: " + error_ + L"\n").c_str());
    }
    if (SUCCEEDED(co)) {
        ::CoUninitialize();
    }
}

}  // namespace orbit::app
