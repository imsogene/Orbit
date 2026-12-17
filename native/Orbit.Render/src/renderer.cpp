#include "orbit/render/renderer.h"

#include <DirectXMath.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

// Compiled shaders (FxCompile writes these headers into the intermediate folder).
#include "final_ps.h"
#include "final_vs.h"
#include "halo_ps.h"
#include "halo_vs.h"
#include "hole_ps.h"
#include "hole_vs.h"
#include "sky_ps.h"
#include "sky_vs.h"
#include "planet_ps.h"
#include "planet_vs.h"
#include "ring_ps.h"
#include "ring_vs.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace orbit::render {
namespace {

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "%s failed (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(msg);
    }
}

// Keep in step with FrameConstants in shaders/common.hlsli.
struct FrameConstants {
    XMFLOAT4X4 view_proj;
    XMFLOAT4X4 world;
    XMFLOAT4X4 world_inv;
    XMFLOAT4X4 inv_view_proj;
    XMFLOAT4 camera_pos;
    XMFLOAT4 light_dir;
    XMFLOAT4 light_obj;
    XMFLOAT4 air;
    XMFLOAT4 params;
    XMFLOAT4 halo;
    XMFLOAT4 ring_tint;
    XMFLOAT4 extra;
    XMFLOAT4 viewport;
    XMFLOAT4 fade;
};
static_assert(sizeof(FrameConstants) == 4 * 64 + 10 * 16, "FrameConstants must match common.hlsli");

// Keep in step with OrbitConstants in shaders/orbit.hlsli.
struct OrbitConstants {
    XMFLOAT4 hole;    // centre (px), shadow radius (px), tilt
    XMFLOAT4 clock;   // time, star cell (px), the view's slope over the disc, march steps
    XMFLOAT4 page;    // page colour (linear), px per layout pixel
    XMFLOAT4 fx;      // sky brightness, pan (px), warp
    XMFLOAT4 warp;    // the point the stars stream from (px)
    XMFLOAT4 hero;    // a lone star: position (px), flare, brightness
};
static_assert(sizeof(OrbitConstants) == 6 * 16, "OrbitConstants must match orbit.hlsli");

struct QuadConstants {
    XMFLOAT4 rect;
};
struct FinalConstants {
    XMFLOAT4 mode;
};

constexpr float kFovY = XMConvertToRadians(20.0f);
// The light, as the Python app's PlanetSpin.LIGHT (-0.48, 0.34, 0.81), whose y points down the
// screen; here y points up.
const XMFLOAT3 kLight{-0.48f, -0.34f, 0.81f};

constexpr DXGI_FORMAT kSceneFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;

float srgb_to_linear(float c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

}  // namespace

struct Renderer::Maps {
    ComPtr<ID3D11ShaderResourceView> albedo, normal, specular, clouds, lights, ring;
};

Renderer::Renderer(std::filesystem::path maps) : maps_dir_(std::move(maps)) {
    create_device();
    create_pipeline();
    create_meshes();
    white_ = solid(0xFFFFFFFFu);
    black_ = solid(0xFF000000u);
    set_planet(L"ocean");
}

Renderer::~Renderer() {
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    // The waitable object belongs to the swap chain (released with it).
}

void Renderer::create_device() {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    // The debug layer, when the Graphics Tools are installed (otherwise device creation fails with it).
    {
        ComPtr<ID3D11Device> d;
        ComPtr<ID3D11DeviceContext> c;
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags | D3D11_CREATE_DEVICE_DEBUG,
                                        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &d, nullptr, &c))) {
            device_ = d;
            context_ = c;
            return;
        }
    }
#endif
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                                   D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        // No usable GPU (very old driver, some remote sessions): the software renderer.
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &device_, nullptr, &context_);
        check(hr, "D3D11CreateDevice (WARP)");
        software_ = true;
    }
}

