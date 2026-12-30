// Shared RTX / Voxel GI math, sampling, sky dome, and local-light BRDF helpers
// Included by both rtx_voxel.hlsl (SM 5.0 fxc) and rtx_dxr.hlsl (SM 6.5 dxc).

#ifndef VR_RTX_COMMON_HLSLI
#define VR_RTX_COMMON_HLSLI

static const float kSkyZ = 50000.0;
static const float kPi   = 3.14159265;

float2 uvToNdc(float2 uv) { return float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0); }
float2 ndcToUV(float2 ndc) { return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5); }
float luma3(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float ign(float2 pixel, float frame)
{
    pixel += frame * 5.588238;
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

float2 r2Seq(float idx)
{
    return frac(float2(0.5, 0.5) + idx * float2(0.7548776662, 0.5698402909));
}

void buildOrthonormalBasis(float3 n, out float3 t, out float3 b)
{
    float3 up = abs(n.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    t = normalize(cross(up, n));
    b = cross(n, t);
}

float3 viewNormalFromWorld(float3 wNrm, float3 viewToW0, float3 viewToW1, float3 viewToW2)
{
    float3 vn = float3(dot(wNrm, viewToW0), dot(wNrm, viewToW1), dot(wNrm, viewToW2));
    return vn * rsqrt(max(dot(vn, vn), 1e-8));
}

// Smooth scrolling 3-octave world-space wave normal for crisp VR RT water reflections
float3 computeWaterRippleNormal(float3 wPos, float t)
{
    float2 p = wPos.xz;
    float s1 = cos(p.x * 0.55 + t * 0.72 + p.y * 0.21) * 0.55 +
               cos(p.x * 1.25 - t * 1.15 - p.y * 0.62) * 1.25 * 0.35 +
               cos(p.x * 2.60 + t * 1.75 + p.y * 1.10) * 2.60 * 0.10;
    float s2 = cos(p.y * 0.58 - t * 0.68 + p.x * 0.19) * 0.58 +
               cos(p.y * 1.31 + t * 1.08 + p.x * 0.54) * 1.31 * 0.35 +
               cos(p.y * 2.52 - t * 1.62 - p.x * 0.95) * 2.52 * 0.10;
    float slopeX = clamp(-s1 * 0.015, -0.028, 0.028);
    float slopeZ = clamp(-s2 * 0.015, -0.028, 0.028);
    return normalize(float3(slopeX, 1.0, slopeZ));
}

float2 dirToEquirectUV(float3 d)
{
    d = d * rsqrt(max(dot(d, d), 1e-8));
    float u = atan2(d.x, d.z) * (1.0 / (2.0 * kPi)) + 0.5;
    float v = 0.5 - asin(clamp(d.y, -1.0, 1.0)) * (1.0 / kPi);
    return float2(frac(u), clamp(v, 0.004, 0.996));
}

float3 evalSkyDomeCommon(float3 dir, float3 skyColor, float tmnfScale,
                         float4 sunWorld, float3 sunColor, float night)
{
    float up = saturate(dir.y * 0.5 + 0.5);
    float nClamped = saturate(night);
    float dayVis = lerp(1.0, 0.06, nClamped) * lerp(0.18, 1.0, saturate(sunWorld.w));
    float3 dayHoriz = skyColor * 0.85 * dayVis;
    float3 dayZenith = (skyColor * 0.72 + float3(0.02, 0.04, 0.09)) * dayVis;
    float3 horizon = lerp(float3(0.012, 0.016, 0.028), dayHoriz, 1.0 - nClamped);
    float3 zenith = lerp(float3(0.004, 0.007, 0.016), dayZenith, 1.0 - nClamped);
    float3 col = lerp(horizon, zenith, pow(up, 0.65));
    if (sunWorld.w > 0.02 && nClamped < 0.85)
    {
        float sd = saturate(dot(normalize(dir), normalize(sunWorld.xyz)));
        col += sunColor * (pow(sd, 64.0) * 1.4 + pow(sd, 8.0) * 0.18) * sunWorld.w * (1.0 - nClamped);
    }
    return col * max(tmnfScale * 0.45, 0.35);
}

float3 evalLocalLightSpec(float3 n, float3 viewDir, float3 lDir, float roughness, float envRefl,
                          float isCarPx, float clearcoat, float lightRad)
{
    float ndl = saturate(dot(n, lDir));
    if (ndl <= 0.005) return 0.0;
    float3 V = -viewDir;
    float ndv = saturate(dot(n, V));
    if (ndv <= 0.005) return 0.0;
    float3 H = V + lDir;
    float hLen2 = dot(H, H);
    if (hLen2 < 1e-6) return 0.0;
    H *= rsqrt(hLen2);
    float ndh = saturate(dot(n, H));

    // Area-light rough softening reduces pinpoint aliasing
    float effR = clamp(roughness + saturate(lightRad * 0.04) * 0.14, 0.055, 0.96);
    float a = max(effR * effR, 0.003);
    float a2 = a * a;
    float denom = ndh * ndh * (a2 - 1.0) + 1.0;
    float D = a2 / max(kPi * denom * denom, 1e-5);
    float F0 = max(envRefl, 0.04);
    float F = F0 + (1.0 - F0) * pow(1.0 - saturate(dot(V, H)), 5.0);
    float k = (effR + 1.0);
    k = (k * k) * 0.125;
    float gV = ndv / (ndv * (1.0 - k) + k);
    float gL = ndl / (ndl * (1.0 - k) + k);
    float spec = min(D * F * gV * gL * ndl, 6.0);

    // Extra crisp automotive clearcoat lobe on glossy car paint
    if (isCarPx > 0.5 && clearcoat > 0.01 && roughness < 0.42)
    {
        float paintMask = smoothstep(0.42, 0.16, roughness) * saturate(clearcoat);
        float aC = 0.055 * 0.055;
        float aC2 = aC * aC;
        float dC = ndh * ndh * (aC2 - 1.0) + 1.0;
        float Dcc = aC2 / max(kPi * dC * dC, 1e-5);
        float Fcc = 0.04 + 0.92 * pow(1.0 - saturate(dot(V, H)), 5.0);
        spec += min(Dcc * Fcc * ndl * 0.35, 4.5) * paintMask;
    }
    return spec.xxx;
}

#endif // VR_RTX_COMMON_HLSLI
