// Draws every planet off screen and checks the pictures: the disc is there and solid, the corners
// are see-through, the lit side (the light comes from the left) is brighter, Saturn has its rings.
// With ORBIT_RENDER_OUT set to a folder, it also saves each planet as a PNG there and prints the GPU
// time per frame at 1920 x 1200.
#include "test.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdio>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "orbit/render/orbit_view.h"
#include "orbit/render/renderer.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

fs::path maps_dir() {
    return fs::path(__FILE__).parent_path().parent_path() / L"assets" / L"maps";
}

struct Com {
    Com() { CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~Com() { CoUninitialize(); }
};

std::optional<fs::path> out_dir() {
    wchar_t* v = nullptr;
    size_t n = 0;
    if (_wdupenv_s(&v, &n, L"ORBIT_RENDER_OUT") != 0 || !v) {
        return std::nullopt;
    }
    fs::path p(v);
    std::free(v);
    if (p.empty()) {
        return std::nullopt;
    }
    fs::create_directories(p);
    return p;
}

bool save_png(const fs::path& path, const std::vector<std::uint8_t>& rgba, UINT w, UINT h) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr))) return false;
    // WIC's PNG encoder takes BGRA (straight alpha).
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetSize(w, h)) || FAILED(frame->SetPixelFormat(&fmt)) || fmt != GUID_WICPixelFormat32bppBGRA) return false;
    std::vector<std::uint8_t> bgra(rgba);
    for (size_t i = 0; i < bgra.size(); i += 4) std::swap(bgra[i], bgra[i + 2]);
    if (FAILED(frame->WritePixels(h, w * 4, static_cast<UINT>(bgra.size()), bgra.data()))) return false;
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

struct Px {
    int r, g, b, a;
    int lum() const { return r + g + b; }
};

Px at(const std::vector<std::uint8_t>& img, UINT w, UINT x, UINT y) {
    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
    if (x >= w || i + 3 >= img.size()) {
        orbit_test::fail(__FILE__, __LINE__, "pixel outside the picture");
        return {0, 0, 0, 0};
    }
    const auto* p = &img[i];
    return {p[0], p[1], p[2], p[3]};
}

// The average brightness of a small square round (x, y).
int lum_around(const std::vector<std::uint8_t>& img, UINT w, UINT x, UINT y) {
    int sum = 0, n = 0;
    for (UINT j = y - 6; j <= y + 6; ++j)
        for (UINT i = x - 6; i <= x + 6; ++i) {
            sum += at(img, w, i, j).lum();
            ++n;
        }
    return sum / n;
}

}  // namespace

// The average brightness of the disc's left and right halves (x < -0.15 R and x > 0.15 R), over
// several turns so a map's own bright and dark patches even out.
void halves(orbit::render::Renderer& r, UINT W, UINT H, float rad, int& left, int& right) {
    long long l = 0, rr = 0, nl = 0, nr = 0;
    for (double t : {0.0, 6.0, 12.0, 18.0}) {
        const auto img = r.render_offscreen(W, H, t);
        for (UINT y = 0; y < H; y += 2)
            for (UINT x = 0; x < W; x += 2) {
                const float dx = (x - W / 2.f) / rad, dy = (y - H / 2.f) / rad;
                if (dx * dx + dy * dy > 0.85f) continue;
                const int v = at(img, W, x, y).lum();
                if (dx < -0.15f) { l += v; ++nl; }
                if (dx > 0.15f) { rr += v; ++nr; }
            }
    }
    left = static_cast<int>(l / (std::max)(1LL, nl));
    right = static_cast<int>(rr / (std::max)(1LL, nr));
}