void Renderer::create_pipeline() {
    check(device_->CreateVertexShader(g_planet_vs, sizeof g_planet_vs, nullptr, &planet_vs_), "planet VS");
    check(device_->CreatePixelShader(g_planet_ps, sizeof g_planet_ps, nullptr, &planet_ps_), "planet PS");
    check(device_->CreateVertexShader(g_ring_vs, sizeof g_ring_vs, nullptr, &ring_vs_), "ring VS");
    check(device_->CreatePixelShader(g_ring_ps, sizeof g_ring_ps, nullptr, &ring_ps_), "ring PS");
    check(device_->CreateVertexShader(g_halo_vs, sizeof g_halo_vs, nullptr, &halo_vs_), "halo VS");
    check(device_->CreatePixelShader(g_halo_ps, sizeof g_halo_ps, nullptr, &halo_ps_), "halo PS");
    check(device_->CreateVertexShader(g_final_vs, sizeof g_final_vs, nullptr, &final_vs_), "final VS");
    check(device_->CreatePixelShader(g_final_ps, sizeof g_final_ps, nullptr, &final_ps_), "final PS");
    check(device_->CreateVertexShader(g_sky_vs, sizeof g_sky_vs, nullptr, &sky_vs_), "sky VS");
    check(device_->CreatePixelShader(g_sky_ps, sizeof g_sky_ps, nullptr, &sky_ps_), "sky PS");
    check(device_->CreateVertexShader(g_hole_vs, sizeof g_hole_vs, nullptr, &hole_vs_), "hole VS");
    check(device_->CreatePixelShader(g_hole_ps, sizeof g_hole_ps, nullptr, &hole_ps_), "hole PS");

    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    check(device_->CreateInputLayout(layout, 1, g_planet_vs, sizeof g_planet_vs, &layout_), "input layout");

    auto make_cb = [&](UINT size, ComPtr<ID3D11Buffer>& out) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = size;
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        check(device_->CreateBuffer(&d, nullptr, &out), "constant buffer");
    };
    make_cb(sizeof(FrameConstants), frame_cb_);
    make_cb(sizeof(QuadConstants), halo_cb_);
    make_cb(sizeof(FinalConstants), final_cb_);
    make_cb(sizeof(OrbitConstants), orbit_cb_);

    D3D11_SAMPLER_DESC s{};
    s.Filter = D3D11_FILTER_ANISOTROPIC;
    s.MaxAnisotropy = 8;
    s.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;     // round the equator
    s.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;    // not over the poles
    s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    s.ComparisonFunc = D3D11_COMPARISON_NEVER;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    check(device_->CreateSamplerState(&s, &sampler_), "sampler");

    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID;
    r.CullMode = D3D11_CULL_BACK;
    r.FrontCounterClockwise = TRUE;   // the meshes wind counter-clockwise seen from outside
    r.DepthClipEnable = TRUE;
    r.MultisampleEnable = TRUE;
    r.AntialiasedLineEnable = FALSE;
    check(device_->CreateRasterizerState(&r, &raster_back_), "rasterizer");
    r.CullMode = D3D11_CULL_NONE;
    check(device_->CreateRasterizerState(&r, &raster_none_), "rasterizer (no cull)");

    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_LESS;
    check(device_->CreateDepthStencilState(&ds, &depth_write_), "depth (write)");
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    check(device_->CreateDepthStencilState(&ds, &depth_read_), "depth (read)");
    ds.DepthEnable = FALSE;
    check(device_->CreateDepthStencilState(&ds, &depth_off_), "depth (off)");

    D3D11_BLEND_DESC b{};
    b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    check(device_->CreateBlendState(&b, &blend_opaque_), "blend (opaque)");
    auto& rt = b.RenderTarget[0];
    rt.BlendEnable = TRUE;   // premultiplied "over"
    rt.SrcBlend = D3D11_BLEND_ONE;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    check(device_->CreateBlendState(&b, &blend_over_), "blend (over)");
}

