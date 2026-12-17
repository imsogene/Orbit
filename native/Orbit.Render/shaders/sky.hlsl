#include "orbit.hlsli"

// The sky behind everything, bent round the hole as its pull would (a thin lens: light seen near the
// hole really comes from further in, and what's right behind it makes a ring):
//  - a distant Milky Way: a soft band of unresolved stars across the view, warmer and brighter
//    towards its core, torn by dark dust lanes, with faint glowing gas (red hydrogen, blue
//    reflection) and a fine powder of faint stars that thickens inside the band;
//  - the Python view's sprinkle of bright stars in front (about 90 in a 1280 x 800 window, each
//    twinkling at its own pace, some tinted warm or blue; about one in eight is a bright star with a
//    faint halo that now and then glints in a brief four-point flare).

// The Milky Way at a point (layout pixels from the hole), premultiplied linear colour.
float3 MilkyWay(float2 o, float px)
{
    const float2 dir = float2(0.883, -0.469);              // the band rises to the right (about 28 degrees)
    const float2 nrm = float2(0.469, 0.883);
    float along = dot(o, dir);
    float2 uv = o / 420.0;
    float warp = Fbm(uv * 0.7 + 3.7) - 0.5;
    float across = dot(o, nrm) + 40.0 + 45.0 * sin(along * 0.0024 + 0.8) + 70.0 * warp;
    float t = across / 150.0;                               // 0 on the band's middle line, 1 at its soft edge

    float bz = (along + 300.0) / 420.0;
    float bulge = exp(-bz * bz);                            // the core, to the left of the hole
    // (squares are written out: pow() of a negative number is undefined on the GPU)
    float clouds = 0.55 * Fbm(uv * 1.6 + warp) + 0.45 * Fbm(uv * 5.0 + 9.1);
    float core = exp(-t * t * (2.2 - 0.9 * bulge));
    float glow = core * (0.25 + clouds * clouds * 1.4) * (1.0 + 1.6 * bulge);

    // dust: dark filaments near the middle, and one lane a little off it (like the Great Rift)
    float lanes = 0.6 * Fbm(uv * 3.4 + float2(1.3, 7.9) + warp * 1.5) + 0.4 * Fbm(uv * 9.0 + 2.2);
    float rz = (t - 0.22) / 0.22;
    float rift = exp(-rz * rz);
    float dust = smoothstep(0.44, 0.60, lanes) * exp(-t * t * 2.6) * (0.45 + 0.55 * rift);
    float clear = 1.0 - 0.92 * saturate(dust);

    float3 cool = float3(0.55, 0.62, 0.88), warm = float3(1.00, 0.78, 0.55);
    float3 band = lerp(cool, warm, saturate(bulge * 1.4));
    float3 col = band * 0.050 * glow * clear;

    // glowing gas in small pockets along the band
    float h2 = smoothstep(0.66, 0.84, Fbm(uv * 2.6 + 21.3)) * core;
    float refl = smoothstep(0.68, 0.88, Fbm(uv * 3.1 + 41.7)) * core;
    col += (float3(0.85, 0.20, 0.28) * 0.030 * h2 + float3(0.30, 0.48, 1.00) * 0.018 * refl) * clear;

    // the band's own stars: a fine powder, dense inside it and hidden by the dust (two sizes)
    float density = (0.03 + 0.85 * saturate(core * (0.45 + clouds)) * (0.4 + 0.6 * bulge + 0.4)) * clear;
    [unroll] for (int k = 0; k < 2; ++k)
    {
        float cellw = k == 0 ? 3.2 : 8.5;                  // layout pixels
        float2 g = o / cellw + k * 37.0;
        float2 c = floor(g);
        float2 h = Hash22(c + 91.7);
        float pick = Hash12(c + 13.1);
        float d = length((g - c - (0.2 + 0.6 * h)) * cellw) * px;   // target pixels to the star
        float dot1 = saturate(1.0 - d / max(0.65 * px, 0.7));
        float want = k == 0 ? density : density * 0.35 + 0.02;
        float hb = Hash12(c + 5.9);
        float bright = (pick < want) ? (k == 0 ? 0.05 + 0.16 * hb * hb : 0.10 + 0.40 * hb * hb * hb) : 0.0;
        float3 tint = lerp(float3(0.80, 0.86, 1.0), float3(1.0, 0.86, 0.70), Hash12(c + 2.3));
        float shimmer = 0.75 + 0.25 * sin(Clock.x * (0.8 + 2.4 * h.x) + 6.3 * h.y);   // faint twinkle
        col += tint * dot1 * bright * shimmer;
    }
    return col;
}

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

    float2 s = q + Fx.yz;   // the panned sky (the welcome film's flight; 0 in the Orbit view)
    float cell = Clock.y;
    float2 c0 = floor(s / cell);
    float best = 0.0;
    float3 stars = 0.0, sparkle = 0.0;
    float t = Clock.x;
    float pw = Page.w;
    [unroll] for (int j = -1; j <= 1; ++j)
    {
        [unroll] for (int i = -1; i <= 1; ++i)
        {
            float2 c = c0 + float2(i, j);
            float2 h = Hash22(c);
            float2 star = (c + h) * cell;
            float size = (0.5 + Hash12(c + 7.3)) * pw;              // 0.5 .. 1.5 layout pixels
            float phase = Hash12(c + 3.1) * 6.3, speed = 0.4 + 0.9 * Hash12(c + 9.7);
            // scintillation: a slow swell with a quicker shimmer on top, so no two stars keep time
            float tw = saturate(0.5 + 0.34 * sin(t * speed * 1.4 + phase)
                                    + 0.16 * sin(t * speed * 4.3 + phase * 2.7));
            float3 tint = lerp(float3(0.72, 0.80, 1.0), float3(1.0, 0.86, 0.68), Hash12(c + 2.3) * Hash12(c + 4.4));
            float2 v = s - star;
            // At warp the stars stream back towards the point the view flies at (a streak behind
            // each, longer further out; never longer than a cell, so the 3 x 3 cells still find it).
            float dist = length(v);
            if (Fx.w > 0.0)
            {
                float2 streak = (star - Fx.yz - Warp.xy) * Fx.w;
                float sl = length(streak);
                streak *= min(1.0, cell * 0.9 / max(sl, 1e-3));
                float u = saturate(dot(v, streak) / max(dot(streak, streak), 1e-3));
                dist = length(v - streak * u);                    // to the nearest point of the streak
            }
            float cover = saturate(size + 0.5 - dist);                // a soft-edged dot (or line)
            float lit = cover * (0.15 + 0.35 * tw);

            // about one star in eight is a bright one: a stronger core, a faint halo, and now and
            // then a glint, a brief four-point flare as its light catches (each on its own beat)
            if (Hash12(c + 11.1) > 0.875)
            {
                lit = cover * (0.30 + 0.55 * tw);
                float halo = exp(-dist * dist / (6.0 * pw * pw)) * (0.05 + 0.07 * tw);
                float beat = 0.18 + 0.22 * Hash12(c + 15.7);
                float flare = pow(saturate(sin(t * beat + phase * 3.0)), 40.0);   // a short peak every 15-35 s
                float len = (3.0 + 9.0 * flare) * pw;
                float thin = 0.55 * pw;
                float2 a = abs(v);
                float2 r = abs(float2(v.x + v.y, v.x - v.y)) * 0.7071;           // the diagonal pair
                float arms = exp(-a.y / thin - a.x / len) + exp(-a.x / thin - a.y / len);
                float diag = exp(-r.y / thin - r.x / (len * 0.5)) + exp(-r.x / thin - r.y / (len * 0.5));
                float glint = (arms * 0.55 + diag * 0.18 * flare) * (0.06 + 0.55 * flare) * (0.6 + 0.4 * tw);
                sparkle += tint * (halo + glint * saturate(1.0 - Fx.w * 4.0));
            }
            best = max(best, lit);
            stars = max(stars, tint * lit);
        }
    }
    float3 col = stars + sparkle;
    float3 sky = MilkyWay((q + Fx.yz * 0.45) / pw - Hole.xy / pw, pw);   // (further away: it moves less)
    col += sky * (1.0 - best);
    col *= Fx.x;
    best *= Fx.x;

    // the welcome film's lone star: a bright point that swells into a long eight-point flare
    if (Hero.w > 0.0)
    {
        float2 v = p - Hero.xy;
        float dist = length(v);
        float f = Hero.z;
        float core = saturate(1.6 * pw + 0.5 - dist) * Hero.w;
        float halo = exp(-dist * dist / ((10.0 + 30.0 * f) * pw * pw)) * (0.10 + 0.35 * f) * Hero.w;
        float len = (4.0 + 70.0 * f) * pw, thin = (0.6 + 0.4 * f) * pw;
        float2 a = abs(v);
        float2 r = abs(float2(v.x + v.y, v.x - v.y)) * 0.7071;
        float arms = exp(-a.y / thin - a.x / len) + exp(-a.x / thin - a.y / len);
        float diag = exp(-r.y / thin - r.x / (len * 0.4)) + exp(-r.x / thin - r.y / (len * 0.4));
        float glint = (arms * 0.8 + diag * 0.3 * f) * (0.10 + 0.9 * f) * Hero.w;
        float3 hc = float3(0.80, 0.86, 1.0) * (core + halo + glint);
        col += hc;
        best = max(best, saturate(core));
    }
    float a = saturate(max(best, max(col.r, max(col.g, col.b))));
    return float4(col, a);
}

