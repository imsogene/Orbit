#include "common.hlsli"

// The soft glow round the planet: a square round it, the glow worked out per pixel from how close
// the pixel's ray passes to the planet. Added on (premultiplied alpha), under the planet.

struct VSOut
{
    float4 clip : SV_Position;
    float2 ndc  : NDC;
};

cbuffer HaloQuad : register(b1)
{
    float4 QuadRect;   // NDC: xy min, zw max
};

VSOut HaloVS(uint id : SV_VertexID)
{
    float2 c = float2((id == 1 || id == 3) ? 1.0 : 0.0, (id >= 2) ? 1.0 : 0.0);
    float2 p = lerp(QuadRect.xy, QuadRect.zw, c);
    VSOut o;
    o.clip = float4(p, 0.0, 1.0);
    o.ndc = p;
    return o;
}

float4 HaloPS(VSOut input) : SV_Target
{
    float3 ro, rd;
    PixelRay(input.ndc, ro, rd);
    float3 c = PlanetCenter();
    float t = dot(c - ro, rd);
    float3 closest = ro + rd * t;
    float d = length(closest - c);               // in planet radii (radius 1)
    if (d < 0.97)
        discard;
    float width = Halo.w;
    float g = exp(-max(0.0, d - 1.0) / width);
    g *= smoothstep(0.97, 1.0, d);               // (fades in under the planet's edge: no dark seam)
    // Brighter on the lit side.
    float3 dir = normalize(closest - c);
    float lit = 0.35 + 0.65 * saturate(dot(dir, LightDir.xyz) * 0.5 + 0.5);
    float a = saturate(RingTint.w * g * lit) * (1.0 - Fade.x);
    float3 col = Halo.rgb * a * Extra.y;
    return float4(col, a);
}