void Renderer::create_meshes() {
    // A UV sphere fine enough that its outline stays round on a 4K screen (256 x 128 segments: at a
    // 1000-pixel radius the flat sides are under a tenth of a pixel deep). Counter-clockwise outside.
    constexpr int kSlices = 256, kStacks = 128;
    std::vector<XMFLOAT3> v;
    v.reserve((kSlices + 1) * (kStacks + 1));
    for (int i = 0; i <= kStacks; ++i) {
        const float theta = XM_PI * static_cast<float>(i) / kStacks;   // 0 = north pole
        for (int j = 0; j <= kSlices; ++j) {
            const float phi = XM_2PI * static_cast<float>(j) / kSlices;
            v.push_back({std::sin(theta) * std::sin(phi), std::cos(theta), std::sin(theta) * std::cos(phi)});
        }
    }
    std::vector<std::uint16_t> idx;
    idx.reserve(kSlices * kStacks * 6);
    for (int i = 0; i < kStacks; ++i) {
        for (int j = 0; j < kSlices; ++j) {
            const auto a = static_cast<std::uint16_t>(i * (kSlices + 1) + j);
            const auto b = static_cast<std::uint16_t>((i + 1) * (kSlices + 1) + j);
            const auto c = static_cast<std::uint16_t>(a + 1);
            const auto d = static_cast<std::uint16_t>(b + 1);
            idx.insert(idx.end(), {a, b, c, c, b, d});
        }
    }
    static_assert((kSlices + 1) * (kStacks + 1) <= 65535, "16-bit indices");

    auto upload = [&](const void* data, UINT bytes, UINT bind, ComPtr<ID3D11Buffer>& out) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = bytes;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        d.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA init{data, 0, 0};
        check(device_->CreateBuffer(&d, &init, &out), "mesh buffer");
    };
    upload(v.data(), static_cast<UINT>(v.size() * sizeof v[0]), D3D11_BIND_VERTEX_BUFFER, sphere_.vertices);
    upload(idx.data(), static_cast<UINT>(idx.size() * sizeof idx[0]), D3D11_BIND_INDEX_BUFFER, sphere_.indices);
    sphere_.index_count = static_cast<UINT>(idx.size());

    // Saturn's rings: a flat annulus in the planet's equator plane (object y = 0).
    constexpr int kRingSegments = 512;
    std::vector<XMFLOAT3> rv;
    std::vector<std::uint16_t> ri;
    for (int j = 0; j <= kRingSegments; ++j) {
        const float phi = XM_2PI * static_cast<float>(j) / kRingSegments;
        const float s = std::sin(phi), c = std::cos(phi);
        rv.push_back({s * kRingInner * 0.995f, 0.f, c * kRingInner * 0.995f});
        rv.push_back({s * kRingOuter * 1.005f, 0.f, c * kRingOuter * 1.005f});
    }
    for (int j = 0; j < kRingSegments; ++j) {
        const auto a = static_cast<std::uint16_t>(2 * j);
        ri.insert(ri.end(), {a, static_cast<std::uint16_t>(a + 1), static_cast<std::uint16_t>(a + 2),
                             static_cast<std::uint16_t>(a + 2), static_cast<std::uint16_t>(a + 1),
                             static_cast<std::uint16_t>(a + 3)});
    }
    upload(rv.data(), static_cast<UINT>(rv.size() * sizeof rv[0]), D3D11_BIND_VERTEX_BUFFER, ring_.vertices);
    upload(ri.data(), static_cast<UINT>(ri.size() * sizeof ri[0]), D3D11_BIND_INDEX_BUFFER, ring_.indices);
    ring_.index_count = static_cast<UINT>(ri.size());
}

ComPtr<ID3D11ShaderResourceView> Renderer::solid(std::uint32_t rgba) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 1;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{&rgba, 4, 4};
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&d, &init, &tex), "solid texture");
    ComPtr<ID3D11ShaderResourceView> srv;
    check(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv), "solid texture view");
    return srv;
}

ComPtr<ID3D11ShaderResourceView> Renderer::load_map(const std::wstring& file, bool srgb) {
    const auto path = maps_dir_ / file;
    ComPtr<IWICImagingFactory> wic;
    check(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)),
          "WIC factory (is COM initialised on this thread?)");
    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                &decoder);
    if (FAILED(hr)) {
        throw std::runtime_error("Couldn't open the planet map " + path.string());
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(0, &frame), "WIC frame");
    ComPtr<IWICFormatConverter> conv;
    check(wic->CreateFormatConverter(&conv), "WIC converter");
    check(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                           WICBitmapPaletteTypeCustom),
          "WIC convert");
    UINT w = 0, h = 0;
    check(conv->GetSize(&w, &h), "WIC size");
    std::vector<std::uint8_t> px(static_cast<size_t>(w) * h * 4);
    check(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()), "WIC pixels");

    // Full mip chain, made on the GPU (gamma-correct for sRGB maps).
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 0;
    d.ArraySize = 1;
    d.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&d, nullptr, &tex), "map texture");
    context_->UpdateSubresource(tex.Get(), 0, nullptr, px.data(), w * 4, 0);
    ComPtr<ID3D11ShaderResourceView> srv;
    check(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv), "map view");
    context_->GenerateMips(srv.Get());
    return srv;
}

const Renderer::Maps& Renderer::maps_for(const PlanetSpec& p) {
    if (auto it = maps_.find(p.id); it != maps_.end()) {
        return *it->second;
    }
    auto m = std::make_unique<Maps>();
    const std::wstring id(p.id);
    m->albedo = load_map(id + L".jpg", true);
    if (p.surface == Surface::Earth) {
        m->normal = load_map(id + L"_normal.jpg", false);
        m->specular = load_map(id + L"_specular.jpg", false);
        m->clouds = load_map(id + L"_clouds.jpg", false);
        m->lights = load_map(id + L"_lights.jpg", true);
    }
    if (p.ringed) {
        m->ring = load_map(id + L"_ring.png", true);
    }
    auto& ref = *m;
    maps_.emplace(id, std::move(m));
    return ref;
}

