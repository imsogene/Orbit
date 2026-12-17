#include "pch.h"
#include "PlanetHost.h"

#include "orbit/render/renderer.h"

#include <microsoft.ui.xaml.media.dxinterop.h>   // ISwapChainPanelNative

#include <algorithm>
#include <chrono>
#include <cmath>
#include <atomic>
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

PlanetHost::PlanetHost(SwapChainPanel const& panel, std::filesystem::path maps) : panel_(panel), maps_(std::move(maps)) {
    queue_ = panel_.DispatcherQueue();
    start_renderer();
    size_token_ = panel_.SizeChanged([this](auto&&, auto&&) { update_size(); });
    scale_token_ = panel_.CompositionScaleChanged([this](auto&&, auto&&) { update_size(); });
}

PlanetHost::~PlanetHost() {
    alive_.reset();   // (work already queued to the UI thread now does nothing)
    if (retry_) {
        retry_.Stop();
    }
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

void PlanetHost::start_renderer() {
    auto renderer = std::make_unique<orbit::render::Renderer>(maps_);
    const float sx = panel_.CompositionScaleX() > 0 ? panel_.CompositionScaleX() : 1.f;
    const float sy = panel_.CompositionScaleY() > 0 ? panel_.CompositionScaleY() : 1.f;
    const auto w = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualWidth() * sx)));
    const auto h = static_cast<UINT>((std::max)(1.0, std::ceil(panel_.ActualHeight() * sy)));
    auto chain = renderer->create_swap_chain(w, h);
    renderer->set_composition_scale(sx, sy);
    winrt::check_hresult(panel_.as<ISwapChainPanelNative>()->SetSwapChain(chain.Get()));
    renderer_ = std::move(renderer);
    software_ = renderer_->software();
    {
        std::lock_guard lock(mutex_);
        width_ = w;
        height_ = h;
        scale_x_ = sx;
        scale_y_ = sy;
        changed_ = true;
    }
    thread_ = std::jthread([this](std::stop_token st) { loop(st); });
}

