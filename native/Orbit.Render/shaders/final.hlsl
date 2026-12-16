#include "common.hlsli"

// Linear, premultiplied HDR -> the 8-bit target. The colour is un-premultiplied, turned to sRGB,
// dithered (no banding in the glow), and premultiplied again for the swap chain (Mode 0) or left
// straight for PNG files (Mode 1).

Texture2D<float4> Scene : register(t0);

cbuffer FinalParams : register(b1)
{
    float4 Mode;   // x: 0 premultiplied out, 1 straight alpha out
};

struct VSOut
{
    float4 clip : SV_Position;
};

VSOut FinalVS(uint id : SV_VertexID)
{
    // One triangle covering the screen.
    float2 p = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.clip = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float3 LinearToSrgb(float3 c)
{
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

float Hash(float2 p)
{
    p = frac(p * float2(443.897, 441.423));
    p += dot(p, p.yx + 19.19);
    return frac((p.x + p.y) * p.x);
}

float4 FinalPS(VSOut input) : SV_Target
{
    int2 px = int2(input.clip.xy);
    float4 s = Scene.Load(int3(px, 0));
    float a = saturate(s.a);
    if (a <= 1.0 / 1024.0)
        return float4(0.0, 0.0, 0.0, 0.0);
    // Clamped at full brightness, as the Python app's min(1, ...) (no tone curve: a page colour
    // must come out exactly as the window's own).
    float3 c = s.rgb / a;
    float3 srgb = LinearToSrgb(c);
    float n = (Hash(input.clip.xy + Extra.w) - 0.5) / 255.0;
    srgb = saturate(srgb + n);
    a = saturate(a + n * 0.5);
    return Mode.x > 0.5 ? float4(srgb, a) : float4(srgb * a, a);
}
