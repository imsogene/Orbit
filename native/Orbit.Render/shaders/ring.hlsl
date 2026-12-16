#include "common.hlsli"

struct VSIn
{
    float3 pos : POSITION;    // on the ring plane (object space y = 0), RING_IN..RING_OUT from the centre
};

struct VSOut
{
    float4 clip : SV_Position;
    float3 obj  : OBJPOS;
    float3 view : VIEWPOS;
};

VSOut RingVS(VSIn input)
{
    VSOut o;
    float4 v = mul(float4(input.pos, 1.0), World);
    o.view = v.xyz;
    o.obj = input.pos;
    o.clip = mul(v, ViewProj);
    return o;
}

// Premultiplied alpha out.
float4 RingPS(VSOut input) : SV_Target
{
    float r = length(input.obj.xz);
    float t = (r - RING_IN) / (RING_OUT - RING_IN);
    clip(t);
    clip(1.0 - t);
    float4 tex = RingMap.Sample(MapSampler, float2(t, 0.5));
    float alpha = tex.a;
    float3 col = tex.rgb * RingTint.rgb;

    // Evenly lit in their own sand colour, as the Python app draws them (0.92 of the strip), with a
    // little shading from the light's angle so they read as a surface in 3D.
    float3 ringN = normalize(mul(float4(0.0, 1.0, 0.0, 0.0), World).xyz);
    float lit = abs(dot(LightDir.xyz, ringN));
    float k = 0.80 + 0.30 * lit;

    // The planet's shadow on the rings: does the way to the light pass through the planet?
    float3 p = input.obj;
    float3 l = LightObj.xyz;
    float b = dot(p, l);
    float c = dot(p, p) - 1.0;
    float disc = b * b - c;
    if (disc > 0.0 && -b - sqrt(disc) > 0.0)
        k *= 0.06;

    col *= k * Extra.y;
    return float4(col * alpha, alpha);
}