void Renderer::set_planet(std::wstring_view id) {
    const PlanetSpec* p = find_planet(id);
    if (!p) {
        throw std::invalid_argument("Unknown planet");
    }
    maps_for(*p);
    planet_ = p;
}

ComPtr<IDXGISwapChain1> Renderer::create_swap_chain(UINT width, UINT height) {
    width = (std::max)(1u, width);
    height = (std::max)(1u, height);
    ComPtr<IDXGIDevice> dxgi_device;
    check(device_.As(&dxgi_device), "IDXGIDevice");
    ComPtr<IDXGIAdapter> adapter;
    check(dxgi_device->GetAdapter(&adapter), "adapter");
    ComPtr<IDXGIFactory2> factory;
    check(adapter->GetParent(IID_PPV_ARGS(&factory)), "DXGI factory");

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = width;
    d.Height = height;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    back_buffer_rtv_.Reset();
    swap_chain_.Reset();
    check(factory->CreateSwapChainForComposition(device_.Get(), &d, nullptr, &swap_chain_), "swap chain");
    ComPtr<IDXGISwapChain2> sc2;
    check(swap_chain_.As(&sc2), "IDXGISwapChain2");
    check(sc2->SetMaximumFrameLatency(1), "frame latency");
    waitable_ = sc2->GetFrameLatencyWaitableObject();
    swap_w_ = width;
    swap_h_ = height;
    return swap_chain_;
}

void Renderer::resize(UINT width, UINT height) {
    width = (std::max)(1u, width);
    height = (std::max)(1u, height);
    if (!swap_chain_ || (width == swap_w_ && height == swap_h_)) {
        return;
    }
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    back_buffer_rtv_.Reset();
    check(swap_chain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN,
                                     DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT),
          "ResizeBuffers");
    swap_w_ = width;
    swap_h_ = height;
}

void Renderer::set_composition_scale(float sx, float sy) {
    if (!swap_chain_ || sx <= 0.f || sy <= 0.f) {
        return;
    }
    ComPtr<IDXGISwapChain2> sc2;
    check(swap_chain_.As(&sc2), "IDXGISwapChain2");
    // The buffers are physical pixels; the panel lays out in effective pixels.
    DXGI_MATRIX_3X2_F m{1.f / sx, 0.f, 0.f, 1.f / sy, 0.f, 0.f};
    check(sc2->SetMatrixTransform(&m), "SetMatrixTransform");
}