TEST(render_every_planet) {
    Com com;
    orbit::render::Renderer r(maps_dir());
    const auto out = out_dir();
    constexpr UINT W = 768, H = 768;
    // Default placement: centre, radius 0.34 of the smaller side (0.6 of that for a ringed planet).
    const UINT cx = W / 2, cy = H / 2;
    for (const auto& p : orbit::render::planet_catalog()) {
        const float radf = 0.34f * W * (p.ringed ? 0.6f : 1.f);
        const UINT rad = static_cast<UINT>(radf);
        r.set_planet(p.id);
        const auto img = r.render_offscreen(W, H, 3.0);
        CHECK_EQ(img.size(), static_cast<size_t>(W) * H * 4);
        const Px centre = at(img, W, cx, cy);
        CHECK(centre.a == 255);                          // the disc is solid
        CHECK(at(img, W, cx - rad / 2, cy).a == 255);
        CHECK(at(img, W, cx, cy - rad / 2).a == 255);
        // Corners see-through (the Sun's wide corona may leave a trace of 1-2 / 255 there).
        const int corner_max = p.surface == orbit::render::Surface::Sun ? 3 : 0;
        CHECK(at(img, W, 2, 2).a <= corner_max);
        CHECK(at(img, W, W - 3, H - 3).a <= corner_max);
        if (p.surface != orbit::render::Surface::Sun) {
            int left = 0, right = 0;
            halves(r, W, H, radf, left, right);
            if (!(left > right * 1.1)) {
                std::wprintf(L"    %s: left %d, right %d\n", std::wstring(p.name).c_str(), left, right);
            }
            CHECK(left > right * 1.1);                   // the light comes from the left
            CHECK(left > 60);                            // and the lit side isn't black
        } else {
            CHECK(centre.lum() > 300);                   // the Sun glows
        }
        if (p.ringed) {
            // The rings (1.24 to 2.27 radii) cross the planet's centre line on both sides.
            CHECK(at(img, W, cx + rad * 18 / 10, cy).a > 0);
            CHECK(at(img, W, cx - rad * 18 / 10, cy).a > 0);
            CHECK(at(img, W, cx + rad * 24 / 10, cy).a == 0);   // and end there
        }
        if (out) {
            CHECK(save_png(*out / (std::wstring(p.id) + L".png"), img, W, H));
        }
    }
    if (out) {
        std::printf("    renderer: %s\n", r.software() ? "WARP (software)" : "GPU");
        for (const wchar_t* id : {L"ocean", L"saturn", L"sun", L"moon", L"rock"}) {
            r.set_planet(id);
            std::wprintf(L"    %-8s %.3f ms per frame at 1920 x 1200 (GPU)\n", id, r.measure_frame_ms(1920, 1200, 120));
        }
    }
}

TEST(render_unknown_planet_is_refused) {
    Com com;
    orbit::render::Renderer r(maps_dir());
    bool threw = false;
    try {
        r.set_planet(L"vulcan");
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(r.planet().id == L"ocean");                    // unchanged
}

// The Orbit view: the hole's shadow is dark, its disc glows beside it, the planets in front are drawn
// over everything, the stars are sprinkled round. Saved as orbit.png with ORBIT_RENDER_OUT.
TEST(render_orbit_view) {
    Com com;
    orbit::render::Renderer r(maps_dir());
    constexpr UINT W = 1280, H = 800;
    r.set_background(6 / 255.f, 6 / 255.f, 9 / 255.f);
    std::array<float, orbit::render::kOrbitBodies> health{};
    health.fill(-1.f);
    health[1] = 0.3f;   // (one neglected section: drifts out and dims)
    const auto L = orbit::render::orbit_layout(static_cast<float>(W), static_cast<float>(H), 0.4f, health);
    orbit::render::Renderer::OrbitScene sc;
    sc.on = true;
    sc.hole_x = L.hole_x;
    sc.hole_y = L.hole_y;
    sc.shadow = L.shadow;
    sc.tilt = orbit::render::kOrbitTilt;
    sc.clock = 2.f;
    {   // ORBIT_RENDER_CLOCK=<seconds> draws another moment (to look at the twinkle and glints)
        wchar_t* v = nullptr;
        size_t n = 0;
        if (_wdupenv_s(&v, &n, L"ORBIT_RENDER_CLOCK") == 0 && v) {
            sc.clock = static_cast<float>(_wtof(v));
            free(v);
        }
        // ORBIT_RENDER_PAN=<x>,<y>: the sky moved on that far (the welcome film's flight)
        if (_wdupenv_s(&v, &n, L"ORBIT_RENDER_PAN") == 0 && v) {
            wchar_t* end = nullptr;
            sc.pan_x = static_cast<float>(std::wcstod(v, &end));
            if (end && *end == L',') sc.pan_y = static_cast<float>(std::wcstod(end + 1, nullptr));
            free(v);
        }
    }
    std::vector<int> order(orbit::render::kOrbitBodies);
    for (int i = 0; i < orbit::render::kOrbitBodies; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return L.bodies[a].depth < L.bodies[b].depth; });
    for (int i : order) {
        const auto& b = L.bodies[i];
        sc.bodies.push_back({std::wstring(orbit::render::kOrbitPlanetIds[i]), b.x, b.y, b.r, orbit::render::orbit_dim(health[i]), b.depth >= 0});
    }
    r.set_orbit(sc);
    const auto img = r.render_offscreen(W, H, 2.0);
    const UINT hx = static_cast<UINT>(L.hole_x), hy = static_cast<UINT>(L.hole_y);
    CHECK(at(img, W, hx, hy).a == 255);
    CHECK(at(img, W, hx, hy).lum() < 40);                       // the shadow
    // the disc: something bright along its line (tilted -20 degrees: up to the right), 2.5-4 shadows out
    int brightest = 0;
    for (float k = 2.0f; k <= 4.0f; k += 0.1f)
        for (int side : {-1, 1}) {
            const float dx = side * k * L.shadow * std::cos(orbit::render::kOrbitTilt), dy = side * k * L.shadow * std::sin(orbit::render::kOrbitTilt);
            brightest = (std::max)(brightest, at(img, W, static_cast<UINT>(hx + dx), static_cast<UINT>(hy + dy)).lum());
        }
    CHECK(brightest > 250);
    // a planet in front: its middle is drawn (solid, not the page colour)
    const auto& front = L.bodies[order.back()];
    CHECK(at(img, W, static_cast<UINT>(front.x), static_cast<UINT>(front.y)).lum() > 30);
    if (const auto out = out_dir()) {
        CHECK(save_png(*out / L"orbit.png", img, W, H));
        std::printf("    orbit view: %.3f ms per frame at 1920 x 1200 (GPU)\n", r.measure_frame_ms(1920, 1200, 60));
    }
}

