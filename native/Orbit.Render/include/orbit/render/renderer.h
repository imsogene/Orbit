#pragma once
// The 3D planet renderer (Direct3D 11). One planet at a time, drawn as a lit sphere with its maps,
// its atmosphere glow and (Saturn) its rings, onto a transparent background so the page shows
// round it. It draws either to a swap chain made for a WinUI SwapChainPanel, or off screen (tests,
// pictures).
//
// Threading: create it on any thread; after that, use it from one thread at a time (the render
// thread). COM must be initialised on the threads that call set_planet (WIC loads the maps).
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "orbit/render/placement.h"
#include "orbit/render/planets.h"

namespace orbit::render {

class Renderer {
public:
    // maps: the folder with the planet textures (assets/maps). Throws std::runtime_error when no
    // Direct3D 11 device can be made at all (it falls back to the WARP software renderer first).
    explicit Renderer(std::filesystem::path maps);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool software() const { return software_; }   // running on WARP (no usable GPU)
    // The graphics device has gone (the driver was reset, updated or crashed, or the GPU was
    // removed). Nothing more can be drawn with this renderer: make a new one.
    bool device_lost() const { return device_ && device_->GetDeviceRemovedReason() != S_OK; }
    ID3D11Device* device() const { return device_.Get(); }

    // A flip-model swap chain for SwapChainPanel::SetSwapChain (premultiplied alpha, frame latency 1,
    // waitable). The renderer draws into it from now on. Sizes are physical pixels.
    Microsoft::WRL::ComPtr<IDXGISwapChain1> create_swap_chain(UINT width, UINT height);
    HANDLE frame_waitable() const { return waitable_; }
    void resize(UINT width, UINT height);                  // physical pixels
    void set_composition_scale(float sx, float sy);        // the panel's CompositionScale (DPI)

    void set_planet(std::wstring_view id);                 // loads its maps the first time
    const PlanetSpec& planet() const { return *planet_; }
    void set_placement(const Placement& p) { placement_ = p; }
    // What's behind the planet: an sRGB colour (0..1) painted by the renderer itself, or see-through
    // (the default). WinUI shows a SwapChainPanel's see-through parts over the window's plain
    // backdrop, not over the XAML behind it, so pages with a coloured background pass it here.
    void set_background(float r, float g, float b) { background_ = {r, g, b, 1.f}; }
    void set_transparent_background() { background_ = {0.f, 0.f, 0.f, 0.f}; }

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
    };
    void set_orbit(OrbitScene scene) { orbit_ = std::move(scene); }

    // Draws the planet as it is `seconds` into its spin, to the swap chain, and presents (vsync).
    void render(double seconds);

    // Draws off screen: straight-alpha RGBA, top row first, width * height * 4 bytes.
    std::vector<std::uint8_t> render_offscreen(UINT width, UINT height, double seconds);

    // GPU time per frame in milliseconds: `frames` frames drawn off screen at width x height (no
    // read-back), timed with GPU timestamp queries.
    double measure_frame_ms(UINT width, UINT height, int frames);

private:
    struct Maps;
    struct Mesh {
        Microsoft::WRL::ComPtr<ID3D11Buffer> vertices, indices;
        UINT index_count = 0;
    };

    void create_device();
    void create_pipeline();
    void create_meshes();
    void ensure_targets(UINT width, UINT height);
    void draw_scene(ID3D11RenderTargetView* target, UINT width, UINT height, double seconds, bool straight);
    void draw_planet(const PlanetSpec& p, float cx, float cy, float radius_px, UINT width, UINT height, double seconds, float dim);
    void draw_orbit(UINT width, UINT height, double seconds);
    const Maps& maps_for(const PlanetSpec& p);
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> load_map(const std::wstring& file, bool srgb);
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> solid(std::uint32_t rgba);

    std::filesystem::path maps_dir_;
    bool software_ = false;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> back_buffer_rtv_;
    HANDLE waitable_ = nullptr;
    UINT swap_w_ = 0, swap_h_ = 0;

    // Scene targets (linear HDR, multisampled), resolved, at the current size.
    UINT target_w_ = 0, target_h_ = 0, samples_ = 1;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_, resolved_, depth_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> scene_rtv_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth_dsv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> resolved_srv_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> planet_vs_, ring_vs_, halo_vs_, final_vs_, sky_vs_, hole_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> planet_ps_, ring_ps_, halo_ps_, final_ps_, sky_ps_, hole_ps_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> frame_cb_, halo_cb_, final_cb_, orbit_cb_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster_back_, raster_none_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_write_, depth_read_, depth_off_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_opaque_, blend_over_;
    Mesh sphere_, ring_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> white_, black_;

    std::map<std::wstring, std::unique_ptr<Maps>, std::less<>> maps_;
    const PlanetSpec* planet_ = nullptr;
    OrbitScene orbit_;
    Placement placement_;
    struct { float r, g, b, a; } background_{0.f, 0.f, 0.f, 0.f};   // sRGB, a = 1: opaque
    std::uint32_t frame_ = 0;
};

}  // namespace orbit::render
