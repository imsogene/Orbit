// The Orbit view's sky and black hole. Keep OrbitConstants in step with renderer.cpp.
// Pixel coordinates: target pixels, y down the screen.

cbuffer OrbitConstants : register(b2)
{
    float4 Hole;    // xy: the hole's centre (px), z: its shadow's radius (px), w: the disc's tilt on screen (radians)
    float4 Clock;   // x: the disc's and stars' time (s), y: star cell size (px), z: the view's slope over the disc (radians), w: march steps
    float4 Page;    // rgb: the page colour (linear), w: pixels per layout unit (DPI)
    // The welcome film's sky (the Orbit view leaves Fx at 1, 0, 0, 0 and the rest at 0):
    float4 Fx;      // x: the sky's brightness (0..1), yz: how far the view has panned (px), w: the warp (0: none)
    float4 Warp;    // xy: the point the stars stream away from (px)
    float4 Hero;    // xy: a lone star (px), z: its flare (0..1), w: its brightness (0: none)
};

static const float SHADOW_B = 2.598076;   // the shadow's edge: impact parameter 3*sqrt(3)/2 (Schwarzschild radii)

float Hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float2 Hash22(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.xx + p3.yz) * p3.zy);
}

// Smooth value noise (0..1).
float Noise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = Hash12(i), b = Hash12(i + float2(1, 0)), c = Hash12(i + float2(0, 1)), d = Hash12(i + float2(1, 1));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float Fbm(float2 p)
{
    float s = 0.0, a = 0.5;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        s += a * Noise(p);
        p = p * 2.03 + 17.1;
        a *= 0.5;
    }
    return s;
}

struct OrbitVSOut
{
    float4 clip : SV_Position;
};