void PlanetHost::recover() {
    using clock = std::chrono::steady_clock;
    if (retry_) {
        retry_.Stop();
    }
    thread_.request_stop();
    if (thread_.joinable()) {
        thread_.join();
    }
    if (renderer_) {
        panel_.as<ISwapChainPanelNative>()->SetSwapChain(nullptr);
        renderer_.reset();
    }
    auto give_up = [&](std::wstring why) {
        std::lock_guard lock(mutex_);
        error_ = std::move(why);
        ::OutputDebugStringW((L"Orbit: planet rendering stopped: " + error_ + L"\n").c_str());
    };
    if (tries_ == 0) {
        // A device that keeps going (a failing GPU) isn't chased for ever: 5 losses in a minute.
        const auto now = clock::now();
        std::erase_if(losses_, [&](auto t) { return now - t > std::chrono::minutes(1); });
        losses_.push_back(now);
        if (losses_.size() > 5) {
            give_up(L"The graphics device keeps being lost");
            return;
        }
    }
    std::wstring failed;
    try {
        start_renderer();
        tries_ = 0;
        std::lock_guard lock(mutex_);
        error_.clear();
        ::OutputDebugStringW(L"Orbit: the graphics device was lost; planet rendering restarted\n");
        return;
    } catch (const std::exception& e) {
        failed = winrt::to_hstring(e.what()).c_str();
    } catch (const winrt::hresult_error& e) {
        failed = e.message().c_str();
    }
    renderer_.reset();
    // Straight after a driver reset or update the new device can fail for a moment: try again.
    if (++tries_ >= 10) {
        give_up(failed);
        return;
    }
    if (!retry_) {
        retry_ = queue_.CreateTimer();
        retry_.IsRepeating(false);
        retry_.Tick([alive = std::weak_ptr<bool>(alive_), this](auto&&, auto&&) {
            if (alive.lock()) recover();
        });
    }
    retry_.Interval(std::chrono::milliseconds(1500));
    retry_.Start();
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

void PlanetHost::set_orbit(bool on) {
    std::lock_guard lock(mutex_);
    orbit_on_ = on;
    if (!on) orbit_hover_ = -1;
    changed_ = true;
}

void PlanetHost::set_orbit_hover(int body) {
    std::lock_guard lock(mutex_);
    if (orbit_hover_ != body) changed_ = true;
    orbit_hover_ = body;
}

void PlanetHost::set_orbit_health(const std::array<float, orbit::render::kOrbitBodies>& h) {
    std::lock_guard lock(mutex_);
    if (orbit_health_ != h) changed_ = true;
    orbit_health_ = h;
}

void PlanetHost::set_script(Script script) {
    std::lock_guard lock(mutex_);
    script_ = script ? std::make_shared<Script>(std::move(script)) : nullptr;
    changed_ = true;
}

void PlanetHost::redraw() {
    std::lock_guard lock(mutex_);
    changed_ = true;
}

PlanetHost::OrbitFrame PlanetHost::orbit_frame() const {
    std::lock_guard lock(mutex_);
    return orbit_frame_;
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
    bool lost = false;                    // the graphics device went (or, in tests, is said to have)
#ifndef NDEBUG
    // Tests: ORBIT_TEST_GPU_LOSS=<seconds> acts as if the device were lost that long after the
    // first renderer starts, once per run.
    static const double fake_loss_at = [] {
        wchar_t v[32]{};
        return ::GetEnvironmentVariableW(L"ORBIT_TEST_GPU_LOSS", v, 32) ? _wtof(v) : -1.0;
    }();
    static const auto first_start = clock::now();
    static std::atomic<bool> faked{false};
#endif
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
    // the Orbit view's animation (BlackHoleWelcome._tick)
    float orbit_angle = 0.4f, orbit_clock = 0.f, orbit_go = 1.f, zoom = 0.f, zoom_v = 0.f;
    int focus = -1;
    bool orbit_was_on = false, drew_settled = false, script_was_on = false;
    auto orbit_last = clock::now();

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
            bool visible, changed, has_bg, orbit_on;
            int hover;
            std::array<float, orbit::render::kOrbitBodies> health;
            float bg[3];
            std::shared_ptr<Script> script;
            {
                std::lock_guard lock(mutex_);
                script = script_;
                orbit_on = orbit_on_;
                hover = orbit_hover_;
                health = orbit_health_;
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
            // The welcome film: the script says where everything is.
            bool orbit_idle = false;
            float script_clock = 0.f;
            if (script) {
                auto sc = (*script)(w, h, sx);
                sc.on = true;
                sc.px_per_unit = sx;
                script_clock = sc.clock;
                renderer_->set_orbit(std::move(sc));
                script_was_on = true;
            } else if (script_was_on) {
                renderer_->set_orbit({});
                script_was_on = false;
                orbit_was_on = false;
                changed = true;
            }
            // The Orbit view: move everything on, and tell the renderer where it all is.
            if (script) {
                // (the film owns the renderer's scene)
            } else if (orbit_on) {
                const float dt = orbit_was_on ? static_cast<float>((std::min)(0.06, std::chrono::duration<double>(now - orbit_last).count())) : 0.f;
                orbit_last = now;
                const bool paused = hover >= 0;
                orbit_go += ((paused ? 0.f : 1.f) - orbit_go) * (std::min)(1.f, dt * 6.f);
                if (orbit_go < 0.005f && paused) orbit_go = 0.f;
                if (!still) {   // (all turn together: the gaps never change)
                    orbit_angle += dt * orbit_go * orbit::render::kOrbitSpeed;
                    orbit_clock += dt * orbit_go;
                }
                if (paused) focus = hover;
                const float target = paused ? 1.f : 0.f;
                if (!still) {   // a soft spring, no overshoot
                    zoom_v += ((target - zoom) * 40.f - zoom_v * 12.f) * dt;
                    zoom = std::clamp(zoom + zoom_v * dt, 0.f, 1.f);
                    if (paused && std::abs(1.f - zoom) < 0.002f && std::abs(zoom_v) < 0.01f) zoom = 1.f, zoom_v = 0.f;
                } else {
                    zoom = target;
                }
                const bool settled = paused && zoom == 1.f && orbit_go == 0.f;
                orbit_idle = settled && drew_settled && !changed;   // (at rest: no frames until the pointer moves)
                drew_settled = settled;
                const float lw = static_cast<float>(w) / sx, lh = static_cast<float>(h) / sy;   // layout pixels
                const auto L = orbit::render::orbit_layout(lw, lh, orbit_angle, health);
                orbit::render::Renderer::OrbitScene sc;
                sc.on = true;
                sc.hole_x = L.hole_x * sx;
                sc.hole_y = L.hole_y * sy;
                sc.shadow = L.shadow * sy;
                sc.tilt = orbit::render::kOrbitTilt;
                sc.clock = orbit_clock;
                sc.px_per_unit = sx;
                int order[orbit::render::kOrbitBodies];
                for (int i = 0; i < orbit::render::kOrbitBodies; ++i) order[i] = i;
                std::sort(order, order + orbit::render::kOrbitBodies, [&](int a, int b) { return L.bodies[a].depth < L.bodies[b].depth; });
                for (int i : order) {
                    const auto& b = L.bodies[i];
                    sc.bodies.push_back({std::wstring(orbit::render::kOrbitPlanetIds[i]), b.x * sx, b.y * sy, b.r * sy,
                                         orbit::render::orbit_dim(health[i]), b.depth >= 0});
                }
                renderer_->set_orbit(std::move(sc));
                std::lock_guard lock(mutex_);
                orbit_frame_.on = true;
                orbit_frame_.layout = L;
                orbit_frame_.zoom = zoom;
                orbit_frame_.focus = focus;
            } else if (orbit_was_on) {
                renderer_->set_orbit({});
                std::lock_guard lock(mutex_);
                orbit_frame_.on = false;
                changed = true;
            }
            if (!script) orbit_was_on = orbit_on;
            if (orbit_idle) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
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
            const double seconds = script ? static_cast<double>(script_clock)
                                 : orbit_on ? (still ? 0.0 : static_cast<double>(orbit_clock))
                                            : still ? 0.0 : std::chrono::duration<double>(now - start).count() - paused_for;
            renderer_->render(seconds);
            spin_.store(seconds);
            waited = false;
#ifndef NDEBUG
            if (fake_loss_at >= 0 && !faked && std::chrono::duration<double>(clock::now() - first_start).count() >= fake_loss_at) {
                faked = true;
                lost = true;
                throw std::runtime_error("The graphics device was removed (test)");
            }
#endif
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
    if (!stop.stop_requested() && (lost || renderer_->device_lost())) {
        // Start again with a new device, on the UI thread (it owns the panel).
        queue_.TryEnqueue([alive = std::weak_ptr<bool>(alive_), this] {
            if (alive.lock()) recover();
        });
    }
    if (SUCCEEDED(co)) {
        ::CoUninitialize();
    }
}

}  // namespace orbit::app
