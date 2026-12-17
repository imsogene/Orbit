// Shared by every shader. Keep FrameConstants in step with renderer.cpp (FrameConstants).
// Coordinates: right-handed view space, x right, y up, z towards the viewer. Matrices are
// DirectXMath's (row vectors), so they are declared row_major and used as mul(v, M).

static const float PI = 3.14159265358979;
static const float RING_IN = 1.24;   // Saturn's rings, in planet radii (planets.h kRingInner/kRingOuter)
static const float RING_OUT = 2.27;

cbuffer FrameConstants : register(b0)
{
    row_major float4x4 ViewProj;
    row_major float4x4 World;        // object -> view space (turn, then tilt, then placement)
    row_major float4x4 WorldInv;     // view space -> object
    row_major float4x4 InvViewProj;  // clip -> view space
    float4 CameraPos;     // xyz
    float4 LightDir;      // xyz: towards the light, view space, normalised
    float4 LightObj;      // xyz: the same in object space
    float4 Air;           // rgb: atmosphere colour; w: strength
    float4 Params;        // x: gain, y: surface (0 rock, 1 earth, 2 sun), z: has rings, w: time (s)
    float4 Halo;          // rgb: glow colour (linear); w: glow width in planet radii
    float4 RingTint;      // rgb; w: halo strength
    float4 Extra;         // x: cloud turn (radians), y: exposure, z: radius of the planet (=1), w: dither seed
    float4 Viewport;      // xy: target size in pixels, zw: 1/size
    float4 Fade;          // x: how far the planet dims towards the page (0: not), yzw: the page colour (linear)
};

Texture2D AlbedoMap   : register(t0);   // sRGB colour map (equirectangular)
Texture2D NormalMap   : register(t1);   // Earth only
Texture2D SpecularMap : register(t2);   // Earth only
Texture2D CloudMap    : register(t3);   // Earth only
Texture2D LightsMap   : register(t4);   // Earth only (sRGB)
Texture2D RingMap     : register(t5);   // Saturn only (sRGB colour, linear alpha)
SamplerState MapSampler : register(s0); // anisotropic, wraps across, clamps top/bottom

// Map coordinates of a point on the unit sphere (object space): u round the equator (0.5 faces +z),
// v from the north pole (0) to the south pole (1).
float2 SphereUV(float3 p)
{
    return float2(atan2(p.x, p.z) / (2.0 * PI) + 0.5, acos(clamp(p.y, -1.0, 1.0)) / PI);
}

// Samples an equirectangular map without the one-pixel seam where u wraps from 1 to 0: the
// derivatives come from whichever of u and u + 0.5 doesn't jump there (Tarini's method).
float4 SampleSphere(Texture2D map, float2 uv)
{
    float2 uv2 = float2(frac(uv.x + 0.5), uv.y);
    float2 dx1 = ddx(uv), dy1 = ddy(uv);
    float2 dx2 = ddx(uv2), dy2 = ddy(uv2);
    float2 dx = float2(abs(dx1.x) <= abs(dx2.x) ? dx1.x : dx2.x, dx1.y);
    float2 dy = float2(abs(dy1.x) <= abs(dy2.x) ? dy1.x : dy2.x, dy1.y);
    return map.SampleGrad(MapSampler, uv, dx, dy);
}

// The ray from the camera through a pixel (view space), from its clip-space position.
void PixelRay(float2 ndc, out float3 origin, out float3 dir)
{
    float4 nearP = mul(float4(ndc, 0.0, 1.0), InvViewProj);
    float4 farP = mul(float4(ndc, 1.0, 1.0), InvViewProj);
    origin = nearP.xyz / nearP.w;
    dir = normalize(farP.xyz / farP.w - origin);
}

float3 PlanetCenter()
{
    return float3(World._41, World._42, World._43);
}
