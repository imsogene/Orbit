#include "common.hlsli"

struct VSIn
{
    float3 pos : POSITION;    // unit sphere, object space
};

struct VSOut
{
    float4 clip : SV_Position;
    float3 obj  : OBJPOS;     // object-space position (normalised in the pixel shader)
    float3 view : VIEWPOS;    // view-space position
};

VSOut PlanetVS(VSIn input)
{
    VSOut o;
    float4 v = mul(float4(input.pos, 1.0), World);
    o.view = v.xyz;
    o.obj = input.pos;
    o.clip = mul(v, ViewProj);
    return o;
}

// Rotates an object-space direction into view space (World has no scale).
float3 ToView(float3 d)
{
    return mul(float4(d, 0.0), World).xyz;
}

// How much of the light Saturn's rings let through to this point of the planet (object space).
float RingShadow(float3 p)
{
    float shadow = 1.0;
    if (Params.z > 0.5 && abs(LightObj.y) > 1e-4)
    {
        float t = -p.y / LightObj.y;
        float r = length((p + t * LightObj.xyz).xz);
        if (t > 0.0 && r >= RING_IN && r <= RING_OUT)
        {
            float a = RingMap.SampleLevel(MapSampler, float2((r - RING_IN) / (RING_OUT - RING_IN), 0.5), 0).a;
            shadow = 1.0 - 0.88 * a;
        }
    }
    return shadow;
}

float4 PlanetLit(VSOut input, float3 objN, float2 uv, float3 N, float3 V, float3 L, float surface, float3 albedo);

float4 PlanetShade(VSOut input)
{
    float3 objN = normalize(input.obj);
    float2 uv = SphereUV(objN);
    float3 N = normalize(ToView(objN));
    float3 V = normalize(CameraPos.xyz - input.view);
    float3 L = LightDir.xyz;
    float surface = Params.y;

    float3 albedo = SampleSphere(AlbedoMap, uv).rgb;   // linear (sRGB texture)

    if (surface > 1.5)
    {
        // The Sun: its own light, darker towards the edge (limb darkening), a little brighter
        // than the map (the Python app's 1.38).
        float mu = saturate(dot(N, V));
        float limb = 1.0 - 0.62 * (1.0 - pow(mu, 0.55));
        float3 c = albedo * 1.38 * 1.15 * limb;
        return float4(c * Extra.y, 1.0);
    }
    else
    {
        return PlanetLit(input, objN, uv, N, V, L, surface, albedo);
    }
}

float4 PlanetLit(VSOut input, float3 objN, float2 uv, float3 N, float3 V, float3 L, float surface, float3 albedo)
{

    // Earth's relief: the normal map tips the normal (OpenGL-style map: green points north).
    float3 shadeN = N;
    if (surface > 0.5)
    {
        float3 nm = SampleSphere(NormalMap, uv).xyz * 2.0 - 1.0;
        float3 T = cross(float3(0.0, 1.0, 0.0), objN);
        float tl = length(T);
        T = tl > 1e-4 ? T / tl : float3(1.0, 0.0, 0.0);
        float3 B = cross(objN, T);                       // north
        float3 objBent = normalize(T * nm.x + B * nm.y + objN * max(nm.z, 0.2));
        shadeN = normalize(ToView(objBent));
    }

    float gain = Params.x;
    float lamGeo = dot(N, L);
    float lam = saturate(dot(shadeN, L)) * saturate(lamGeo * 6.0 + 0.6);   // relief never lights the night side
    lam *= RingShadow(objN);

    // The Python app's light and rim, in linear light: the lit side times the gain, the rim
    // softened by the atmosphere and tinted with its colour.
    float m = 1.0 - saturate(dot(N, V));
    float rim = m * m * (0.6 + 0.4 * m);
    float airK = Air.w;
    float k = (0.008 + gain * lam) * (1.0 - rim * airK * 0.5);
    float3 color = albedo * k;

    if (surface > 0.5)
    {
        // Clouds drift a little faster than the ground.
        float2 cuv = float2(frac(uv.x - Extra.x / (2.0 * PI)), uv.y);
        float cloud = SampleSphere(CloudMap, cuv).r;
        cloud = saturate(cloud * 1.1);
        // Oceans shine where the sun reflects (not through clouds).
        float water = SampleSphere(SpecularMap, uv).r;
        float3 H = normalize(L + V);
        float spec = pow(saturate(dot(N, H)), 70.0) * water * (1.0 - cloud) * saturate(lamGeo * 4.0);
        color += spec * float3(1.0, 0.95, 0.85) * 0.55;
        // City lights on the night side.
        float night = smoothstep(0.10, -0.12, lamGeo);
        float3 lights = SampleSphere(LightsMap, uv).rgb;
        color += lights * float3(1.0, 0.82, 0.55) * night * (1.0 - cloud) * 0.9;
        // Clouds over everything, lit like the ground.
        float cl = (0.008 + gain * saturate(lamGeo)) * RingShadow(objN);
        color = lerp(color, float3(0.95, 0.96, 1.0) * cl, cloud);
    }

    float3 add = Air.rgb * rim * airK * (0.08 + 0.9 * lam) * 0.36;
    color = color + add * (1.0 - saturate(k));
    return float4(color * Extra.y, 1.0);
}

// The Orbit view dims a neglected section's planet towards the page.
float4 PlanetPS(VSOut input) : SV_Target
{
    float4 c = PlanetShade(input);
    return float4(lerp(c.rgb, Fade.yzw, Fade.x), c.a);
}
