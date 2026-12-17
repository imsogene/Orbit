#include "orbit.hlsli"

// The sky behind everything: the Python view's sprinkle of stars (about 90 in a 1280 x 800 window,
// each twinkling at its own pace), bent round the hole as its pull would (a thin lens: a star seen
// near the hole is really further in, and the ones right behind it make a ring).

OrbitVSOut SkyVS(uint id : SV_VertexID)
{
    float2 p = float2((id << 1) & 2, id & 2);
    OrbitVSOut o;
    o.clip = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 SkyPS(OrbitVSOut input) : SV_Target
{
    float2 p = input.clip.xy;
    float2 d = p - Hole.xy;
    float r2 = max(dot(d, d), 1e-3);
    float einstein = Hole.z * 1.32;
    float2 q = p - d * (einstein * einstein / r2);   // where that light really comes from

    float cell = Clock.y;
    float2 c0 = floor(q / cell);
    float best = 0.0;
    [unroll] for (int j = -1; j <= 1; ++j)
    {
        [unroll] for (int i = -1; i <= 1; ++i)
        {
            float2 c = c0 + float2(i, j);
            float2 h = Hash22(c);
            float2 star = (c + h) * cell;
            float size = (0.5 + Hash12(c + 7.3)) * Page.w;          // 0.5 .. 1.5 layout pixels
            float phase = Hash12(c + 3.1) * 6.3, speed = 0.4 + 0.9 * Hash12(c + 9.7);
            float tw = 0.5 + 0.5 * sin(Clock.x * speed * 1.4 + phase);
            float dist = length(q - star);
            float cover = saturate(size + 0.5 - dist);                // a soft-edged dot
            best = max(best, cover * (0.15 + 0.35 * tw));
        }
    }
    float3 col = float3(0.79, 0.84, 1.0);   // #e6ecff, linear
    return float4(col * best, best);
}