void Renderer::ensure_targets(UINT width, UINT height) {
    if (scene_ && width == target_w_ && height == target_h_) {
        return;
    }
    scene_rtv_.Reset();
    depth_dsv_.Reset();
    resolved_srv_.Reset();
    scene_.Reset();
    resolved_.Reset();
    depth_.Reset();

    // 4x multisampling when the device has it for these formats (smooth edges on the planet and rings).
    samples_ = 1;
    for (UINT s : {4u, 2u}) {
        UINT q1 = 0, q2 = 0;
        if (SUCCEEDED(device_->CheckMultisampleQualityLevels(kSceneFormat, s, &q1)) && q1 > 0 &&
            SUCCEEDED(device_->CheckMultisampleQualityLevels(kDepthFormat, s, &q2)) && q2 > 0) {
            samples_ = s;
            break;
        }
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = kSceneFormat;
    d.SampleDesc.Count = samples_;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    check(device_->CreateTexture2D(&d, nullptr, &scene_), "scene target");
    check(device_->CreateRenderTargetView(scene_.Get(), nullptr, &scene_rtv_), "scene view");

    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    check(device_->CreateTexture2D(&d, nullptr, &resolved_), "resolved target");
    check(device_->CreateShaderResourceView(resolved_.Get(), nullptr, &resolved_srv_), "resolved view");

    d.Format = kDepthFormat;
    d.SampleDesc.Count = samples_;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    check(device_->CreateTexture2D(&d, nullptr, &depth_), "depth target");
    check(device_->CreateDepthStencilView(depth_.Get(), nullptr, &depth_dsv_), "depth view");

    target_w_ = width;
    target_h_ = height;
}

void Renderer::draw_scene(ID3D11RenderTargetView* target, UINT width, UINT height, double seconds, bool straight) {
    ensure_targets(width, height);
    const float w = static_cast<float>(width), h = static_cast<float>(height);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    FinalConstants fin{{straight ? 1.f : 0.f, 0.f, 0.f, 0.f}};
    check(context_->Map(final_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map final");
    std::memcpy(mapped.pData, &fin, sizeof fin);
    context_->Unmap(final_cb_.Get(), 0);

    // --- scene (linear, premultiplied, multisampled) ---
    // The background: see-through, or the page's colour (in linear light, opaque).
    const float clear[4] = {srgb_to_linear(background_.r) * background_.a, srgb_to_linear(background_.g) * background_.a,
                            srgb_to_linear(background_.b) * background_.a, background_.a};
    context_->ClearRenderTargetView(scene_rtv_.Get(), clear);
    ID3D11RenderTargetView* rtv = scene_rtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, depth_dsv_.Get());
    const D3D11_VIEWPORT vp{0.f, 0.f, w, h, 0.f, 1.f};
    context_->RSSetViewports(1, &vp);

    if (orbit_.on) {
        draw_orbit(width, height, seconds);
    } else {
        // A ringed planet is drawn at the placement's ring scale (0.6 by default, so its rings fit
        // where the planet would, as in the Python app).
        const float ring_scale = planet_->ringed ? placement_.ring_scale : 1.f;
        const float radius_px = (std::max)(1.f, placement_.radius * ring_scale * (std::min)(w, h));
        draw_planet(*planet_, placement_.center_x * w, placement_.center_y * h, radius_px, width, height, seconds, placement_.dim);
    }

    // --- resolve, then to the 8-bit target ---
    ID3D11ShaderResourceView* none[6] = {};
    context_->PSSetShaderResources(0, 6, none);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    if (samples_ > 1) {
        context_->ResolveSubresource(resolved_.Get(), 0, scene_.Get(), 0, kSceneFormat);
    } else {
        context_->CopyResource(resolved_.Get(), scene_.Get());
    }
    const float blend_factor[4] = {0.f, 0.f, 0.f, 0.f};
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->OMSetBlendState(blend_opaque_.Get(), blend_factor, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(depth_off_.Get(), 0);
    context_->RSSetState(raster_none_.Get());
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* fcbs[2] = {frame_cb_.Get(), final_cb_.Get()};
    context_->PSSetConstantBuffers(0, 2, fcbs);
    ID3D11ShaderResourceView* scene_srv = resolved_srv_.Get();
    context_->PSSetShaderResources(0, 1, &scene_srv);
    context_->VSSetShader(final_vs_.Get(), nullptr, 0);
    context_->PSSetShader(final_ps_.Get(), nullptr, 0);
    context_->Draw(3, 0);
    context_->PSSetShaderResources(0, 1, none);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
}

// One planet: its glow, the lit sphere, its rings. Its own camera looks straight at it, the
// projection shifted so it sits at (cx, cy) without being seen at an angle.
void Renderer::draw_planet(const PlanetSpec& p, float cx, float cy, float radius_px, UINT width, UINT height, double seconds,
                           float dim) {
    const Maps& maps = maps_for(p);
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    radius_px = (std::max)(1.f, radius_px);
    const float s = radius_px / (h * 0.5f);                       // radius in NDC (y)
    const float t = std::tan(kFovY * 0.5f);
    const float dist = std::sqrt(1.f + 1.f / (s * t * s * t));    // camera distance for that size
    const XMMATRIX view = XMMatrixLookAtRH(XMVectorSet(0, 0, dist, 1), XMVectorZero(), XMVectorSet(0, 1, 0, 0));
    const float near_z = (std::max)(0.05f, dist - kRingOuter - 0.5f);
    const float far_z = dist + kRingOuter + 0.5f;
    const float ox = cx / w * 2.f - 1.f, oy = 1.f - cy / h * 2.f;
    const XMMATRIX proj = XMMatrixPerspectiveFovRH(kFovY, w / h, near_z, far_z) * XMMatrixTranslation(ox, oy, 0.f);

    // The planet: turned on its axis, then tipped (north pole towards the viewer by kTilt).
    const double day = static_cast<double>(p.day_seconds);
    const float turn = static_cast<float>(std::fmod(seconds, day) / day) * XM_2PI;
    const XMMATRIX world = XMMatrixRotationY(turn) * XMMatrixRotationX(kTilt);
    const XMMATRIX world_inv = XMMatrixTranspose(world);   // a pure rotation
    const XMMATRIX world_view = world * view;               // object -> view space

    FrameConstants fc{};
    // Everything is lit and shaded in view space, so the shaders get world*view as "World".
    XMStoreFloat4x4(&fc.world, world_view);
    XMStoreFloat4x4(&fc.world_inv, XMMatrixInverse(nullptr, world_view));
    XMStoreFloat4x4(&fc.view_proj, proj);
    XMStoreFloat4x4(&fc.inv_view_proj, XMMatrixInverse(nullptr, proj));
    fc.camera_pos = {0.f, 0.f, 0.f, 1.f};                  // view space: the camera is the origin
    const XMVECTOR light = XMVector3Normalize(XMLoadFloat3(&kLight));
    XMStoreFloat4(&fc.light_dir, light);
    XMStoreFloat4(&fc.light_obj, XMVector3Normalize(XMVector3TransformNormal(light, world_inv)));
    auto lin = [](Rgb c) { return XMFLOAT3{srgb_to_linear(c.r), srgb_to_linear(c.g), srgb_to_linear(c.b)}; };
    fc.air = {p.air.r, p.air.g, p.air.b, p.air_k};
    const float surface = p.surface == Surface::Sun ? 2.f : p.surface == Surface::Earth ? 1.f : 0.f;
    fc.params = {p.gain, surface, p.ringed ? 1.f : 0.f, static_cast<float>(std::fmod(seconds, 3600.0))};
    if (p.surface == Surface::Sun) {
        const XMFLOAT3 corona = lin({1.0f, 0.70f, 0.32f});
        fc.halo = {corona.x, corona.y, corona.z, 0.22f};
        fc.ring_tint = {kRingTint.r, kRingTint.g, kRingTint.b, 0.62f};
    } else {
        // The app's blue glow, leaning towards the planet's own air colour.
        const Rgb mix = p.air_k > 0.f ? Rgb{(kGlow.r + p.air.r) * 0.5f, (kGlow.g + p.air.g) * 0.5f, (kGlow.b + p.air.b) * 0.5f}
                                      : kGlow;
        const XMFLOAT3 g = lin(mix);
        fc.halo = {g.x, g.y, g.z, 0.052f};
        fc.ring_tint = {kRingTint.r, kRingTint.g, kRingTint.b, 0.17f + 0.25f * p.air_k};
    }
    // Clouds drift a little against the ground (one lap in 12 turns).
    const double cloud_period = day * 12.0;
    fc.extra = {static_cast<float>(std::fmod(seconds, cloud_period) / cloud_period) * XM_2PI, 1.0f, 1.0f,
                static_cast<float>(frame_++ % 1024)};
    fc.viewport = {w, h, 1.f / w, 1.f / h};
    fc.fade = {std::clamp(dim, 0.f, 1.f), srgb_to_linear(background_.r), srgb_to_linear(background_.g), srgb_to_linear(background_.b)};

    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context_->Map(frame_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map constants");
    std::memcpy(mapped.pData, &fc, sizeof fc);
    context_->Unmap(frame_cb_.Get(), 0);

    // The glow's square round the planet, in NDC.
    const float halo_r = s * (1.f + fc.halo.w * 9.f);
    QuadConstants qc{{ox - halo_r * h / w, oy - halo_r, ox + halo_r * h / w, oy + halo_r}};
    check(context_->Map(halo_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map halo");
    std::memcpy(mapped.pData, &qc, sizeof qc);
    context_->Unmap(halo_cb_.Get(), 0);

    context_->ClearDepthStencilView(depth_dsv_.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);   // (each planet has its own camera)
    ID3D11Buffer* cbs[2] = {frame_cb_.Get(), halo_cb_.Get()};
    context_->VSSetConstantBuffers(0, 2, cbs);
    context_->PSSetConstantBuffers(0, 2, cbs);
    ID3D11SamplerState* samp = sampler_.Get();
    context_->PSSetSamplers(0, 1, &samp);
    ID3D11ShaderResourceView* srvs[6] = {
        maps.albedo.Get(),
        maps.normal ? maps.normal.Get() : white_.Get(),
        maps.specular ? maps.specular.Get() : black_.Get(),
        maps.clouds ? maps.clouds.Get() : black_.Get(),
        maps.lights ? maps.lights.Get() : black_.Get(),
        maps.ring ? maps.ring.Get() : black_.Get(),
    };
    context_->PSSetShaderResources(0, 6, srvs);
    const float blend_factor[4] = {0.f, 0.f, 0.f, 0.f};

    // 1. The glow (under the planet).
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context_->RSSetState(raster_none_.Get());
    context_->OMSetDepthStencilState(depth_off_.Get(), 0);
    context_->OMSetBlendState(blend_over_.Get(), blend_factor, 0xFFFFFFFF);
    context_->VSSetShader(halo_vs_.Get(), nullptr, 0);
    context_->PSSetShader(halo_ps_.Get(), nullptr, 0);
    context_->Draw(4, 0);

    // 2. The planet.
    const UINT stride = sizeof(XMFLOAT3), offset = 0;
    context_->IASetInputLayout(layout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* vb = sphere_.vertices.Get();
    context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    context_->IASetIndexBuffer(sphere_.indices.Get(), DXGI_FORMAT_R16_UINT, 0);
    context_->RSSetState(raster_back_.Get());
    context_->OMSetDepthStencilState(depth_write_.Get(), 0);
    context_->OMSetBlendState(blend_opaque_.Get(), blend_factor, 0xFFFFFFFF);
    context_->VSSetShader(planet_vs_.Get(), nullptr, 0);
    context_->PSSetShader(planet_ps_.Get(), nullptr, 0);
    context_->DrawIndexed(sphere_.index_count, 0, 0);

    // 3. Rings (see-through, behind the planet hidden by depth).
    if (p.ringed) {
        vb = ring_.vertices.Get();
        context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        context_->IASetIndexBuffer(ring_.indices.Get(), DXGI_FORMAT_R16_UINT, 0);
        context_->RSSetState(raster_none_.Get());
        context_->OMSetDepthStencilState(depth_read_.Get(), 0);
        context_->OMSetBlendState(blend_over_.Get(), blend_factor, 0xFFFFFFFF);
        context_->VSSetShader(ring_vs_.Get(), nullptr, 0);
        context_->PSSetShader(ring_ps_.Get(), nullptr, 0);
        context_->DrawIndexed(ring_.index_count, 0, 0);
    }
}

// The Orbit view: the sky, the planets behind the hole, the hole and its disc, the planets in front.
void Renderer::draw_orbit(UINT width, UINT height, double seconds) {
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const OrbitScene& o = orbit_;
    OrbitConstants oc{};
    const bool hole = o.shadow >= 0.5f;   // (the welcome film has none until its end)
    oc.hole = {o.hole_x, o.hole_y, hole ? (std::max)(1.f, o.shadow) : 0.f, o.tilt};
    // about 90 stars in a 1280 x 800 window (one in each cell of this size)
    const float cell = std::sqrt(1280.f * 800.f / 90.f) * o.px_per_unit;
    oc.clock = {o.clock, cell, 0.13f, software_ ? 90.f : 260.f};
    oc.page = {srgb_to_linear(background_.r), srgb_to_linear(background_.g), srgb_to_linear(background_.b), o.px_per_unit};
    oc.fx = {std::clamp(o.sky, 0.f, 1.f), o.pan_x, o.pan_y, (std::max)(0.f, o.warp)};
    oc.warp = {o.warp_x, o.warp_y, 0.f, 0.f};
    oc.hero = {o.hero_x, o.hero_y, std::clamp(o.hero_flare, 0.f, 1.f), (std::max)(0.f, o.hero)};
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context_->Map(orbit_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map orbit");
    std::memcpy(mapped.pData, &oc, sizeof oc);
    context_->Unmap(orbit_cb_.Get(), 0);

    const float blend_factor[4] = {0.f, 0.f, 0.f, 0.f};
    auto overlay = [&](ID3D11VertexShader* vs, ID3D11PixelShader* ps, D3D11_PRIMITIVE_TOPOLOGY topo, UINT n) {
        ID3D11Buffer* cbs[3] = {frame_cb_.Get(), halo_cb_.Get(), orbit_cb_.Get()};
        context_->VSSetConstantBuffers(0, 3, cbs);
        context_->PSSetConstantBuffers(0, 3, cbs);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(topo);
        context_->RSSetState(raster_none_.Get());
        context_->OMSetDepthStencilState(depth_off_.Get(), 0);
        context_->OMSetBlendState(blend_over_.Get(), blend_factor, 0xFFFFFFFF);
        context_->VSSetShader(vs, nullptr, 0);
        context_->PSSetShader(ps, nullptr, 0);
        context_->Draw(n, 0);
    };
    if (o.sky > 0.f || o.hero > 0.f) overlay(sky_vs_.Get(), sky_ps_.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, 3);
    for (const auto& b : o.bodies)
        if (!b.front)
            if (const PlanetSpec* spec = find_planet(b.id)) draw_planet(*spec, b.x, b.y, b.r, width, height, seconds, b.dim);
    if (!hole) {
        for (const auto& b : o.bodies)
            if (b.front)
                if (const PlanetSpec* spec = find_planet(b.id)) draw_planet(*spec, b.x, b.y, b.r, width, height, seconds, b.dim);
        return;
    }
    // the hole: a square round it (its disc reaches about 5 shadows out)
    const float reach = o.shadow * 5.4f;
    const float cx = o.hole_x / w * 2.f - 1.f, cy = 1.f - o.hole_y / h * 2.f;
    QuadConstants qc{{cx - reach / w * 2.f, cy - reach / h * 2.f, cx + reach / w * 2.f, cy + reach / h * 2.f}};
    check(context_->Map(halo_cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map hole");
    std::memcpy(mapped.pData, &qc, sizeof qc);
    context_->Unmap(halo_cb_.Get(), 0);
    overlay(hole_vs_.Get(), hole_ps_.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, 4);
    for (const auto& b : o.bodies)
        if (b.front)
            if (const PlanetSpec* spec = find_planet(b.id)) draw_planet(*spec, b.x, b.y, b.r, width, height, seconds, b.dim);
}

void Renderer::render(double seconds) {
    if (!swap_chain_) {
        return;
    }
    if (!back_buffer_rtv_) {
        ComPtr<ID3D11Texture2D> back;
        check(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&back)), "back buffer");
        check(device_->CreateRenderTargetView(back.Get(), nullptr, &back_buffer_rtv_), "back buffer view");
    }
    draw_scene(back_buffer_rtv_.Get(), swap_w_, swap_h_, seconds, false);
    const HRESULT hr = swap_chain_->Present(1, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        throw std::runtime_error("The graphics device was removed");
    }
    check(hr, "Present");
    // (With the flip model in Direct3D 11, buffer 0 is always the one to draw next, so the view is kept.)
}

std::vector<std::uint8_t> Renderer::render_offscreen(UINT width, UINT height, double seconds) {
    width = (std::max)(1u, width);
    height = (std::max)(1u, height);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&d, nullptr, &tex), "offscreen target");
    ComPtr<ID3D11RenderTargetView> rtv;
    check(device_->CreateRenderTargetView(tex.Get(), nullptr, &rtv), "offscreen view");
    draw_scene(rtv.Get(), width, height, seconds, true);

    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    check(device_->CreateTexture2D(&d, nullptr, &staging), "staging");
    context_->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    check(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m), "map staging");
    std::vector<std::uint8_t> out(static_cast<size_t>(width) * height * 4);
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * width * 4,
                    static_cast<const std::uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, width * 4);
    }
    context_->Unmap(staging.Get(), 0);
    return out;
}

double Renderer::measure_frame_ms(UINT width, UINT height, int frames) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = (std::max)(1u, width);
    d.Height = (std::max)(1u, height);
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> tex;
    check(device_->CreateTexture2D(&d, nullptr, &tex), "timing target");
    ComPtr<ID3D11RenderTargetView> rtv;
    check(device_->CreateRenderTargetView(tex.Get(), nullptr, &rtv), "timing view");

    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, start, end;
    check(device_->CreateQuery(&qd, &disjoint), "disjoint query");
    qd.Query = D3D11_QUERY_TIMESTAMP;
    check(device_->CreateQuery(&qd, &start), "timestamp query");
    check(device_->CreateQuery(&qd, &end), "timestamp query");

    draw_scene(rtv.Get(), d.Width, d.Height, 0.0, false);   // (warm-up: targets made, maps resident)
    context_->Begin(disjoint.Get());
    context_->End(start.Get());
    for (int i = 0; i < frames; ++i) {
        draw_scene(rtv.Get(), d.Width, d.Height, i / 120.0, false);
    }
    context_->End(end.Get());
    context_->End(disjoint.Get());

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (context_->GetData(disjoint.Get(), &dj, sizeof dj, 0) == S_FALSE) {
        Sleep(1);
    }
    UINT64 t0 = 0, t1 = 0;
    while (context_->GetData(start.Get(), &t0, sizeof t0, 0) == S_FALSE) {
        Sleep(1);
    }
    while (context_->GetData(end.Get(), &t1, sizeof t1, 0) == S_FALSE) {
        Sleep(1);
    }
    if (dj.Disjoint || dj.Frequency == 0) {
        return -1.0;
    }
    return static_cast<double>(t1 - t0) / static_cast<double>(dj.Frequency) * 1000.0 / (std::max)(1, frames);
}

}  // namespace orbit::render