// The welcome film's sky: no hole, the view flown on (panned) at 150% scaling, a lone star flaring,
// and the stars streaming at warp. Saved as welcome_sky.png and welcome_warp.png with ORBIT_RENDER_OUT.
TEST(render_welcome_sky) {
    Com com;
    orbit::render::Renderer r(maps_dir());
    constexpr UINT W = 1920, H = 1200;
    r.set_background(6 / 255.f, 6 / 255.f, 9 / 255.f);
    orbit::render::Renderer::OrbitScene sc;
    sc.on = true;
    sc.hole_x = W / 2.f;
    sc.hole_y = H / 2.f;
    sc.shadow = 0;   // (no hole yet)
    sc.px_per_unit = 1.5f;
    sc.clock = 15.4f;
    sc.pan_x = 557 * 1.5f;   // (where the film is at 15.4 s)
    sc.pan_y = 123 * 1.5f;
    sc.hero_x = W * 0.5f;
    sc.hero_y = H * 0.4f;
    sc.hero = 1.f;
    sc.hero_flare = 1.f;
    sc.bodies.push_back({L"rust", W * 0.3f, H * 0.5f, 300.f, 0.f, true});
    r.set_orbit(sc);
    const auto img = r.render_offscreen(W, H, 2.0);
    // the lone star is bright, Mars is drawn, and nothing is left black where the hole would be
    CHECK(at(img, W, W / 2, static_cast<UINT>(H * 0.4f)).lum() > 200);
    CHECK(at(img, W, static_cast<UINT>(W * 0.3f), H / 2).lum() > 30);
    CHECK(at(img, W, W / 2, H / 2).a == 255);
    // no stray lines: across the sky, no more than a few percent of pixels are bright
    int bright = 0, total = 0;
    for (UINT y = 0; y < H; y += 3)
        for (UINT x = static_cast<UINT>(W * 0.55f); x < W; x += 3) {
            ++total;
            if (at(img, W, x, y).lum() > 120) ++bright;
        }
    CHECK(bright * 100 < total * 2);
    const auto out = out_dir();
    if (out) CHECK(save_png(*out / L"welcome_sky.png", img, W, H));
    sc.warp = 0.25f;
    sc.warp_x = W / 2.f;
    sc.warp_y = H / 2.f;
    sc.hero = 0;
    sc.bodies.clear();
    r.set_orbit(sc);
    const auto warp = r.render_offscreen(W, H, 2.0);
    CHECK(at(warp, W, W / 2, H / 2).a == 255);
    if (out) CHECK(save_png(*out / L"welcome_warp.png", warp, W, H));
}
