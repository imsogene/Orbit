#include "orbit.hlsli"

// The black hole, by following light back from each pixel through its pull: the dark shadow,
// the thin bright ring round it, and the swirling disc of matter, its far side bent up over the
// top and its underside round below, the side coming towards us brighter (Doppler beaming).
// Units: the hole's Schwarzschild radius is 1. Drawn over the planets behind it, under the ones
// in front.

cbuffer HoleQuad : register(b1)
{
    float4 QuadRect;   // NDC: xy min, zw max
};

OrbitVSOut HoleVS(uint id : SV_VertexID)
{
    float2 c = float2((id == 1 || id == 3) ? 1.0 : 0.0, (id >= 2) ? 1.0 : 0.0);
    OrbitVSOut o;
    o.clip = float4(lerp(QuadRect.xy, QuadRect.zw, c), 0.0, 1.0);
    return o;
}

static const float DISC_IN = 3.0;     // the innermost stable orbit
static const float DISC_OUT = 12.0;
static const float BOUND = 15.0;      // light is followed inside this sphere

float3 DiscColour(float3 hit, float3 dir, out float opacity)
{
    float rr = length(hit.xz);
    float t = saturate((rr - DISC_IN) / (DISC_OUT - DISC_IN));
    // swirling streaks: the inner parts go round faster (Kepler)
    float phi = atan2(hit.z, hit.x);
    float spin = Clock.x * 1.6 / pow(rr, 1.5);
    float2 np = float2(rr * 1.15, (phi + spin * 6.0) * 2.2);
    float n = Fbm(float2(np.x, np.y)) * 0.75 + Fbm(float2(np.x * 3.1, np.y * 1.7 + 5.0)) * 0.35;
    float edge = smoothstep(DISC_IN, DISC_IN + 0.35, rr) * (1.0 - smoothstep(DISC_OUT - 3.5, DISC_OUT, rr));
    float bright = pow(1.0 - t, 1.8) * edge;
    // Doppler: the matter goes round anticlockwise seen from above
    float3 v = normalize(float3(-hit.z, 0.0, hit.x));
    float beta = min(0.55, sqrt(0.5 / max(rr - 1.0, 0.5)));
    float gam = rsqrt(1.0 - beta * beta);
    float cosT = dot(v, -dir);
    float g = 1.0 / (gam * (1.0 - beta * cosT));
    float boost = clamp(g * g * g, 0.25, 3.0);
    float3 hot = float3(1.0, 0.80, 0.52), warm = float3(1.0, 0.42, 0.09), cool = float3(0.62, 0.13, 0.02);
    float3 c = t < 0.35 ? lerp(hot, warm, t / 0.35) : lerp(warm, cool, (t - 0.35) / 0.65);
    opacity = saturate(bright * (0.55 + 0.6 * n) * 1.5);
    return c * bright * (0.35 + 1.0 * n * n * 1.4) * boost * 0.95;
}

float4 HolePS(OrbitVSOut input) : SV_Target
{
    float2 d = input.clip.xy - Hole.xy;
    float ct = cos(Hole.w), st = sin(Hole.w);
    float k = SHADOW_B / Hole.z;                    // Schwarzschild radii per pixel
    float bx = dot(d, float2(ct, st)) * k;          // along the disc on screen
    float by = dot(d, float2(st, -ct)) * k;         // up from it on screen
    // A far-away observer a little above the disc's plane: parallel rays, impact parameter (bx, by).
    float inc = Clock.z;
    float3 fwd = float3(0.0, -sin(inc), -cos(inc));
    float3 right = float3(1.0, 0.0, 0.0);
    float3 up = cross(right, fwd);                 // (+y, tipped towards the observer)
    float3 pos = right * bx + up * by - fwd * 60.0;
    float3 vel = fwd;
    // to the edge of the sphere the light is followed in (straight until then)
    float bpar = dot(pos, vel);
    float cdist = dot(pos, pos) - BOUND * BOUND;
    float disc = bpar * bpar - cdist;
    if (disc <= 0.0)
        discard;
    pos += vel * (-bpar - sqrt(disc));

    float3 hc = cross(pos, vel);
    float h2 = dot(hc, hc);
    float3 col = 0.0;
    float alpha = 0.0;
    float rmin = 1e9;
    int crossings = 0;
    int steps = (int)Clock.w;
    [loop] for (int i = 0; i < steps; ++i)
    {
        float r = length(pos);
        float dt = clamp(0.05 * r * r, 0.012, 0.45);
        float3 acc = -1.5 * h2 * pos / pow(r, 5.0);
        vel += acc * dt;
        float3 np = pos + vel * dt;
        bool crossed = pos.y * np.y < 0.0;
        if (crossed)
            crossings += 1;
        if (crossed && crossings <= 2)   // (images after the second are thinner than a pixel: the ring stands for them)
        {
            float f = pos.y / (pos.y - np.y);
            float3 hit = lerp(pos, np, f);
            float rr = length(hit.xz);
            if (rr > DISC_IN && rr < DISC_OUT)
            {
                float op;
                float3 e = DiscColour(hit, normalize(vel), op);
                col += (1.0 - alpha) * e * op;
                alpha += (1.0 - alpha) * op;
            }
        }
        rmin = min(rmin, r);
        pos = np;
        if (r < 1.0)
        {
            alpha = 1.0;    // fell in: the shadow
            break;
        }
        if (alpha > 0.995 || (r > BOUND && dot(pos, vel) > 0.0))
            break;
    }
    // light that skimmed the photon sphere (r = 1.5) on its way out: a thin ring round the shadow
    float ring = alpha < 1.0 ? exp(-max(0.0, rmin - 1.5) * 7.0) * 0.55 : 0.0;
    float3 rc = float3(1.0, 0.70, 0.40) * ring * (1.0 - alpha);
    col += rc;
    alpha = saturate(alpha + ring * 0.6 * (1.0 - alpha));
    col = 1.0 - exp(-col * 1.15);                   // soft highlights (the final pass clamps at white)
    return float4(col, alpha);
}
