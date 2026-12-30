// Experimental [EXP] 3D Voxel Radiance Clipmap GI/Reflections + Shared SVGF Denoiser, À-Trous & Pure-PBR Composite
// Strictly SM 5.0 (fxc.exe), ping-pong write-only UAVs so zero typed multi-component UAV load dependency.

#include "rtx_common.hlsli"

#define GRID_X 96
#define GRID_Y 48
#define GRID_Z 96
static const float3 kGridDims = float3(GRID_X, GRID_Y, GRID_Z);
static const float3 kHalfGrid = float3(GRID_X * 0.5, GRID_Y * 0.5, GRID_Z * 0.5);

cbuffer RtxCB : register(b0)
{
    float4 g_proj;           // P00, P11, P20, P21
    float4 g_viewToW0;       // view x axis in world, camEye.x
    float4 g_viewToW1;       // view y axis in world, camEye.y
    float4 g_viewToW2;       // view z axis in world, camEye.z
    float4 g_prevW2C0;       // previous world -> view row 0
    float4 g_prevW2C1;       // previous world -> view row 1
    float4 g_prevW2C2;       // previous world -> view row 2
    float4 g_prevProj;       // previous P00, P11, P20, P21
    float4 g_sunWorld;       // xyz = toward sun, w = daylight
    float4 g_sunColor;       // rgb, w = sun strength
    float4 g_skyColor;       // rgb, w = tmnfScale
    float4 g_gridOriginSize; // xyz = snapped integer origin (mult of 4), w = voxelSize
    float4 g_prevGridOrigin; // xyz = prev integer origin, w = historyValid (0 or 1)
    float4 g_screenParams;   // halfW, halfH, 1/halfW, 1/halfH
    float4 g_fullScreen;     // fullW, fullH, 1/fullW, 1/fullH
    float4 g_rtxParams;      // giStrength, reflectStrength, shadowStrength, maxRange
    float4 g_rtxControl;     // quality (0..2), frameIndex, eye, mode (1=voxel, 2=dxr)
    float4 g_mipParams;      // dstW (or atrous step), dstH, dstD, flags (bit0=albedo, bit1=spec, bit2=motion, bit3=engLights)
    float4 g_rtxExtra;       // debugView (0..5), wetness, puddles, dryPolish
    float4 g_carInfo;        // xyz = carPos, w = carValid (0 or 1)
    float4 g_carUpAndNight;  // xyz = carUp,  w = nightFactor (0..1 from u_Sky.y)
    float4 g_headlight0;     // xyz = leftLamp, w = range
    float4 g_headlight1;     // xyz = rightLamp, w = strength
    float4 g_headlight2;     // xyz = aimDir, w = cosOuter
    float4 g_worldFlags;     // x = surfelCount, y = activeLightCount, z = floodlightsScale, w = carMoveFactor (0..1)
    float4 g_rtxStyle;       // x = clearcoat, y = roadSheen, z = localSpec, w = foliageGlow
    float4 g_rtxStyle2;      // x = wetAsphalt, y = specOcclusion, z = atmoGlow, w = stylePreset
    float4 g_proj2AndRefl;   // x = P22, y = P32, z = fullDepthNormalBits (bit0=depth, bit1=normal), w = reflectQuality
    float4 g_reflScreen;     // x = reflW, y = reflH, z = 1/reflW, w = 1/reflH
    float4 g_eye0W2C0;
    float4 g_eye0W2C1;
    float4 g_eye0W2C2;
    float4 g_eye0Proj;
    float4 g_eye0Flags;      // x = eye0ReprojValid, y = skyEnv360Bound
};

SamplerState s_linearWrap  : register(s0);
SamplerState s_linearClamp : register(s1);
SamplerState s_pointClamp  : register(s2);

float3 toReinhard(float3 c)   { c = max(c, 0.0); return c / (1.0 + luma3(c)); }
float3 fromReinhard(float3 c) { c = max(c, 0.0); return c / max(1.0 - luma3(c), 0.06); }
float3 camWorld() { return float3(g_viewToW0.w, g_viewToW1.w, g_viewToW2.w); }
float3 viewPosFromUVZ(float2 uv, float z)
{
    float2 ndc = uvToNdc(uv);
    return float3((ndc.x - g_proj.z) * z / g_proj.x, (ndc.y - g_proj.w) * z / g_proj.y, z);
}
float3 viewToWorldDir(float3 v)
{
    return v.x * g_viewToW0.xyz + v.y * g_viewToW1.xyz + v.z * g_viewToW2.xyz;
}
float3 worldToViewDir(float3 w)
{
    return float3(dot(w, g_viewToW0.xyz), dot(w, g_viewToW1.xyz), dot(w, g_viewToW2.xyz));
}
float3 worldFromUVZ(float2 uv, float z)
{
    return camWorld() + viewToWorldDir(viewPosFromUVZ(uv, z));
}
float3 worldNormalFromView(float3 nView)
{
    float3 nw = viewToWorldDir(nView);
    return nw * rsqrt(max(dot(nw, nw), 1e-8));
}

int3 toroidalAddr(int3 worldCell)
{
    int3 d = int3(GRID_X, GRID_Y, GRID_Z);
    return ((worldCell % d) + d) % d;
}

float3 evalSkyDome(float3 dir)
{
    return evalSkyDomeCommon(dir, g_skyColor.rgb, g_skyColor.w, g_sunWorld, g_sunColor.rgb, g_carUpAndNight.w);
}

// World-locked 2D value noise (strictly wPos.xz -> identical in L & R VR eyes, zero swimming)
float rtxHash21(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float rtxNoise2(float2 p)
{
    float2 ip = floor(p);
    float2 fp = frac(p);
    fp = fp * fp * (3.0 - 2.0 * fp);
    float a = rtxHash21(ip);
    float b = rtxHash21(ip + float2(1.0, 0.0));
    float c = rtxHash21(ip + float2(0.0, 1.0));
    float d = rtxHash21(ip + float2(1.0, 1.0));
    return lerp(lerp(a, b, fp.x), lerp(c, d, fp.x), fp.y);
}

float rtxFbm2(float2 p)
{
    return rtxNoise2(p) * 0.65 + rtxNoise2(p * 2.13 + float2(17.1, 31.7)) * 0.35;
}

float rtxFbm3(float2 p)
{
    float2 q = float2(rtxNoise2(p * 0.72), rtxNoise2(p * 0.72 + float2(11.3, 27.9))) - 0.5;
    float2 wp = p + q * 1.15;
    return rtxNoise2(wp) * 0.50 +
           rtxNoise2(wp * 2.41 + float2(17.1, 31.7)) * 0.32 +
           rtxNoise2(wp * 5.63 + float2(43.2, 19.4)) * 0.18;
}

float4 sampleFullND(Texture2D<float> tDepth, Texture2D<float4> tNormal, Texture2D<float4> tNdFallback, float2 uv, uint hasBits)
{
    if ((hasBits & 1u) != 0u)
    {
        float d = tDepth.SampleLevel(s_pointClamp, uv, 0);
        if (d <= 1e-9) return float4(0.0, 0.0, 1.0, kSkyZ);
        float z = min(g_proj2AndRefl.y / max(d - g_proj2AndRefl.x, 1e-12), kSkyZ);
        if (z >= kSkyZ || z <= 0.05) return float4(0.0, 0.0, 1.0, kSkyZ);
        if ((hasBits & 2u) != 0u)
        {
            float3 n = tNormal.SampleLevel(s_pointClamp, uv, 0).xyz * 2.0 - 1.0;
            float nLen2 = dot(n, n);
            if (nLen2 > 1e-6)
            {
                n *= rsqrt(nLen2);
                if (dot(n, viewPosFromUVZ(uv, z)) > 0.0) n = -n;
                return float4(n, z);
            }
        }
        float4 fb = tNdFallback.SampleLevel(s_pointClamp, uv, 0);
        return float4(fb.xyz, z);
    }
    return tNdFallback.SampleLevel(s_pointClamp, uv, 0);
}

// Exact ManiaPlanet TMapDeferredMSpecular decoding verified from GpuCache_D3D11_SM5.zip:
//   - Block_TDSN_DefWrite_p / Block_DefReadP1_p / DeferredImageReflects_CubeMap_p:
//       .x = sqrt(EnvReflectivity), .y = sqrt(SpecIntensity), .z = Gloss/Smoothness, .w = vNormal.y * 0.5 + 0.5
//   - CarSkin_DefWrite_p / CarDetails_DefWrite_p:
//       o1.x = 0.01, o1.y = sqrt(max(carGloss * 0.01, 0.0001)), o1.z = carGloss * 0.20
void decodeGameMaterialEx(float4 sp, bool hasSpec, float3 albedo, bool hasAlbedo, float3 wPos, float3 wNrm,
                          out float envRefl, out float roughness, out float specInt, out float isCar,
                          out float outIsGrass, out float outRoadSurf, out float outFlatRoad,
                          out float outDampPatch, out float outPuddleMask)
{
    envRefl = 0.0;
    specInt = 0.0;
    roughness = 0.90;
    isCar = 0.0;
    outIsGrass = 0.0;
    outRoadSurf = 0.0;
    outFlatRoad = 0.0;
    outDampPatch = 0.0;
    outPuddleMask = 0.0;
    if (hasSpec)
    {
        bool carSig = (sp.x <= 0.018) && (sp.y >= 0.022) && (sp.y <= 0.115) &&
                      (sp.z >= 0.012) && (sp.z <= 0.220) && (abs(sp.y * sp.y * 20.0 - sp.z) < 0.022);
        if (carSig)
        {
            isCar = 1.0;
            float carGloss = saturate(sp.z * 5.0);
            // Physical dielectric automotive clearcoat (F0 ~ 0.04..0.075 — NEVER chrome 0.55..0.78!)
            envRefl = lerp(0.02, 0.075, carGloss * carGloss);
            specInt = carGloss;
            roughness = lerp(0.84, 0.04, carGloss);
            if (g_rtxStyle.x > 0.01)
            {
                float paintMask = smoothstep(0.14, 0.55, carGloss) * saturate(g_rtxStyle.x);
                envRefl = max(envRefl, lerp(0.03, 0.085, carGloss) * paintMask);
                roughness = lerp(roughness, min(roughness, lerp(0.24, 0.035, carGloss)), paintMask);
            }
        }
        else
        {
            envRefl = saturate(sp.x * sp.x);
            specInt = saturate(sp.y * sp.y);
            roughness = clamp(1.0 - saturate(sp.z), 0.04, 0.96);
        }
    }

    // Suppress milky reflections/wet-haze on grass, organic dirt, and bright desert/beach sand
    float isOrganic = 0.0;
    float isDirt = 0.0;
    float isSand = 0.0;
    if (isCar < 0.5 && hasAlbedo)
    {
        float aLum = luma3(albedo);
        // Strictly require green dominance over BOTH red and blue so brown rocks/concrete never tint green!
        float greenOverR = smoothstep(0.018, 0.075, albedo.g - albedo.r * 1.06);
        float greenOverB = smoothstep(0.018, 0.075, albedo.g - albedo.b * 1.06);
        float isGrass = saturate(greenOverR * greenOverB * smoothstep(0.025, 0.09, aLum));
        outIsGrass = isGrass;
        float dirtHue = smoothstep(0.015, 0.08, albedo.r - albedo.b) *
                        smoothstep(0.008, 0.05, albedo.g - albedo.b) *
                        smoothstep(0.05, 0.35, (albedo.r - albedo.b) / max(aLum, 0.02));
        isDirt = saturate(dirtHue * (1.0 - smoothstep(0.24, 0.45, aLum)) * (1.0 - smoothstep(0.35, 0.65, envRefl)));
        float matLowEnv = 1.0 - smoothstep(0.14, 0.36, envRefl);
        float lowSpecMat = 1.0 - smoothstep(0.16, 0.38, specInt);
        // Green foliage/leaves/grass at ANY normal orientation (vertical canopies too!)
        float greenFoliage = isGrass * matLowEnv;
        // Autumn red/orange/rust leaves & dark tree bark (low-env, low-spec, warm muted chroma)
        float warmLeafChroma = smoothstep(0.012, 0.055, albedo.r - albedo.b) *
                               (1.0 - smoothstep(0.24, 0.44, aLum)) *
                               smoothstep(0.08, 0.32, (albedo.r - albedo.b) / max(aLum, 0.025));
        float autumnBarkFoliage = saturate(warmLeafChroma * matLowEnv * lowSpecMat);
        isOrganic = saturate(max(greenFoliage, max(autumnBarkFoliage * 0.90, isDirt * 0.78 * matLowEnv * smoothstep(0.20, 0.50, wNrm.y))));
        isSand = saturate(smoothstep(0.16, 0.34, aLum) *
                          smoothstep(0.025, 0.11, albedo.r - albedo.b) *
                          smoothstep(0.015, 0.08, albedo.g - albedo.b) *
                          (1.0 - smoothstep(0.10, 0.28, envRefl)));
    }
    float hardSurf = 1.0 - isOrganic;
    float roadSurf = hardSurf * (1.0 - isSand * 0.90);
    outRoadSurf = roadSurf;
    envRefl *= hardSurf;
    roughness = lerp(roughness, max(roughness, 0.88), isOrganic);

    // TMVS weather wetness / puddles / dry polish on upward-facing hard non-car surfaces
    float wetness = saturate(g_rtxExtra.y);
    float puddles = saturate(g_rtxExtra.z);
    float dryPolish = saturate(g_rtxExtra.w * 0.5);
    if (isCar < 0.5 && hardSurf > 0.01 && (wetness > 0.01 || puddles > 0.01 || dryPolish > 0.01))
    {
        float flat = smoothstep(0.78, 0.95, wNrm.y);
        float puddleMask = 0.0;
        if (puddles > 0.005)
        {
            puddleMask = smoothstep(0.75 - puddles * 0.35, 0.95 - puddles * 0.35,
                0.5 + 0.25 * sin(wPos.x * 0.23) * cos(wPos.z * 0.27) + 0.25 * sin(wPos.x * 0.51 + wPos.z * 0.43))
                * flat * saturate(wetness * 2.0 + puddles) * hardSurf;
        }
        float wetEnv = max(wetness * lerp(0.08, 0.55, flat) * hardSurf, max(puddleMask * 0.88, dryPolish * flat * 0.48 * hardSurf));
        float wetRough = lerp(0.90, 0.04, max(puddleMask, max(wetness * lerp(0.25, 0.72, flat), dryPolish * flat * 0.65) * hardSurf));
        envRefl = max(envRefl, wetEnv);
        roughness = min(roughness, wetRough);
    }

    // Next-gen style road micro-roughness (roadSheen) & physical wet asphalt + organic RT puddles (wetAsphalt)
    float roadSheen = g_rtxStyle.y;
    float wetAsphalt = g_rtxStyle2.x;
    if (isCar < 0.5 && roadSurf > 0.02 && (roadSheen > 0.01 || wetAsphalt > 0.01))
    {
        float flatRoad = smoothstep(0.62, 0.90, wNrm.y) * roadSurf;
        outFlatRoad = flatRoad;
        if (flatRoad > 0.005)
        {
            float paintLineSuppress = hasAlbedo ? smoothstep(0.28, 0.52, luma3(albedo)) : 0.0;
            float macroN = 0.0;
            bool hasMacroN = false;
            if (wetAsphalt > 0.01)
            {
                // Seamless 2-octave damp rain-film + softly feathered puddles (no hard sticker blobs)
                float wetScale = saturate(wetAsphalt);
                macroN = rtxFbm2(wPos.xz * 0.115);
                hasMacroN = true;
                float fineBreak = rtxNoise2(wPos.xz * 0.65 + float2(7.3, 19.1));
                float wetFilm = (0.38 + 0.62 * smoothstep(0.22, 0.78, macroN)) * flatRoad * wetScale;
                float puddleRaw = macroN * 0.80 + fineBreak * 0.20;
                float puddleMask = smoothstep(0.46, 0.84, puddleRaw) *
                                   smoothstep(0.84, 0.96, wNrm.y) * roadSurf * wetScale;
                outDampPatch = wetFilm;
                outPuddleMask = puddleMask;
                envRefl = max(envRefl, max(wetFilm * 0.24, puddleMask * 0.56));
                roughness = min(roughness, lerp(0.80, 0.075, max(puddleMask * 0.92, wetFilm * 0.62)));
            }
            if (roadSheen > 0.01)
            {
                float medN = hasMacroN ? macroN : rtxNoise2(wPos.xz * 0.34);
                float sheenVar = saturate(0.35 + 0.65 * medN) * (1.0 - paintLineSuppress * 0.45) * flatRoad * saturate(roadSheen);
                envRefl = max(envRefl, 0.055 * sheenVar);
                roughness = min(roughness, lerp(0.76, 0.32, sheenVar));
            }
        }
    }
    if (isCar < 0.5 && isDirt > 0.10 && outIsGrass < 0.15 && wetAsphalt > 0.25 && wNrm.y > 0.85)
    {
        float dirtWet = saturate((wetAsphalt - 0.25) * 1.4) *
                        smoothstep(0.45, 0.80, rtxFbm2(wPos.xz * 0.14)) *
                        smoothstep(0.85, 0.96, wNrm.y) * isDirt * (1.0 - outIsGrass);
        if (dirtWet > 0.005)
        {
            outDampPatch = max(outDampPatch, dirtWet * 0.55);
            envRefl = max(envRefl, dirtWet * 0.16);
            roughness = min(roughness, lerp(0.82, 0.20, dirtWet));
        }
    }
    if (isOrganic > 0.01 && outDampPatch < 0.01)
    {
        roughness = max(roughness, isOrganic * 0.78);
    }
}

void decodeGameMaterial(float4 sp, bool hasSpec, float3 albedo, bool hasAlbedo, float3 wPos, float3 wNrm,
                        out float envRefl, out float roughness, out float specInt, out float isCar)
{
    float _g, _r, _f, _d, _p;
    decodeGameMaterialEx(sp, hasSpec, albedo, hasAlbedo, wPos, wNrm, envRefl, roughness, specInt, isCar, _g, _r, _f, _d, _p);
}

// =================================================================================
// Fullscreen Vertex Shader
// =================================================================================
struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VS_RtxFull(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

// =================================================================================
// 0. CS_RtxDownsampleLit: RTX-res emissive-preserving HDR + decoded game PBR material + point-sampled normal/depth
// =================================================================================
Texture2D<float4>   t_hdrFull       : register(t0);
Texture2D<float4>   t_specFull      : register(t1);
Texture2D<float4>   t_ndHalfDown    : register(t2);
Texture2D<float4>   t_engLightsFull : register(t3);
Texture2D<float4>   t_albedoFull    : register(t4);
Texture2D<float4>   t_waterFogDown  : register(t5);
RWTexture2D<float4> u_litHalf       : register(u0);
RWTexture2D<float4> u_matHalf       : register(u1);
RWTexture2D<float4> u_ndRtx         : register(u2);

float3 sanitizeHdrTap(float3 c)
{
    return float3(
        isfinite(c.x) ? clamp(c.x, 0.0, 16.0) : 0.0,
        isfinite(c.y) ? clamp(c.y, 0.0, 16.0) : 0.0,
        isfinite(c.z) ? clamp(c.z, 0.0, 16.0) : 0.0);
}

[numthreads(8, 8, 1)]
void CS_RtxDownsampleLit(uint3 tid : SV_DispatchThreadID)
{
    uint hw = (uint)g_screenParams.x;
    uint hh = (uint)g_screenParams.y;
    if (tid.x >= hw || tid.y >= hh) return;

    float2 uv = (float2(tid.xy) + 0.5) * g_screenParams.zw;
    float2 d = g_screenParams.zw * 0.25;
    float3 c00 = sanitizeHdrTap(t_hdrFull.SampleLevel(s_linearClamp, uv + float2(-d.x, -d.y), 0).rgb);
    float3 c10 = sanitizeHdrTap(t_hdrFull.SampleLevel(s_linearClamp, uv + float2( d.x, -d.y), 0).rgb);
    float3 c01 = sanitizeHdrTap(t_hdrFull.SampleLevel(s_linearClamp, uv + float2(-d.x,  d.y), 0).rgb);
    float3 c11 = sanitizeHdrTap(t_hdrFull.SampleLevel(s_linearClamp, uv + float2( d.x,  d.y), 0).rgb);

    float3 avg = 0.25 * (c00 + c10 + c01 + c11);
    float3 peak = max(max(c00, c10), max(c01, c11));
    float3 lit = min(avg, 8.0);

    uint flags = (uint)round(g_mipParams.w);
    float emW = 0.0;
    if ((flags & 8u) != 0u)
    {
        float3 el00 = sanitizeHdrTap(t_engLightsFull.SampleLevel(s_linearClamp, uv + float2(-d.x, -d.y), 0).rgb);
        float3 el10 = sanitizeHdrTap(t_engLightsFull.SampleLevel(s_linearClamp, uv + float2( d.x, -d.y), 0).rgb);
        float3 el01 = sanitizeHdrTap(t_engLightsFull.SampleLevel(s_linearClamp, uv + float2(-d.x,  d.y), 0).rgb);
        float3 el11 = sanitizeHdrTap(t_engLightsFull.SampleLevel(s_linearClamp, uv + float2( d.x,  d.y), 0).rgb);
        float3 elMax = max(max(el00, el10), max(el01, el11));
        float elPeak = max(elMax.r, max(elMax.g, elMax.b));
        emW = smoothstep(0.025, 0.30, elPeak);
    }
    else
    {
        emW = smoothstep(3.5, 7.0, luma3(peak));
    }

    float4 nd = t_ndHalfDown.SampleLevel(s_pointClamp, uv, 0);
    u_ndRtx[tid.xy] = nd;
    float3 surfNrm = float3(0.0, 1.0, 0.0);
    float surfIsCar = 0.0;
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        u_matHalf[tid.xy] = float4(0.0, 1.0, 0.0, 0.0);
    }
    else
    {
        float3 wPos = worldFromUVZ(uv, nd.w);
        float3 wNrm = worldNormalFromView(nd.xyz);
        float3 viewDir = normalize(wPos - camWorld());
        if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
        bool hasSpec = ((flags & 2u) != 0u);
        bool hasAlbedo = ((flags & 1u) != 0u);
        float4 sp = hasSpec ? t_specFull.SampleLevel(s_pointClamp, uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
        float3 albedo = float3(0.45, 0.45, 0.45);
        if (hasAlbedo)
        {
            float3 a = t_albedoFull.SampleLevel(s_pointClamp, uv, 0).rgb;
            albedo = a * a;
        }
        float envRefl, rough, specInt, isCar;
        decodeGameMaterial(sp, hasSpec, albedo, hasAlbedo, wPos, wNrm, envRefl, rough, specInt, isCar);
        if ((flags & 64u) != 0u && isCar < 0.5)
        {
            float4 wFog = t_waterFogDown.SampleLevel(s_pointClamp, uv, 0);
            if (all(isfinite(wFog)) && wFog.a > 0.015)
            {
                float wMask = smoothstep(0.015, 0.07, wFog.a);
                float3 waterNrmW = computeWaterRippleNormal(wPos, g_mipParams.z);
                float3 blendedN = normalize(lerp(wNrm, waterNrmW, wMask));
                u_ndRtx[tid.xy] = float4(viewNormalFromWorld(blendedN, g_viewToW0.xyz, g_viewToW1.xyz, g_viewToW2.xyz), nd.w);
                wNrm = blendedN;
                envRefl = max(envRefl, 0.85 * wMask);
                rough = min(rough, lerp(rough, 0.055, wMask));
            }
        }
        surfNrm = wNrm;
        surfIsCar = isCar;
        u_matHalf[tid.xy] = float4(envRefl, rough, specInt, isCar);
    }

    if (nd.w >= kSkyZ || nd.w <= 0.05 || surfIsCar > 0.5)
    {
        emW = 0.0;
    }
    else
    {
        float upFloorAtten = smoothstep(0.86, 0.58, surfNrm.y);
        float pMax = max(peak.r, max(peak.g, peak.b));
        float pMin = min(peak.r, min(peak.g, peak.b));
        float sat = (pMax - pMin) / max(pMax, 0.05);
        float neonFloor = smoothstep(1.8, 3.8, luma3(peak)) * smoothstep(0.45, 0.80, sat);
        emW *= max(upFloorAtten, neonFloor);
    }
    lit = lerp(lit, min(peak, 10.0), emW * 0.85);
    u_litHalf[tid.xy] = float4(lit, emW);
}

// =================================================================================
// 1. CS_VoxelScrollDecay: toroidal scroll & temporal fade (prev SRV -> curr UAV)
// =================================================================================
Texture3D<float4>   t_voxelSrc0 : register(t0);
RWTexture3D<float4> u_voxelDst0 : register(u0);

[numthreads(4, 4, 4)]
void CS_VoxelScrollDecay(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= GRID_X || tid.y >= GRID_Y || tid.z >= GRID_Z) return;

    int3 origin = int3(round(g_gridOriginSize.xyz));
    int3 prevOrigin = int3(round(g_prevGridOrigin.xyz));
    int3 halfG = int3(GRID_X / 2, GRID_Y / 2, GRID_Z / 2);

    int3 worldCell = origin - halfG + int3(tid);
    int3 addr = toroidalAddr(worldCell);

    bool insidePrev = (g_prevGridOrigin.w > 0.5) &&
                      all(worldCell >= (prevOrigin - halfG)) &&
                      all(worldCell <  (prevOrigin + halfG));
    if (!insidePrev)
    {
        u_voxelDst0[addr] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 v = t_voxelSrc0.Load(int4(addr, 0));
    float voxelSize = max(g_gridOriginSize.w, 0.25);
    float3 wCenter = (float3(worldCell) + 0.5) * voxelSize;
    float rgbDecay = 0.88;
    float aDecay = 0.86;
    if (g_carInfo.w > 0.5)
    {
        float3 d = wCenter - g_carInfo.xyz;
        if (dot(d, d) < (4.8 * 4.8))
        {
            rgbDecay = 0.50;
            aDecay = 0.45;
        }
    }
    v.rgb *= rgbDecay;
    v.a *= aDecay;
    if (v.a < 0.01) v = float4(0.0, 0.0, 0.0, 0.0);
    u_voxelDst0[addr] = v;
}

// =================================================================================
// 1b. PS_SampleAvgColor: 2x1 probe (px0: rgb=avg, a=peakLuma | px1: r=avgAlpha, g=minAlpha)
// =================================================================================
Texture2D<float4> t_albedoProbe : register(t0);

float4 PS_SampleAvgColor(VSOut i) : SV_Target
{
    static const float kGrid[4] = { 0.125, 0.375, 0.625, 0.875 };
    if (i.pos.x >= 1.0)
    {
        static const float kAlphaGrid[5] = { 0.10, 0.30, 0.50, 0.70, 0.90 };
        float aSum = 0.0;
        float aMin = 1.0;
        [unroll] for (int y = 0; y < 5; ++y)
        {
            [unroll] for (int x = 0; x < 5; ++x)
            {
                float a = t_albedoProbe.SampleLevel(s_linearClamp, float2(kAlphaGrid[x], kAlphaGrid[y]), 0.0).a;
                a = isfinite(a) ? saturate(a) : 1.0;
                aSum += a;
                aMin = min(aMin, a);
            }
        }
        float am = t_albedoProbe.SampleLevel(s_linearClamp, float2(0.50, 0.50), 6.0).a;
        am = isfinite(am) ? saturate(am) : 1.0;
        float avgAlpha = lerp(aSum * (1.0 / 25.0), am, 0.25);
        return float4(saturate(avgAlpha), saturate(aMin), 0.0, 1.0);
    }
    float3 sum = 0.0;
    float peak = 0.0;
    [unroll] for (int y = 0; y < 4; ++y)
    {
        [unroll] for (int x = 0; x < 4; ++x)
        {
            float3 c = t_albedoProbe.SampleLevel(s_linearClamp, float2(kGrid[x], kGrid[y]), 2.0).rgb;
            c = isfinite(c.x + c.y + c.z) ? clamp(c, 0.0, 4.0) : float3(0.0, 0.0, 0.0);
            sum += c;
            peak = max(peak, luma3(c));
        }
    }
    float3 cm = t_albedoProbe.SampleLevel(s_linearClamp, float2(0.50, 0.50), 6.0).rgb;
    cm = isfinite(cm.x + cm.y + cm.z) ? clamp(cm, 0.0, 4.0) : float3(0.0, 0.0, 0.0);
    float3 avg = lerp(sum * (1.0 / 16.0), cm, 0.5);
    peak = max(peak, luma3(cm));
    return float4(clamp(avg, 0.0, 4.0), clamp(peak, 0.0, 4.0));
}

// Blit diffuse texture into 64x64 atlas tile with 2px wrapped gutter (pixels 2..61 = [0..1])
float4 PS_BlitAtlasTile(VSOut i) : SV_Target
{
    float2 wrapUv = (i.uv * 64.0 - 2.0) / 60.0;
    float3 c = t_albedoProbe.SampleLevel(s_linearWrap, wrapUv, 1.5).rgb;
    c = isfinite(c.x + c.y + c.z) ? clamp(c, 0.0, 1.5) : float3(0.42, 0.42, 0.42);
    return float4(sqrt(saturate(c)), 1.0);
}

// =================================================================================
// 1c. CS_VoxelInjectWorld3D: injects real 3D static + live car surfels into mip0 UAV
// =================================================================================
struct WorldSurfel
{
    float4 posAndRadius;
    float4 nrmAndFlags;
    float4 albedoAndEmissive;
};
StructuredBuffer<WorldSurfel> t_worldSurfels : register(t0);

[numthreads(64, 1, 1)]
void CS_VoxelInjectWorld3D(uint3 tid : SV_DispatchThreadID)
{
    uint count = (uint)round(g_mipParams.x);
    if (tid.x >= count) return;

    WorldSurfel sf = t_worldSurfels[tid.x];
    float3 wPos = sf.posAndRadius.xyz;
    float voxelSize = max(g_gridOriginSize.w, 0.25);

    int3 origin = int3(round(g_gridOriginSize.xyz));
    int3 halfG = int3(GRID_X / 2, GRID_Y / 2, GRID_Z / 2);
    int3 worldCell = int3(floor(wPos / voxelSize));
    if (any(worldCell < (origin - halfG)) || any(worldCell >= (origin + halfG))) return;

    float3 n = sf.nrmAndFlags.xyz;
    float nl2 = dot(n, n);
    n = (nl2 > 1e-6) ? (n * rsqrt(nl2)) : float3(0.0, 1.0, 0.0);
    float3 sDir = normalize(g_sunWorld.xyz);
    float night = saturate(g_carUpAndNight.w);
    float dayVis = lerp(1.0, 0.08, night) * lerp(0.22, 1.0, saturate(g_sunWorld.w));
    float ndl = saturate(abs(dot(n, sDir)));
    float3 hemi = lerp(float3(0.015, 0.022, 0.04), g_skyColor.rgb * 0.55 * dayVis + float3(0.05, 0.06, 0.08) * dayVis, 0.5 + 0.5 * n.y);
    float3 sun = g_sunColor.rgb * (ndl * g_sunWorld.w * (1.0 - night) * 0.90);
    float3 rad = sf.albedoAndEmissive.rgb * (hemi + sun) * max(g_skyColor.w * 0.45, 0.35) + sf.albedoAndEmissive.rgb * sf.albedoAndEmissive.w;
    if (g_worldFlags.z > 0.01)
    {
        float tScale = clamp(g_skyColor.w, 0.45, 1.85);
        rad += float3(1.0, 0.80, 0.56) * (g_worldFlags.z * ndl * tScale * 0.85);
    }

    bool isDyn = (sf.nrmAndFlags.w > 0.5);
    int3 addr = toroidalAddr(worldCell);
    u_voxelDst0[addr] = float4(clamp(rad, 0.0, 12.0), isDyn ? 0.92 : 0.85);
}

// =================================================================================
// 2. CS_VoxelInject: quarter-res G-buffer radiance injection into mip0 UAV
// =================================================================================
Texture2D<float4> t_ndHalfInj  : register(t0);
Texture2D<float4> t_colHalfInj : register(t1);

[numthreads(8, 8, 1)]
void CS_VoxelInject(uint3 tid : SV_DispatchThreadID)
{
    uint2 px = tid.xy * 2u;
    uint hw = (uint)g_screenParams.x;
    uint hh = (uint)g_screenParams.y;
    if (px.x >= hw || px.y >= hh) return;

    int2 maxHalf = int2((int)hw - 1, (int)hh - 1);
    bool found = false;
    float bestLuma = -1.0;
    float bestZ = kSkyZ;
    int2 bestPx = int2(px);
    float3 bestCol = 0.0;
    float bestEm = 0.0;

    [unroll] for (int oy = 0; oy < 2; ++oy)
    {
        [unroll] for (int ox = 0; ox < 2; ++ox)
        {
            int2 sp = clamp(int2(px) + int2(ox, oy), int2(0, 0), maxHalf);
            float z = t_ndHalfInj.Load(int3(sp, 0)).w;
            if (z < kSkyZ && z > 0.05)
            {
                float4 col4 = t_colHalfInj.Load(int3(sp, 0));
                float3 col = sanitizeHdrTap(col4.rgb);
                float lum = luma3(col);
                if (!found || lum > bestLuma + 0.02 || (abs(lum - bestLuma) <= 0.02 && z < bestZ))
                {
                    found = true;
                    bestLuma = lum;
                    bestZ = z;
                    bestPx = sp;
                    bestCol = col;
                    bestEm = saturate(col4.a);
                }
            }
        }
    }
    if (!found) return;

    float2 uv = (float2(bestPx) + 0.5) * g_screenParams.zw;
    float3 wPos = worldFromUVZ(uv, bestZ);
    float voxelSize = max(g_gridOriginSize.w, 0.25);

    int3 origin = int3(round(g_gridOriginSize.xyz));
    int3 halfG = int3(GRID_X / 2, GRID_Y / 2, GRID_Z / 2);
    int3 worldCell = int3(floor(wPos / voxelSize));

    if (any(worldCell < (origin - halfG)) || any(worldCell >= (origin + halfG))) return;

    bestCol = min(bestCol * lerp(1.0, 2.6, bestEm), 14.0);
    int3 addr = toroidalAddr(worldCell);
    u_voxelDst0[addr] = float4(bestCol, 0.96);
}

// =================================================================================
// 3. CS_VoxelMipDown: 2x2x2 occupancy-weighted downsample (src SRV -> dst UAV)
// =================================================================================
[numthreads(4, 4, 4)]
void CS_VoxelMipDown(uint3 tid : SV_DispatchThreadID)
{
    uint3 dstDims = uint3((uint)g_mipParams.x, (uint)g_mipParams.y, (uint)g_mipParams.z);
    if (any(tid >= dstDims)) return;

    int3 base = int3(tid) * 2;
    float3 radSum = 0.0;
    float occSum = 0.0;
    [unroll] for (int z = 0; z < 2; ++z)
    {
        [unroll] for (int y = 0; y < 2; ++y)
        {
            [unroll] for (int x = 0; x < 2; ++x)
            {
                float4 s = t_voxelSrc0.Load(int4(base + int3(x, y, z), 0));
                radSum += s.rgb * s.a;
                occSum += s.a;
            }
        }
    }
    float3 avgRad = (occSum > 1e-4) ? (radSum / occSum) : 0.0;
    float avgOcc = saturate(occSum * 0.28);
    u_voxelDst0[tid] = float4(avgRad, avgOcc);
}

// =================================================================================
// 4. CS_VoxelConeTrace: half-res 3D cone-traced GI + material-aware reflections + soft sun shadow
// =================================================================================
struct WorldLight
{
    float4 posAndRadius;
    float4 colorAndRange;
    float4 dirAndCosCone;
};

Texture2D<float4>            t_ndHalfCT    : register(t0);
Texture3D<float4>            t_vox0        : register(t1);
Texture3D<float4>            t_vox1        : register(t2);
Texture3D<float4>            t_vox2        : register(t3);
Texture2D<float4>            t_litHalfCT   : register(t4);
Texture2D<float4>            t_matHalfCT   : register(t5);
StructuredBuffer<WorldLight> t_worldLights : register(t6);
Texture2D<float4>            t_skyEnv360   : register(t7);
Texture2D<float4>            t_eye0NdVox   : register(t8);
Texture2D<float4>            t_eye0GiVox   : register(t9);
Texture2D<float4>            t_eye0VisVox  : register(t10);
RWTexture2D<float4>          u_giOut       : register(u0);
RWTexture2D<float4>          u_reflOut     : register(u1);
RWTexture2D<float4>          u_headVisOut  : register(u2);

float3 evalEnvVoxel(float3 dir)
{
    if (g_worldFlags.x > 0.5)
    {
        float3 c = t_skyEnv360.SampleLevel(s_linearWrap, dirToEquirectUV(dir), 0).rgb;
        return isfinite(c.x + c.y + c.z) ? clamp(c, 0.0, 12.0) : evalSkyDome(dir);
    }
    return evalSkyDome(dir);
}

float4 sampleClipmap(float3 worldPos, float coneDiam)
{
    float voxelSize = max(g_gridOriginSize.w, 0.25);
    float3 origin = g_gridOriginSize.xyz;
    float3 rel = (worldPos / voxelSize) - (origin - kHalfGrid);
    float3 nrm = rel / kGridDims;
    if (any(nrm < 0.02) || any(nrm > 0.98)) return float4(0.0, 0.0, 0.0, 0.0);

    float3 uvw = frac(worldPos / (voxelSize * kGridDims));
    float mip = log2(max(coneDiam / voxelSize, 1.0));
    if (mip <= 0.6)
    {
        return t_vox0.SampleLevel(s_linearWrap, uvw, 0);
    }
    else if (mip <= 1.6)
    {
        float f = saturate(mip - 0.6);
        return lerp(t_vox0.SampleLevel(s_linearWrap, uvw, 0), t_vox1.SampleLevel(s_linearWrap, uvw, 0), f);
    }
    else
    {
        float f = saturate(mip - 1.6);
        return lerp(t_vox1.SampleLevel(s_linearWrap, uvw, 0), t_vox2.SampleLevel(s_linearWrap, uvw, 0), f);
    }
}

float4 traceCone(float3 origin, float3 dir, float spread, float maxDist, float startMul)
{
    float voxelSize = max(g_gridOriginSize.w, 0.25);
    float t = voxelSize * startMul;
    float3 accRad = 0.0;
    float accOcc = 0.0;
    [loop] for (int step = 0; step < 12 && t < maxDist && accOcc < 0.96; ++step)
    {
        float diam = max(voxelSize, t * spread * 2.0);
        float4 s = sampleClipmap(origin + dir * t, diam);
        float w = (1.0 - accOcc) * s.a;
        accRad += w * s.rgb;
        accOcc += w;
        t += max(diam * 0.72, voxelSize * 0.9);
    }
    return float4(accRad, saturate(accOcc));
}

[numthreads(8, 8, 1)]
void CS_VoxelConeTrace(uint3 tid : SV_DispatchThreadID)
{
    uint hw = (uint)g_screenParams.x;
    uint hh = (uint)g_screenParams.y;
    if (tid.x >= hw || tid.y >= hh) return;

    float4 nd = t_ndHalfCT.Load(int3(tid.xy, 0));
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        u_giOut[tid.xy] = float4(0.0, 0.0, 0.0, 1.0);
        u_reflOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        u_headVisOut[tid.xy] = float4(1.0, 1.0, 1.0, 0.0);
        return;
    }

    float2 uv = (float2(tid.xy) + 0.5) * g_screenParams.zw;
    float3 wPos = worldFromUVZ(uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 viewDir = normalize(wPos - camWorld());
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
    float voxelSize = max(g_gridOriginSize.w, 0.25);
    float maxRange = max(g_rtxParams.w, 16.0);
    int quality = (int)round(g_rtxControl.x);
    float frame = g_rtxControl.y;

    float3 rayOrigin = wPos + wNrm * (voxelSize * 1.15);
    float3 tangent, bitangent;
    buildOrthonormalBasis(wNrm, tangent, bitangent);

    // Stereo Eye 0 -> Eye 1 view-independent reprojection (skips ~88-92% of voxel GI/light/shadow cones on Eye 1!)
    bool reprojOk = false;
    float3 giRad = 0.0;
    float aoVis = 1.0;
    float sunVis = 1.0;
    float headVis = 1.0;
    float isDyn = 0.0;
    float3 localSpecAcc = 0.0;
    bool wantLocalSpec = (g_rtxStyle.z > 0.01);
    float4 mat = t_matHalfCT.Load(int3(tid.xy, 0));
    float envRefl = mat.r;
    float roughness = clamp(mat.g, 0.03, 0.98);
    float isCarPx = mat.a;

    if (g_eye0Flags.x > 0.5)
    {
        float4 wp4 = float4(wPos, 1.0);
        float3 e0v = float3(dot(wp4, g_eye0W2C0), dot(wp4, g_eye0W2C1), dot(wp4, g_eye0W2C2));
        if (e0v.z > 0.15)
        {
            float2 e0uv = ndcToUV(float2(e0v.x * g_eye0Proj.x / e0v.z + g_eye0Proj.z,
                                         e0v.y * g_eye0Proj.y / e0v.z + g_eye0Proj.w));
            if (all(e0uv >= 0.002) && all(e0uv <= 0.998))
            {
                int2 e0px = clamp(int2(floor(e0uv * float2(hw, hh))), int2(0, 0), int2(max((int)hw - 1, 0), max((int)hh - 1, 0)));
                float4 e0Nd = t_eye0NdVox.Load(int3(e0px, 0));
                if (e0Nd.w > 0.05 && e0Nd.w < kSkyZ && abs(e0Nd.w - e0v.z) <= max(e0v.z * 0.03, 0.08))
                {
                    float3 nE0W = e0Nd.x * g_eye0W2C0.xyz +
                                  e0Nd.y * g_eye0W2C1.xyz +
                                  e0Nd.z * g_eye0W2C2.xyz;
                    nE0W *= rsqrt(max(dot(nE0W, nE0W), 1e-8));
                    if (dot(nE0W, wNrm) >= 0.94)
                    {
                        u_giOut[tid.xy] = t_eye0GiVox.Load(int3(e0px, 0));
                        u_headVisOut[tid.xy] = t_eye0VisVox.Load(int3(e0px, 0));
                        if (g_proj2AndRefl.w >= 0.5)
                        {
                            u_reflOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
                            return;
                        }
                        reprojOk = true;
                    }
                }
            }
        }
    }

    if (!reprojOk)
    {
    // Diffuse GI + Voxel AO hemisphere cones
    int coneCount = (quality <= 0) ? 3 : ((quality == 1) ? 5 : 7);
    float rot = ign(float2(tid.xy), frame) * (2.0 * kPi);
    float giOcc = 0.0;
    [loop] for (int c = 0; c < coneCount; ++c)
    {
        float ang = rot + (float)c * (2.0 * kPi / (float)coneCount);
        float elev = (c == 0) ? 0.92 : (0.48 + 0.22 * (float)(c & 1));
        float radH = sqrt(saturate(1.0 - elev * elev));
        float3 dir = normalize(tangent * (cos(ang) * radH) + bitangent * (sin(ang) * radH) + wNrm * elev);
        float4 hit = traceCone(rayOrigin, dir, 0.58, maxRange * 0.72, 1.1);
        float night = saturate(g_carUpAndNight.w);
        float skyScale = lerp(0.05, 0.20, night);
        float3 skyMiss = evalEnvVoxel(dir);
        float sLum = luma3(skyMiss);
        float cLum = min(sLum, lerp(0.55, 1.80, night));
        giRad += hit.rgb * 1.65 + (1.0 - hit.a) * skyMiss * (cLum / max(sLum, 1e-4)) * skyScale;
        giOcc += hit.a;
    }
    giRad /= (float)coneCount;
    aoVis = saturate(1.0 - (giOcc / (float)coneCount) * 0.85);

    // Direct 3D World Lights RIS (car taillights/brake/turbo + per-map static emitters)
    int lightCount = min((int)round(g_worldFlags.y), 16);
    if (g_rtxParams.x > 0.01 && lightCount > 0)
    {
        float uPick = frac(rot * 0.15915494 + frame * 0.61803399);
        float totalW = 0.0, selW = 0.0;
        int selIdx = -1;
        float3 selDir = 0.0;
        float selDist = 0.0, selR2 = 0.0, selNdl = 0.0, selReach = 0.0, selCone = 0.0;
        float3 carDirect = 0.0;

        [loop] for (int li = 0; li < lightCount; ++li)
        {
            WorldLight L = t_worldLights[li];
            bool isCarLight = (L.posAndRadius.w < 0.0);
            if (isCarLight && isCarPx > 0.5) continue;
            float lightRad = abs(L.posAndRadius.w);
            float3 toL = L.posAndRadius.xyz - wPos;
            float dist2 = dot(toL, toL);
            float range = max(L.colorAndRange.w, 1.0);
            if (dist2 > range * range) continue;
            float dist = sqrt(max(dist2, 1e-6));
            if (dist < max(lightRad * 0.35, 0.25)) continue;
            float3 lDir = toL / dist;
            float cone = 1.0;
            if (L.dirAndCosCone.w > -1.5)
            {
                cone = smoothstep(L.dirAndCosCone.w, min(L.dirAndCosCone.w + 0.14, 0.995), dot(-lDir, L.dirAndCosCone.xyz));
                if (cone <= 0.002) continue;
            }
            float rr = dist / range;
            float reach = saturate(1.0 - rr * rr);
            reach *= reach;
            float r2 = lightRad * lightRad;
            float ndl = saturate(dot(wNrm, lDir));
            float w = luma3(L.colorAndRange.rgb) * cone * reach * saturate(ndl + 0.15) / (dist2 + r2 + 0.35);
            if (w <= 1e-5) continue;
            if (isCarLight)
            {
                float att = cone * reach / (dist2 + r2 + 0.35);
                carDirect += L.colorAndRange.rgb * att * ndl * 0.85;
                if (wantLocalSpec)
                {
                    float3 spL = evalLocalLightSpec(wNrm, viewDir, lDir, roughness, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                    localSpecAcc += L.colorAndRange.rgb * att * spL * 1.15;
                }
                continue;
            }
            totalW += w;
            float uStep = frac(uPick * 13.37 + (float)li * 0.61803399);
            if (uStep * totalW < w || selIdx < 0)
            {
                selIdx = li;
                selW = w;
                selDir = lDir;
                selDist = dist;
                selR2 = r2;
                selNdl = ndl;
                selReach = reach;
                selCone = cone;
            }
        }
        giRad += min(carDirect, 6.0);
        if (selIdx >= 0 && selNdl > 0.01)
        {
            WorldLight L = t_worldLights[selIdx];
            float lightRad = abs(L.posAndRadius.w);
            float4 shL = traceCone(rayOrigin, selDir, 0.08, max(selDist - lightRad * 0.8 - 0.6, 0.0), 1.0);
            float visL = saturate(1.0 - shL.a);
            float3 contrib = L.colorAndRange.rgb * (totalW / max(selW, 1e-4)) * selCone * selReach *
                             (selNdl / (selDist * selDist + selR2 + 0.35)) * visL * 0.85;
            giRad += min(contrib, 6.0);
            if (wantLocalSpec && visL > 0.02)
            {
                float3 spW = evalLocalLightSpec(wNrm, viewDir, selDir, roughness, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                float3 specC = L.colorAndRange.rgb * (totalW / max(selW, 1e-4)) * selCone * selReach *
                               (visL / (selDist * selDist + selR2 + 0.35)) * spW * 1.35;
                float sLum = luma3(specC);
                localSpecAcc += specC * ((sLum / (1.0 + sLum * 0.45)) / max(sLum, 1e-4));
            }
        }
    }

    // Soft sun shadow cone
    bool tracedSun = false;
    if (g_rtxParams.z > 0.01 && g_sunWorld.w > 0.05)
    {
        float3 sDir = normalize(g_sunWorld.xyz);
        if (dot(wNrm, sDir) > -0.10)
        {
            tracedSun = true;
            float4 sh = traceCone(rayOrigin, sDir, 0.09, min(maxRange * 0.75, 64.0), 1.6);
            sunVis = saturate(1.0 - sh.a);
        }
    }
    float visRaw = tracedSun ? (aoVis * 0.50 + sunVis * 0.50) : aoVis;
    float visibility = lerp(0.18, 1.0, visRaw);

    // Voxel-shadowed car headlights mask (prevents headlight spill through walls/hills)
    if (g_headlight1.w > 0.01)
    {
        float3 lampMid = 0.5 * (g_headlight0.xyz + g_headlight1.xyz);
        float3 toPt = wPos - lampMid;
        float dist = length(toPt);
        if (dist > 2.2 && dist < g_headlight0.w * 1.05)
        {
            float3 dPt = toPt / dist;
            if (dot(dPt, g_headlight2.xyz) > (g_headlight2.w - 0.10))
            {
                float4 shH = traceCone(wPos + wNrm * (voxelSize * 0.8), -dPt, 0.06, max(dist - 1.5, 0.0), 0.9);
                headVis = saturate(1.0 - shH.a * 1.15);
            }
        }
    }

    isDyn = (g_carInfo.w > 0.5 && length(wPos - g_carInfo.xyz) < 9.5) ? 1.0 : 0.0;
    u_giOut[tid.xy] = float4(clamp(giRad, 0.0, 12.0), aoVis);
    u_headVisOut[tid.xy] = float4(headVis, sunVis, aoVis, isDyn);
    } // end !reprojOk

    // Material-aware specular reflection cone (skipped when CS_VoxelTraceRefl handles Medium/High)
    float3 reflRad = 0.0;
    float reflConf = 0.0;
    if (g_proj2AndRefl.w < 0.5)
    {
        if (g_rtxParams.y > 0.01 && !(envRefl < 0.04 && roughness > 0.58))
        {
            float3 rDir = normalize(reflect(viewDir, wNrm));
            float spread = (roughness < 0.14) ? 0.04 : lerp(0.05, 0.35, roughness * roughness);
            float4 rh = traceCone(rayOrigin, rDir, spread, maxRange, 1.0);
            float3 envCol = evalEnvVoxel(rDir);
            reflRad = rh.rgb * 1.25 + (1.0 - rh.a) * envCol;
            reflConf = saturate(0.75 + rh.a * 0.25);
        }
        if (wantLocalSpec && luma3(localSpecAcc) > 1e-4)
        {
            float3 lsAdd = min(localSpecAcc * g_rtxStyle.z, 8.0);
            reflRad += lsAdd;
            reflConf = max(reflConf, saturate(luma3(lsAdd) * 2.5));
        }
    }
    u_reflOut[tid.xy] = float4(clamp(reflRad, 0.0, 14.0), reflConf);
}

// =================================================================================
// 5. CS_RtxDenoise: SVGF Stage 1 — 3x3 statistical firefly clamp + geometric temporal accumulation
// =================================================================================
Texture2D<float4>   t_giRaw         : register(t0);
Texture2D<float4>   t_reflRaw       : register(t1);
Texture2D<float4>   t_giHist        : register(t2);
Texture2D<float4>   t_reflHist      : register(t3);
Texture2D<float4>   t_ndHalfDen     : register(t4);
Texture2D<float4>   t_motionDen     : register(t5);
Texture2D<float4>   t_prevNdHalfDen : register(t6);
Texture2D<float4>   t_matHalfDen    : register(t7);
Texture2D<float4>   t_visRaw        : register(t8);
Texture2D<float4>   t_visHist       : register(t9);
RWTexture2D<float4> u_giDen         : register(u0);
RWTexture2D<float4> u_reflDen       : register(u1);
RWTexture2D<float4> u_visDen        : register(u2);

[numthreads(8, 8, 1)]
void CS_RtxDenoise(uint3 tid : SV_DispatchThreadID)
{
    uint hw = (uint)g_screenParams.x;
    uint hh = (uint)g_screenParams.y;
    if (tid.x >= hw || tid.y >= hh) return;

    float4 ndC = t_ndHalfDen.Load(int3(tid.xy, 0));
    if (ndC.w >= kSkyZ || ndC.w <= 0.05)
    {
        u_giDen[tid.xy] = float4(0.0, 0.0, 0.0, 1.0);
        u_reflDen[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        u_visDen[tid.xy] = float4(1.0, 1.0, 1.0, 0.0);
        return;
    }

    float3 nC = ndC.xyz * rsqrt(max(dot(ndC.xyz, ndC.xyz), 1e-8));
    float4 matC = t_matHalfDen.Load(int3(tid.xy, 0));
    float rough = clamp(matC.g, 0.03, 0.98);
    bool isCarPx = (matC.a > 0.5);
    uint denFlags = (uint)round(g_mipParams.w);
    bool skipLowRefl = (g_proj2AndRefl.w > 0.5);
    float4 rawGi = t_giRaw.Load(int3(tid.xy, 0));
    float4 rawRf = skipLowRefl ? float4(0.0, 0.0, 0.0, 0.0) : t_reflRaw.Load(int3(tid.xy, 0));
    float4 rawVis = t_visRaw.Load(int3(tid.xy, 0));

    float3 rawGiR = toReinhard(rawGi.rgb);
    float3 rawRfR = skipLowRefl ? 0.0 : toReinhard(rawRf.rgb);

    // Step A: 3x3 depth/normal-weighted moments in Reinhard space + 8-neighbor exclude-center firefly killer
    //         + 13-tap (3x3 + cardinal +/-2) bilateral moments for decoupled visibility (headVis, sunVis, aoVis, isDynCarHit)
    float3 giM1 = 0.0, giM2 = 0.0;
    float  giVisSum = 0.0, giVisM2 = 0.0;
    float3 rfM1 = 0.0, rfM2 = 0.0;
    float  rfASum = 0.0;
    float  wSum = 0.0;
    float3 visM1 = 0.0, visM2 = 0.0;
    float  visWSum = 0.0;
    float  nbMaxDyn = rawVis.a;
    float3 nbGiSum = 0.0, nbRfSum = 0.0;
    float  nbGiMaxLum = 0.0, nbRfMaxLum = 0.0;
    float  nbWSum = 0.0;
    int2 maxCoord = int2((int)hw - 1, (int)hh - 1);

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            int2 sp = clamp(int2(tid.xy) + int2(dx, dy), int2(0, 0), maxCoord);
            float4 ndS = t_ndHalfDen.Load(int3(sp, 0));
            if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
            float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
            float dz = abs(ndS.w - ndC.w) / max(ndC.w * 0.10, 0.25);
            float dn = saturate(dot(nS, nC));
            float w = exp(-dz * dz * 3.0) * pow(dn, 6.0);
            if (dx == 0 && dy == 0) w = max(w, 0.35);
            if (w <= 1e-4) continue;

            float4 g = t_giRaw.Load(int3(sp, 0));
            float4 v = t_visRaw.Load(int3(sp, 0));
            float3 gR = toReinhard(g.rgb);
            giM1 += gR * w;
            giM2 += (gR * gR) * w;
            giVisSum += g.a * w;
            giVisM2 += (g.a * g.a) * w;
            if (!skipLowRefl)
            {
                float4 r = t_reflRaw.Load(int3(sp, 0));
                float3 rR = toReinhard(r.rgb);
                rfM1 += rR * w;
                rfM2 += (rR * rR) * w;
                rfASum += r.a * w;
                if (dx != 0 || dy != 0)
                {
                    nbRfSum += rR * w;
                    nbRfMaxLum = max(nbRfMaxLum, luma3(rR));
                }
            }
            wSum += w;
            visM1 += v.rgb * w;
            visM2 += (v.rgb * v.rgb) * w;
            visWSum += w;
            nbMaxDyn = max(nbMaxDyn, v.a);
            if (dx != 0 || dy != 0)
            {
                nbGiSum += gR * w;
                nbGiMaxLum = max(nbGiMaxLum, luma3(gR));
                nbWSum += w;
            }
        }
    }

    static const int2 kCard2[4] = { int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2) };
    [unroll] for (int ci = 0; ci < 4; ++ci)
    {
        int2 sp = clamp(int2(tid.xy) + kCard2[ci], int2(0, 0), maxCoord);
        float4 ndS = t_ndHalfDen.Load(int3(sp, 0));
        if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
        float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
        float dz = abs(ndS.w - ndC.w) / max(ndC.w * 0.10, 0.25);
        float dn = saturate(dot(nS, nC));
        float w = exp(-dz * dz * 3.0) * pow(dn, 6.0) * 0.65;
        if (w <= 1e-4) continue;
        float4 v = t_visRaw.Load(int3(sp, 0));
        visM1 += v.rgb * w;
        visM2 += (v.rgb * v.rgb) * w;
        visWSum += w;
        nbMaxDyn = max(nbMaxDyn, v.a);
    }

    float invW = 1.0 / max(wSum, 1e-4);
    float3 giMeanR = giM1 * invW;
    float3 giVarR  = max(giM2 * invW - giMeanR * giMeanR, 0.0);
    float3 giStdR  = sqrt(giVarR);
    float  giVisMean = giVisSum * invW;
    float  giVisVar  = max(giVisM2 * invW - giVisMean * giVisMean, 0.0);
    float  giVisStd  = sqrt(giVisVar);

    float invVisW = 1.0 / max(visWSum, 1e-4);
    float3 visMean = visM1 * invVisW;
    float3 visVar  = max(visM2 * invVisW - visMean * visMean, 0.0);
    float3 visStd  = sqrt(visVar);

    float3 rfMeanR = rfM1 * invW;
    float3 rfVarR  = max(rfM2 * invW - rfMeanR * rfMeanR, 0.0);
    float3 rfStdR  = sqrt(rfVarR);
    float  rfAMean = rfASum * invW;

    float3 nbGiMean = (nbWSum > 1e-4) ? (nbGiSum / nbWSum) : rawGiR;
    float3 nbRfMean = (nbWSum > 1e-4) ? (nbRfSum / nbWSum) : rawRfR;

    // Exclude-center firefly killer in Reinhard space (eliminates 1-pixel Dirac spikes cleanly)
    float3 curGiR = rawGiR;
    float rawGiLumR = luma3(rawGiR);
    float giHiR = max(nbGiMaxLum * 1.35, luma3(nbGiMean) * 1.85) + 0.03;
    if (nbWSum > 1e-4 && rawGiLumR > giHiR)
    {
        float giCapR = max(nbGiMaxLum * 1.15, luma3(nbGiMean) * 1.45) + 0.02;
        curGiR *= (giCapR / max(rawGiLumR, 1e-4));
    }

    float3 curRfR = rawRfR;
    if (nbWSum > 1e-4 && rough >= 0.06)
    {
        float rawRfLumR = luma3(rawRfR);
        float rfThresh = lerp(2.2, 1.30, smoothstep(0.06, 0.35, rough));
        float rfHiR = max(nbRfMaxLum * rfThresh, luma3(nbRfMean) * (rfThresh + 0.45)) + 0.04;
        if (rawRfLumR > rfHiR)
        {
            float rfCapR = max(nbRfMaxLum * 1.15, luma3(nbRfMean) * 1.40) + 0.03;
            curRfR *= (rfCapR / max(rawRfLumR, 1e-4));
        }
    }

    float curGiA = lerp(rawGi.a, giVisMean, 0.25);
    float curRfA = (rough < 0.12) ? rawRf.a : lerp(rawRf.a, rfAMean, 0.25);
    float3 curVisRgb = lerp(rawVis.rgb, visMean, 0.15);

    // Step B: Pure per-eye geometric disocclusion + Reinhard-space variance clipping + NRD visibility anti-trail
    float4 outGi = float4(fromReinhard(curGiR), curGiA);
    float4 outRf = float4(fromReinhard(curRfR), curRfA);
    float4 outVis = float4(saturate(curVisRgb), saturate(max(rawVis.a, nbMaxDyn * 0.65)));
    if (g_prevGridOrigin.w > 0.5)
    {
        float2 uv = (float2(tid.xy) + 0.5) * g_screenParams.zw;
        float3 wPos = worldFromUVZ(uv, ndC.w);
        float4 w4 = float4(wPos, 1.0);
        float3 prevV = float3(dot(w4, g_prevW2C0), dot(w4, g_prevW2C1), dot(w4, g_prevW2C2));
        float2 mv = ((denFlags & 4u) != 0u) ? t_motionDen.SampleLevel(s_pointClamp, uv, 0).xy : float2(0.0, 0.0);
        bool useCarMv = isCarPx && ((denFlags & 4u) != 0u) && isfinite(mv.x + mv.y) && dot(mv, mv) < 0.25;
        if (useCarMv || prevV.z > 0.05)
        {
            float2 prevUV = useCarMv
                ? (uv - mv)
                : ndcToUV(float2(prevV.x * g_prevProj.x / prevV.z + g_prevProj.z,
                                 prevV.y * g_prevProj.y / prevV.z + g_prevProj.w));
            float expectedZ = useCarMv ? ndC.w : prevV.z;

            if (all(prevUV >= 0.002) && all(prevUV <= 0.998))
            {
                float4 prevNd = t_prevNdHalfDen.SampleLevel(s_pointClamp, prevUV, 0);
                float3 nPrev = prevNd.xyz * rsqrt(max(dot(prevNd.xyz, prevNd.xyz), 1e-8));
                float zErr = abs(prevNd.w - expectedZ) / max(expectedZ, 0.25);
                float nDot = dot(nPrev, nC);

                bool reprojOk = useCarMv ? (zErr <= 0.08 && nDot >= 0.90)
                                         : (isCarPx ? (zErr <= 0.04 && nDot >= 0.92) : (zErr <= 0.09 && nDot >= 0.80));
                if (prevNd.w > 0.05 && prevNd.w < kSkyZ && reprojOk)
                {
                    float4 histGi = t_giHist.SampleLevel(s_linearClamp, prevUV, 0);
                    float4 histVis = t_visHist.SampleLevel(s_linearClamp, prevUV, 0);
                    float3 histGiR = toReinhard(histGi.rgb);

                    float3 gBox = giStdR * 2.0 + 0.04;
                    float  vBox = giVisStd * 1.8 + 0.08;
                    float3 visBox = visStd * 1.45 + 0.04;
                    histGiR  = clamp(histGiR, max(giMeanR - gBox, 0.0), giMeanR + gBox);
                    histGi.a = clamp(histGi.a, saturate(giVisMean - vBox), saturate(giVisMean + vBox));
                    float3 histVisC = clamp(histVis.rgb, saturate(visMean - visBox), saturate(visMean + visBox));

                    float meanDeltaGi = length(giMeanR - histGiR) / max(luma3(giMeanR) + luma3(histGiR) + 0.08, 0.08);
                    float alphaGi = lerp(0.08, 0.36, smoothstep(0.45, 0.90, meanDeltaGi));
                    float rfBase  = (rough < 0.10) ? 0.16 : 0.09;
                    float alphaRf = rfBase;

                    // NRD low-variance discrepancy reset for crisp moving shadows (gated to dynamic car/pixels so foliage never strobes)
                    float carMove = saturate(g_worldFlags.w);
                    float dynTag = saturate(max(rawVis.a, max(histVis.a, nbMaxDyn * 0.80)));
                    float3 visDisc = max(abs(visMean - histVis.rgb) - visStd * 1.15, 0.0);
                    float maxVisDisc = max(visDisc.g, visDisc.b);
                    float alphaVis = (dynTag > 0.15 || isCarPx)
                        ? lerp(0.16, 0.88, smoothstep(0.06, 0.28, maxVisDisc))
                        : lerp(0.12, 0.30, smoothstep(0.12, 0.45, maxVisDisc));
                    if (dynTag > 0.15)
                    {
                        alphaVis = max(alphaVis, lerp(0.18, 0.78, carMove));
                    }
                    if (g_carInfo.w > 0.5 && carMove > 0.01)
                    {
                        float carDist = length(wPos - g_carInfo.xyz);
                        float carNear = (1.0 - smoothstep(3.0, 6.2, carDist)) * carMove;
                        alphaGi = max(alphaGi, lerp(0.08, 0.42, carNear));
                        alphaRf = max(alphaRf, lerp(rfBase, 0.36, carNear));
                        alphaVis = max(alphaVis, lerp(0.16, 0.68, carNear));
                    }
                    if (isCarPx)
                    {
                        alphaGi = max(alphaGi, lerp(0.14, 0.45, carMove));
                        alphaRf = max(alphaRf, lerp(0.14, 0.38, carMove));
                        alphaVis = max(alphaVis, lerp(0.24, 0.82, carMove));
                    }

                    outGi = float4(fromReinhard(lerp(histGiR, curGiR, alphaGi)), lerp(histGi.a, curGiA, alphaGi));
                    if (!skipLowRefl)
                    {
                        float4 histRf = t_reflHist.SampleLevel(s_linearClamp, prevUV, 0);
                        float3 histRfR = toReinhard(histRf.rgb);
                        float3 rBox = rfStdR * 1.9 + ((rough < 0.12) ? 0.08 : 0.04);
                        histRfR = clamp(histRfR, max(rfMeanR - rBox, 0.0), rfMeanR + rBox);
                        float meanDeltaRf = length(rfMeanR - histRfR) / max(luma3(rfMeanR) + luma3(histRfR) + 0.08, 0.08);
                        alphaRf = max(alphaRf, lerp(rfBase, 0.38, smoothstep(0.45, 0.90, meanDeltaRf)));
                        outRf = float4(fromReinhard(lerp(histRfR, curRfR, alphaRf)), lerp(histRf.a, curRfA, alphaRf));
                    }
                    outVis = float4(saturate(lerp(histVisC, curVisRgb, alphaVis)),
                                    saturate(max(rawVis.a, histVis.a * (carMove > 0.02 ? 0.45 : 0.20))));
                }
            }
        }
    }

    u_giDen[tid.xy] = clamp(outGi, 0.0, 14.0);
    u_reflDen[tid.xy] = clamp(outRf, 0.0, 14.0);
    u_visDen[tid.xy] = saturate(outVis);
}

// =================================================================================
// 6. CS_RtxAtrous: SVGF Stage 2 — edge-preserving 3-pass À-Trous wavelet filter
// =================================================================================
Texture2D<float4>   t_giIn      : register(t0);
Texture2D<float4>   t_reflIn    : register(t1);
Texture2D<float4>   t_ndHalfAt  : register(t2);
Texture2D<float4>   t_matHalfAt : register(t3);
Texture2D<float4>   t_visIn     : register(t4);
RWTexture2D<float4> u_giOutAt   : register(u0);
RWTexture2D<float4> u_reflOutAt : register(u1);
RWTexture2D<float4> u_visOutAt  : register(u2);

[numthreads(8, 8, 1)]
void CS_RtxAtrous(uint3 tid : SV_DispatchThreadID)
{
    uint hw = (uint)g_screenParams.x;
    uint hh = (uint)g_screenParams.y;
    if (tid.x >= hw || tid.y >= hh) return;

    float4 ndC = t_ndHalfAt.Load(int3(tid.xy, 0));
    float4 cGi = t_giIn.Load(int3(tid.xy, 0));
    float4 cRf = t_reflIn.Load(int3(tid.xy, 0));
    float4 cVis = t_visIn.Load(int3(tid.xy, 0));
    if (ndC.w >= kSkyZ || ndC.w <= 0.05)
    {
        u_giOutAt[tid.xy] = float4(0.0, 0.0, 0.0, 1.0);
        u_reflOutAt[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        u_visOutAt[tid.xy] = float4(1.0, 1.0, 1.0, 0.0);
        return;
    }

    int stepSize = max((int)round(g_mipParams.x), 1);
    bool skipLowRefl = (g_proj2AndRefl.w > 0.5);
    float rough = clamp(t_matHalfAt.Load(int3(tid.xy, 0)).g, 0.03, 0.98);
    float smoothness = 1.0 - rough;
    float nExpRf = lerp(4.0, 22.0, smoothness * smoothness);
    float3 nC = ndC.xyz * rsqrt(max(dot(ndC.xyz, ndC.xyz), 1e-8));
    float cRfLumR = skipLowRefl ? 0.0 : luma3(toReinhard(cRf.rgb));
    bool filterRefl = !skipLowRefl && ((rough >= 0.22) || (rough >= 0.08 && stepSize <= 2) || (stepSize == 1 && rough >= 0.08));

    float4 giSumR = 0.0;
    float  giWSum = 0.0;
    float4 rfSumR = 0.0;
    float  rfWSum = 0.0;
    float3 visSum = 0.0;
    float  visWSum = 0.0;
    float zScale = max(ndC.w * 0.045 * (float)stepSize + 0.08, 0.08);
    float zScaleVis = zScale * 0.55;
    int2 maxCoord = int2((int)hw - 1, (int)hh - 1);

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            float kw = ((dx == 0) ? 0.5 : 0.25) * ((dy == 0) ? 0.5 : 0.25);
            int2 sp = clamp(int2(tid.xy) + int2(dx, dy) * stepSize, int2(0, 0), maxCoord);
            float4 ndS = t_ndHalfAt.Load(int3(sp, 0));
            if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
            float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
            float zAbs = abs(ndS.w - ndC.w);
            float wZ = exp(-zAbs / zScale);
            float dn = saturate(dot(nS, nC));
            float wGi = kw * wZ * pow(dn, 4.0);
            if (wGi > 1e-5)
            {
                float4 gS = t_giIn.Load(int3(sp, 0));
                giSumR += float4(toReinhard(gS.rgb), gS.a) * wGi;
                giWSum += wGi;
            }

            float wVis = kw * exp(-zAbs / zScaleVis) * pow(dn, 12.0);
            if (wVis > 1e-5)
            {
                visSum += t_visIn.Load(int3(sp, 0)).rgb * wVis;
                visWSum += wVis;
            }

            if (filterRefl)
            {
                float wRf = kw * wZ * pow(dn, nExpRf);
                if (wRf > 1e-5)
                {
                    float4 rS = t_reflIn.Load(int3(sp, 0));
                    float3 rSR = toReinhard(rS.rgb);
                    if (rough < 0.06)
                    {
                        wRf *= exp(-abs(luma3(rSR) - cRfLumR) / 0.14);
                    }
                    else if (rough < 0.22)
                    {
                        wRf *= exp(-abs(luma3(rSR) - cRfLumR) / 0.45);
                    }
                    rfSumR += float4(rSR, rS.a) * wRf;
                    rfWSum += wRf;
                }
            }
        }
    }

    if (giWSum > 1e-5)
    {
        float4 avgGiR = giSumR / giWSum;
        u_giOutAt[tid.xy] = float4(fromReinhard(avgGiR.rgb), avgGiR.a);
    }
    else
    {
        u_giOutAt[tid.xy] = cGi;
    }

    if (skipLowRefl)
    {
        u_reflOutAt[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
    }
    else if (filterRefl && rfWSum > 1e-5)
    {
        float4 avgRfR = rfSumR / rfWSum;
        u_reflOutAt[tid.xy] = float4(fromReinhard(avgRfR.rgb), avgRfR.a);
    }
    else
    {
        u_reflOutAt[tid.xy] = cRf;
    }

    float3 outVisRgb = (visWSum > 1e-5) ? (visSum / visWSum) : cVis.rgb;
    if (stepSize > 2) outVisRgb.g = lerp(cVis.g, outVisRgb.g, 0.22);
    u_visOutAt[tid.xy] = float4(saturate(outVisRgb), cVis.a);
}

// =================================================================================
// 6b. High-Res Reflection Pipeline (Medium 1280p / High up to 1920p native)
//     CS_RtxPrepRefl -> (CS_DxrTraceRefl | CS_VoxelTraceRefl) -> CS_RtxDenoiseRefl -> CS_RtxAtrousRefl
// =================================================================================
Texture2D<float4>   t_albedoRefl     : register(t3);
Texture2D<float>    t_depthFullRefl  : register(t4);
Texture2D<float4>   t_normalFullRefl : register(t5);
Texture2D<float4>   t_waterFogRefl   : register(t6);
RWTexture2D<float4> u_ndReflOut      : register(u0);
RWTexture2D<float4> u_matReflOut     : register(u1);
RWTexture2D<float4> u_colReflOut     : register(u2);

[numthreads(8, 8, 1)]
void CS_RtxPrepRefl(uint3 tid : SV_DispatchThreadID)
{
    uint rw = (uint)g_reflScreen.x;
    uint rh = (uint)g_reflScreen.y;
    if (tid.x >= rw || tid.y >= rh) return;

    float2 uv = (float2(tid.xy) + 0.5) * g_reflScreen.zw;
    uint hasBits = (uint)round(g_proj2AndRefl.z);
    float4 nd = sampleFullND(t_depthFullRefl, t_normalFullRefl, t_ndHalfDown, uv, hasBits);
    u_ndReflOut[tid.xy] = nd;

    float3 col = sanitizeHdrTap(t_hdrFull.SampleLevel(s_linearClamp, uv, 0).rgb);
    u_colReflOut[tid.xy] = float4(col, 1.0);

    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        u_matReflOut[tid.xy] = float4(0.0, 1.0, 0.0, 0.0);
        return;
    }

    float3 wPos = worldFromUVZ(uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 viewDir = normalize(wPos - camWorld());
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
    uint flags = (uint)round(g_mipParams.w);
    bool hasSpec = ((flags & 2u) != 0u);
    bool hasAlbedo = ((flags & 1u) != 0u);
    float4 sp = hasSpec ? t_specFull.SampleLevel(s_pointClamp, uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
    float3 albedo = float3(0.45, 0.45, 0.45);
    if (hasAlbedo)
    {
        float3 a = t_albedoRefl.SampleLevel(s_pointClamp, uv, 0).rgb;
        albedo = a * a;
    }
    float envRefl, rough, specInt, isCar;
    decodeGameMaterial(sp, hasSpec, albedo, hasAlbedo, wPos, wNrm, envRefl, rough, specInt, isCar);
    if ((flags & 64u) != 0u && isCar < 0.5)
    {
        float4 wFog = t_waterFogRefl.SampleLevel(s_pointClamp, uv, 0);
        if (all(isfinite(wFog)) && wFog.a > 0.015)
        {
            float wMask = smoothstep(0.015, 0.07, wFog.a);
            float3 waterNrmW = computeWaterRippleNormal(wPos, g_mipParams.z);
            float3 blendedN = normalize(lerp(wNrm, waterNrmW, wMask));
            u_ndReflOut[tid.xy] = float4(viewNormalFromWorld(blendedN, g_viewToW0.xyz, g_viewToW1.xyz, g_viewToW2.xyz), nd.w);
            envRefl = max(envRefl, 0.85 * wMask);
            rough = min(rough, lerp(rough, 0.055, wMask));
        }
    }
    u_matReflOut[tid.xy] = float4(envRefl, rough, specInt, isCar);
}

Texture2D<float4>   t_ndReflV   : register(t0);
Texture2D<float4>   t_colReflV  : register(t4);
Texture2D<float4>   t_matReflV  : register(t5);
RWTexture2D<float4> u_reflHiOut : register(u0);

[numthreads(8, 8, 1)]
void CS_VoxelTraceRefl(uint3 tid : SV_DispatchThreadID)
{
    uint rw = (uint)g_reflScreen.x;
    uint rh = (uint)g_reflScreen.y;
    if (tid.x >= rw || tid.y >= rh) return;

    float4 nd = t_ndReflV.Load(int3(tid.xy, 0));
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        u_reflHiOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 mat = t_matReflV.Load(int3(tid.xy, 0));
    float envRefl = mat.r;
    float roughness = clamp(mat.g, 0.03, 0.98);
    float isCarPx = mat.a;
    bool skipRefl = (g_rtxParams.y <= 0.01) ||
                    (isCarPx < 0.5 && envRefl < 0.035 && roughness > 0.50) ||
                    (envRefl < 0.025 && roughness > 0.58);
    if (skipRefl)
    {
        u_reflHiOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 uv = (float2(tid.xy) + 0.5) * g_reflScreen.zw;
    float3 wPos = worldFromUVZ(uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 viewDir = normalize(wPos - camWorld());
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
    float3 rDir = normalize(reflect(viewDir, wNrm));

    float3 reflRad = 0.0;
    float reflConf = 0.0;
    float voxelSize = g_gridOriginSize.w;
    float maxRange = max(g_rtxParams.w, 16.0);
    float3 rayOrigin = wPos + wNrm * (voxelSize * 1.15);

    // Quick 10-step screen-space march for crisp textured on-screen reflections on smooth paint/puddles
    bool ssrHit = false;
    if (roughness < 0.30 && g_rtxParams.y > 0.01)
    {
        float3 pW = wPos + wNrm * clamp(nd.w * 0.015, 0.04, 0.35);
        float stepLen = clamp(nd.w * 0.09, 0.45, 2.2);
        int2 maxReflPx = int2((int)rw - 1, (int)rh - 1);
        [loop] for (int st = 0; st < 10; ++st)
        {
            pW += rDir * stepLen;
            stepLen *= 1.32;
            float3 pv = worldToViewDir(pW - camWorld());
            if (pv.z <= 0.15) break;
            float2 puv = ndcToUV(float2(pv.x * g_proj.x / pv.z + g_proj.z,
                                        pv.y * g_proj.y / pv.z + g_proj.w));
            if (any(puv < 0.005) || any(puv > 0.995)) break;
            int2 spx = clamp(int2(puv * float2(rw, rh)), int2(0, 0), maxReflPx);
            float gz = t_ndReflV.Load(int3(spx, 0)).w;
            if (gz > 0.05 && gz < kSkyZ && pv.z > gz && (pv.z - gz) < max(0.85, stepLen * 0.95))
            {
                float2 edge = smoothstep(0.0, 0.08, puv) * smoothstep(0.0, 0.08, 1.0 - puv);
                float fade = edge.x * edge.y * smoothstep(0.30, 0.10, roughness);
                float3 sCol = min(t_colReflV.SampleLevel(s_linearClamp, puv, 0).rgb, 12.0);
                float3 envCol = evalEnvVoxel(rDir);
                float4 rh = traceCone(rayOrigin, rDir, lerp(0.04, 0.28, roughness * roughness), maxRange, 1.0);
                float3 voxCol = rh.rgb * 1.15 + (1.0 - rh.a) * envCol;
                reflRad = lerp(voxCol, sCol, fade);
                reflConf = 0.95;
                ssrHit = true;
                break;
            }
        }
    }

    if (!ssrHit && g_rtxParams.y > 0.01)
    {
        float spread = (roughness < 0.14) ? 0.04 : lerp(0.05, 0.35, roughness * roughness);
        float4 rh = traceCone(rayOrigin, rDir, spread, maxRange, 1.0);
        float3 envCol = evalEnvVoxel(rDir);
        float skyBlend = (isCarPx > 0.5) ? 0.45 : 0.0;
        float3 voxCol = rh.rgb * 1.15 + (1.0 - rh.a) * envCol;
        reflRad = lerp(voxCol, envCol, skyBlend * rh.a);
        reflConf = saturate(0.75 + rh.a * 0.25);
    }

    // High-res RT-shadowed local-light GGX specular (deterministic car lights + 1 world light)
    int lightCount = min((int)round(g_worldFlags.y), 16);
    float3 localSpecAcc = 0.0;
    if (g_rtxStyle.z > 0.01 && lightCount > 0)
    {
        float3 selDir = 0.0;
        int selIdx = -1;
        float selDist = 0.0, selR2 = 0.0, selReach = 0.0, selCone = 0.0, bestW = 0.0;
        [loop] for (int li = 0; li < lightCount; ++li)
        {
            WorldLight L = t_worldLights[li];
            bool isCarLight = (L.posAndRadius.w < 0.0);
            if (isCarLight && isCarPx > 0.5) continue;
            float lightRad = abs(L.posAndRadius.w);
            float3 toL = L.posAndRadius.xyz - wPos;
            float dist2 = dot(toL, toL);
            float range = max(L.colorAndRange.w, 1.0);
            if (dist2 > range * range) continue;
            float dist = sqrt(max(dist2, 1e-6));
            if (dist < max(lightRad * 0.35, 0.25)) continue;
            float3 lDir = toL / dist;
            float cone = 1.0;
            if (L.dirAndCosCone.w > -1.5)
            {
                cone = smoothstep(L.dirAndCosCone.w, min(L.dirAndCosCone.w + 0.14, 0.995), dot(-lDir, L.dirAndCosCone.xyz));
                if (cone <= 0.002) continue;
            }
            float rr = dist / range;
            float reach = saturate(1.0 - rr * rr);
            reach *= reach;
            float r2 = lightRad * lightRad;
            if (isCarLight)
            {
                float att = cone * reach / (dist2 + r2 + 0.35);
                float3 spL = evalLocalLightSpec(wNrm, viewDir, lDir, roughness, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                localSpecAcc += L.colorAndRange.rgb * att * spL * 1.15;
                continue;
            }
            float w = luma3(L.colorAndRange.rgb) * cone * reach * saturate(dot(wNrm, lDir)) / (dist2 + r2 + 0.35);
            if (w > bestW)
            {
                bestW = w;
                selIdx = li;
                selDir = lDir;
                selDist = dist;
                selR2 = r2;
                selReach = reach;
                selCone = cone;
            }
        }
        if (selIdx >= 0 && bestW > 1e-4)
        {
            WorldLight L = t_worldLights[selIdx];
            float lightRad = abs(L.posAndRadius.w);
            float4 shL = traceCone(rayOrigin, selDir, 0.08, max(selDist - lightRad * 0.8 - 0.6, 0.0), 1.0);
            float visL = saturate(1.0 - shL.a);
            if (visL > 0.02)
            {
                float3 spW = evalLocalLightSpec(wNrm, viewDir, selDir, roughness, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                float3 specC = L.colorAndRange.rgb * selCone * selReach * (visL / (selDist * selDist + selR2 + 0.35)) * spW * 1.35;
                float sLum = luma3(specC);
                localSpecAcc += specC * ((sLum / (1.0 + sLum * 0.45)) / max(sLum, 1e-4));
            }
        }
        if (luma3(localSpecAcc) > 1e-4)
        {
            float3 lsAdd = min(localSpecAcc * g_rtxStyle.z, 8.0);
            reflRad += lsAdd;
            reflConf = max(reflConf, saturate(luma3(lsAdd) * 2.5));
        }
    }

    u_reflHiOut[tid.xy] = float4(clamp(reflRad, 0.0, 14.0), reflConf);
}

Texture2D<float4>   t_reflHiRaw   : register(t0);
Texture2D<float4>   t_reflHiHist  : register(t1);
Texture2D<float4>   t_ndReflDen   : register(t2);
Texture2D<float4>   t_motionRefl  : register(t3);
Texture2D<float4>   t_prevNdRefl  : register(t4);
Texture2D<float4>   t_matReflDen  : register(t5);
RWTexture2D<float4> u_reflHiDen   : register(u0);

[numthreads(8, 8, 1)]
void CS_RtxDenoiseRefl(uint3 tid : SV_DispatchThreadID)
{
    uint rw = (uint)g_reflScreen.x;
    uint rh = (uint)g_reflScreen.y;
    if (tid.x >= rw || tid.y >= rh) return;

    float4 ndC = t_ndReflDen.Load(int3(tid.xy, 0));
    if (ndC.w >= kSkyZ || ndC.w <= 0.05)
    {
        u_reflHiDen[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float3 nC = ndC.xyz * rsqrt(max(dot(ndC.xyz, ndC.xyz), 1e-8));
    float4 matC = t_matReflDen.Load(int3(tid.xy, 0));
    float rough = clamp(matC.g, 0.03, 0.98);
    bool isCarPx = (matC.a > 0.5);
    if (!isCarPx && matC.r < 0.035 && rough > 0.52)
    {
        u_reflHiDen[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    uint denFlags = (uint)round(g_mipParams.w);
    float4 rawRf = t_reflHiRaw.Load(int3(tid.xy, 0));

    float2 uv = (float2(tid.xy) + 0.5) * g_reflScreen.zw;
    float carMove = saturate(g_worldFlags.w);
    bool sharpMirror = (rough < 0.14);

    if (sharpMirror)
    {
        // Zero 3x3 spatial smear on sharp cars/glass/puddles — only 1-px outlier firefly guard + crisp temporal blend
        float4 outRf = rawRf;
        int2 maxSharp = int2(max((int)rw - 1, 0), max((int)rh - 1, 0));
        static const int2 kCard1[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        float nbMaxLum = 0.0;
        float nbLumSum = 0.0;
        float nbCnt = 0.0;
        [unroll] for (int ci = 0; ci < 4; ++ci)
        {
            int2 sp = clamp(int2(tid.xy) + kCard1[ci], int2(0, 0), maxSharp);
            float4 ndS = t_ndReflDen.Load(int3(sp, 0));
            if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
            float zErrS = abs(ndS.w - ndC.w) / max(ndC.w, 0.25);
            float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
            if (zErrS < 0.08 && dot(nS, nC) > 0.90)
            {
                float lumR = luma3(toReinhard(t_reflHiRaw.Load(int3(sp, 0)).rgb));
                nbMaxLum = max(nbMaxLum, lumR);
                nbLumSum += lumR;
                nbCnt += 1.0;
            }
        }
        if (nbCnt > 0.5)
        {
            float nbMeanLum = nbLumSum / nbCnt;
            float3 rawR = toReinhard(outRf.rgb);
            float cLumR = luma3(rawR);
            float hiThresh = max(nbMaxLum * 2.4, nbMeanLum * 2.8) + 0.10;
            if (cLumR > hiThresh)
            {
                float capLum = max(nbMaxLum * 1.4, nbMeanLum * 1.8) + 0.06;
                outRf.rgb = fromReinhard(rawR * (capLum / max(cLumR, 1e-4)));
            }
        }
        if (g_prevGridOrigin.w > 0.5)
        {
            float3 wPos = worldFromUVZ(uv, ndC.w);
            float4 w4 = float4(wPos, 1.0);
            float3 prevV = float3(dot(w4, g_prevW2C0), dot(w4, g_prevW2C1), dot(w4, g_prevW2C2));
            float2 mv = ((denFlags & 4u) != 0u) ? t_motionRefl.SampleLevel(s_pointClamp, uv, 0).xy : float2(0.0, 0.0);
            bool useCarMv = isCarPx && ((denFlags & 4u) != 0u) && isfinite(mv.x + mv.y) && dot(mv, mv) < 0.25;
            if (useCarMv || prevV.z > 0.05)
            {
                float2 prevUV = useCarMv
                    ? (uv - mv)
                    : ndcToUV(float2(prevV.x * g_prevProj.x / prevV.z + g_prevProj.z,
                                     prevV.y * g_prevProj.y / prevV.z + g_prevProj.w));
                float expectedZ = useCarMv ? ndC.w : prevV.z;
                if (all(prevUV >= 0.002) && all(prevUV <= 0.998))
                {
                    float4 prevNd = t_prevNdRefl.SampleLevel(s_pointClamp, prevUV, 0);
                    float3 nPrev = prevNd.xyz * rsqrt(max(dot(prevNd.xyz, prevNd.xyz), 1e-8));
                    float zErr = abs(prevNd.w - expectedZ) / max(expectedZ, 0.25);
                    if (prevNd.w > 0.05 && prevNd.w < kSkyZ && zErr <= 0.05 && dot(nPrev, nC) >= 0.94)
                    {
                        float4 histRf = t_reflHiHist.SampleLevel(s_linearClamp, prevUV, 0);
                        float alpha = isCarPx ? lerp(0.45, 0.85, carMove) : 0.35;
                        outRf = lerp(histRf, outRf, alpha);
                    }
                }
            }
        }
        u_reflHiDen[tid.xy] = clamp(outRf, 0.0, 14.0);
        return;
    }

    // Rougher surfaces: 3x3 statistical firefly clamp + Reinhard variance-clipped temporal accumulation
    float3 rawRfR = toReinhard(rawRf.rgb);
    float3 rfM1 = 0.0, rfM2 = 0.0, nbRfSum = 0.0;
    float rfASum = 0.0, wSum = 0.0, nbRfMaxLum = 0.0, nbWSum = 0.0;
    int2 maxCoord = int2((int)rw - 1, (int)rh - 1);
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            int2 sp = clamp(int2(tid.xy) + int2(dx, dy), int2(0, 0), maxCoord);
            float4 ndS = t_ndReflDen.Load(int3(sp, 0));
            if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
            float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
            float dz = abs(ndS.w - ndC.w) / max(ndC.w * 0.10, 0.25);
            float w = exp(-dz * dz * 3.0) * pow(saturate(dot(nS, nC)), 8.0);
            if (dx == 0 && dy == 0) w = max(w, 0.35);
            if (w <= 1e-4) continue;
            float4 r = t_reflHiRaw.Load(int3(sp, 0));
            float3 rR = toReinhard(r.rgb);
            rfM1 += rR * w;
            rfM2 += (rR * rR) * w;
            rfASum += r.a * w;
            wSum += w;
            if (dx != 0 || dy != 0)
            {
                nbRfSum += rR * w;
                nbRfMaxLum = max(nbRfMaxLum, luma3(rR));
                nbWSum += w;
            }
        }
    }

    float invW = 1.0 / max(wSum, 1e-4);
    float3 rfMeanR = rfM1 * invW;
    float3 rfStdR = sqrt(max(rfM2 * invW - rfMeanR * rfMeanR, 0.0));
    float curRfA = lerp(rawRf.a, rfASum * invW, 0.25);
    float3 curRfR = rawRfR;
    if (nbWSum > 1e-4)
    {
        float3 nbRfMean = nbRfSum / nbWSum;
        float rawLumR = luma3(rawRfR);
        float thresh = lerp(2.0, 1.35, smoothstep(0.14, 0.40, rough));
        float hiR = max(nbRfMaxLum * thresh, luma3(nbRfMean) * (thresh + 0.40)) + 0.04;
        if (rawLumR > hiR)
        {
            float capR = max(nbRfMaxLum * 1.15, luma3(nbRfMean) * 1.40) + 0.03;
            curRfR *= (capR / max(rawLumR, 1e-4));
        }
    }

    float4 outRf = float4(fromReinhard(curRfR), curRfA);
    if (g_prevGridOrigin.w > 0.5)
    {
        float3 wPos = worldFromUVZ(uv, ndC.w);
        float4 w4 = float4(wPos, 1.0);
        float3 prevV = float3(dot(w4, g_prevW2C0), dot(w4, g_prevW2C1), dot(w4, g_prevW2C2));
        float2 mv = ((denFlags & 4u) != 0u) ? t_motionRefl.SampleLevel(s_pointClamp, uv, 0).xy : float2(0.0, 0.0);
        bool useCarMv = isCarPx && ((denFlags & 4u) != 0u) && isfinite(mv.x + mv.y) && dot(mv, mv) < 0.25;
        if (useCarMv || prevV.z > 0.05)
        {
            float2 prevUV = useCarMv
                ? (uv - mv)
                : ndcToUV(float2(prevV.x * g_prevProj.x / prevV.z + g_prevProj.z,
                                 prevV.y * g_prevProj.y / prevV.z + g_prevProj.w));
            float expectedZ = useCarMv ? ndC.w : prevV.z;
            if (all(prevUV >= 0.002) && all(prevUV <= 0.998))
            {
                float4 prevNd = t_prevNdRefl.SampleLevel(s_pointClamp, prevUV, 0);
                float3 nPrev = prevNd.xyz * rsqrt(max(dot(prevNd.xyz, prevNd.xyz), 1e-8));
                float zErr = abs(prevNd.w - expectedZ) / max(expectedZ, 0.25);
                if (prevNd.w > 0.05 && prevNd.w < kSkyZ && zErr <= 0.06 && dot(nPrev, nC) >= 0.88)
                {
                    float4 histRf = t_reflHiHist.SampleLevel(s_linearClamp, prevUV, 0);
                    float3 histRfR = toReinhard(histRf.rgb);
                    float3 rBox = rfStdR * 1.9 + 0.04;
                    histRfR = clamp(histRfR, max(rfMeanR - rBox, 0.0), rfMeanR + rBox);
                    float meanDelta = length(rfMeanR - histRfR) / max(luma3(rfMeanR) + luma3(histRfR) + 0.08, 0.08);
                    float alpha = lerp(0.10, 0.42, smoothstep(0.45, 0.90, meanDelta));
                    if (isCarPx) alpha = max(alpha, lerp(0.18, 0.50, carMove));
                    outRf = float4(fromReinhard(lerp(histRfR, curRfR, alpha)), lerp(histRf.a, curRfA, alpha));
                }
            }
        }
    }
    u_reflHiDen[tid.xy] = clamp(outRf, 0.0, 14.0);
}

Texture2D<float4>   t_reflHiIn   : register(t0);
Texture2D<float4>   t_ndReflAt   : register(t1);
Texture2D<float4>   t_matReflAt  : register(t2);
RWTexture2D<float4> u_reflHiAt   : register(u0);

[numthreads(8, 8, 1)]
void CS_RtxAtrousRefl(uint3 tid : SV_DispatchThreadID)
{
    uint rw = (uint)g_reflScreen.x;
    uint rh = (uint)g_reflScreen.y;
    if (tid.x >= rw || tid.y >= rh) return;

    float4 ndC = t_ndReflAt.Load(int3(tid.xy, 0));
    float4 cRf = t_reflHiIn.Load(int3(tid.xy, 0));
    if (ndC.w >= kSkyZ || ndC.w <= 0.05)
    {
        u_reflHiAt[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 matAt = t_matReflAt.Load(int3(tid.xy, 0));
    float rough = clamp(matAt.g, 0.03, 0.98);
    if (matAt.a <= 0.5 && matAt.r < 0.035 && rough > 0.52)
    {
        u_reflHiAt[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // Razor-sharp bypass on car paint, glass & calm puddles — ZERO spatial blur!
    if (rough < 0.14)
    {
        u_reflHiAt[tid.xy] = cRf;
        return;
    }

    int stepSize = max((int)round(g_mipParams.x), 1);
    float smoothness = 1.0 - rough;
    float nExpRf = lerp(4.0, 22.0, smoothness * smoothness);
    float3 nC = ndC.xyz * rsqrt(max(dot(ndC.xyz, ndC.xyz), 1e-8));
    float cRfLumR = luma3(toReinhard(cRf.rgb));
    float zScale = max(ndC.w * 0.045 * (float)stepSize + 0.08, 0.08);
    int2 maxCoord = int2((int)rw - 1, (int)rh - 1);

    float4 rfSumR = 0.0;
    float rfWSum = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            float kw = ((dx == 0) ? 0.5 : 0.25) * ((dy == 0) ? 0.5 : 0.25);
            int2 sp = clamp(int2(tid.xy) + int2(dx, dy) * stepSize, int2(0, 0), maxCoord);
            float4 ndS = t_ndReflAt.Load(int3(sp, 0));
            if (ndS.w >= kSkyZ || ndS.w <= 0.05) continue;
            float3 nS = ndS.xyz * rsqrt(max(dot(ndS.xyz, ndS.xyz), 1e-8));
            float wRf = kw * exp(-abs(ndS.w - ndC.w) / zScale) * pow(saturate(dot(nS, nC)), nExpRf);
            if (wRf > 1e-5)
            {
                float4 rS = t_reflHiIn.Load(int3(sp, 0));
                float3 rSR = toReinhard(rS.rgb);
                if (rough < 0.24) wRf *= exp(-abs(luma3(rSR) - cRfLumR) / 0.45);
                rfSumR += float4(rSR, rS.a) * wRf;
                rfWSum += wRf;
            }
        }
    }
    u_reflHiAt[tid.xy] = (rfWSum > 1e-5) ? float4(fromReinhard((rfSumR / rfWSum).rgb), (rfSumR / rfWSum).a) : cRf;
}

// =================================================================================
// 7. PS_RtxComposite: full-res pure-PBR composite with separate high-res refl & full-res depth/normal
// =================================================================================
Texture2D<float4> t_hdrComp        : register(t0);
Texture2D<float4> t_giComp         : register(t1);
Texture2D<float4> t_reflComp       : register(t2);
Texture2D<float4> t_ndHalfComp     : register(t3);
Texture2D<float4> t_albedoComp     : register(t4);
Texture2D<float4> t_specComp       : register(t5);
Texture2D<float4> t_ndRtxComp      : register(t6);
Texture2D<float4> t_visComp        : register(t7);
Texture2D<float4> t_lightMaskComp  : register(t8);
Texture2D<float>  t_depthFullComp  : register(t9);
Texture2D<float4> t_normalFullComp : register(t10);
Texture2D<float4> t_ndReflComp     : register(t11);
Texture2D<float4> t_waterFogComp   : register(t12);
Texture2D<float4> t_skyEnv360Comp  : register(t13);

float4 PS_RtxComposite(VSOut i) : SV_Target
{
    int debugView = (int)round(g_rtxExtra.x);
    float4 hdr = t_hdrComp.SampleLevel(s_pointClamp, i.uv, 0);
    if (debugView == 1 && abs(i.uv.x - 0.5) < g_fullScreen.z * 1.5)
    {
        return float4(0.15, 0.95, 1.0, 1.0);
    }

    uint fullBits = (uint)round(g_proj2AndRefl.z);
    float4 nd = sampleFullND(t_depthFullComp, t_normalFullComp, t_ndHalfComp, i.uv, fullBits);
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        if (debugView == 2 || debugView == 3) return float4(0.0, 0.0, 0.0, hdr.a);
        if (debugView == 4) return float4(1.0, 1.0, 1.0, hdr.a);
        if (debugView == 5) return float4(0.85, 0.05, 0.55, hdr.a);
        return hdr;
    }

    // Full-res thin cutout edge detector (foliage/fences) to prevent low-res depth mismatches & sparkles
    float thinAlphaMask = 0.0;
    {
        static const int2 kOff[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        float disc = 0.0;
        float2 stepUv = g_fullScreen.zw * 2.0;
        [unroll] for (int oi = 0; oi < 4; ++oi)
        {
            float2 uvN = clamp(i.uv + float2(kOff[oi]) * stepUv, g_fullScreen.zw * 0.5, 1.0 - g_fullScreen.zw * 0.5);
            float zN = kSkyZ;
            if ((fullBits & 1u) != 0u)
            {
                float dN = t_depthFullComp.SampleLevel(s_pointClamp, uvN, 0);
                zN = (dN <= 1e-9) ? kSkyZ : min(g_proj2AndRefl.y / max(dN - g_proj2AndRefl.x, 1e-12), kSkyZ);
            }
            else
            {
                zN = t_ndHalfComp.SampleLevel(s_pointClamp, uvN, 0).w;
            }
            if (zN >= kSkyZ || zN <= 0.05 || abs(zN - nd.w) > max(nd.w * 0.14, 0.55))
            {
                disc += 1.0;
            }
        }
        thinAlphaMask = smoothstep(1.0, 2.5, disc);
    }

    // 4-tap joint bilateral upsample for GI & Visibility (+ low-res refl in the SAME loop when !hiRefl!)
    bool hiRefl = (g_proj2AndRefl.w > 0.5);
    float3 nCenterView = nd.xyz * rsqrt(max(dot(nd.xyz, nd.xyz), 1e-8));
    float2 fPos = i.uv * g_screenParams.xy - 0.5;
    int2 basePx = int2(floor(fPos));
    float2 fracPos = frac(fPos);
    int2 maxLow = int2(max((int)g_screenParams.x - 1, 0), max((int)g_screenParams.y - 1, 0));

    float4 giSum = 0.0, visSum = 0.0, rfLowSum = 0.0;
    float4 softGiSum = 0.0, softVisSum = 0.0;
    float wSum = 0.0, visWSum = 0.0, softWSum = 0.0;
    float bestZErr = 1e30;
    float4 bestGi = 0.0, bestVis = float4(1.0, 0.78, 0.84, 0.0), bestRfLow = 0.0;
    int validTaps = 0;
    [unroll] for (int oy = 0; oy <= 1; ++oy)
    {
        [unroll] for (int ox = 0; ox <= 1; ++ox)
        {
            int2 tp = clamp(basePx + int2(ox, oy), int2(0, 0), maxLow);
            float4 ndL = t_ndRtxComp.Load(int3(tp, 0));
            if (ndL.w >= kSkyZ || ndL.w <= 0.05) continue;
            ++validTaps;
            float4 giL = t_giComp.Load(int3(tp, 0));
            float4 vL = t_visComp.Load(int3(tp, 0));
            float4 rfL = hiRefl ? 0.0 : t_reflComp.Load(int3(tp, 0));
            float zAbs = abs(ndL.w - nd.w);
            if (zAbs < bestZErr)
            {
                bestZErr = zAbs;
                bestGi = giL;
                bestVis = vL;
                bestRfLow = rfL;
            }
            float bx = (ox == 0) ? (1.0 - fracPos.x) : fracPos.x;
            float by = (oy == 0) ? (1.0 - fracPos.y) : fracPos.y;
            float bW = bx * by;
            softGiSum += giL * bW;
            softVisSum += vL * bW;
            softWSum += bW;
            float zDiff = zAbs / max(nd.w * 0.06, 0.18);
            float zDiffV = zAbs / max(nd.w * 0.035, 0.10);
            float3 nL = ndL.xyz * rsqrt(max(dot(ndL.xyz, ndL.xyz), 1e-8));
            float nDot = saturate(dot(nL, nCenterView));
            float w = bW * exp(-zDiff * zDiff * 4.0) * pow(nDot, 10.0);
            float wV = bW * exp(-zDiffV * zDiffV * 4.0) * pow(nDot, 12.0);
            giSum += giL * w;
            wSum += w;
            visSum += vL * wV;
            visWSum += wV;
            if (!hiRefl) rfLowSum += rfL * w;
        }
    }
    bool nearSkyEdge = (validTaps < 4);
    float4 softGi = (softWSum > 1e-4) ? (softGiSum / softWSum) : bestGi;
    float4 softVis = (softWSum > 1e-4) ? (softVisSum / softWSum) : float4(1.0, 0.78, 0.84, 0.0);
    float4 gi = (wSum > 1e-4) ? (giSum / wSum) : bestGi;
    float4 vis = (visWSum > 1e-4) ? (visSum / visWSum) : bestVis;
    float4 refl = hiRefl ? 0.0 : ((wSum > 1e-4) ? (rfLowSum / wSum) : bestRfLow);
    if (bestZErr > 1e20)
    {
        // Thin 1-4px leaf/twig/wire silhouette surrounded by sky in low-res depth:
        // search a 12-tap border ring for nearest geometry without dark sunVis clamping.
        static const int2 kRing[12] = {
            int2(-1, -1), int2(0, -1), int2(1, -1), int2(2, -1),
            int2(-1,  0),                           int2(2,  0),
            int2(-1,  1),                           int2(2,  1),
            int2(-1,  2), int2(0,  2), int2(1,  2), int2(2,  2)
        };
        float ringBestZ = 1e30;
        float4 ringGi = float4(0.0, 0.0, 0.0, 1.0);
        float4 ringVis = float4(1.0, 0.78, 0.84, 0.0);
        float4 ringRf = 0.0;
        [unroll] for (int ri = 0; ri < 12; ++ri)
        {
            int2 tp = clamp(basePx + kRing[ri], int2(0, 0), maxLow);
            float4 ndR = t_ndRtxComp.Load(int3(tp, 0));
            if (ndR.w >= kSkyZ || ndR.w <= 0.05) continue;
            float zAbs = abs(ndR.w - nd.w);
            if (zAbs < ringBestZ)
            {
                ringBestZ = zAbs;
                ringGi = t_giComp.Load(int3(tp, 0));
                ringVis = t_visComp.Load(int3(tp, 0));
                if (!hiRefl) ringRf = t_reflComp.Load(int3(tp, 0));
            }
        }
        gi = ringGi;
        vis = (ringBestZ < 1e20) ? ringVis : float4(1.0, 0.78, 0.84, 0.0);
        if (!hiRefl) refl = ringRf;
        softVis = vis;
        softGi = gi;
    }
    if (thinAlphaMask > 0.01 && bestZErr > max(nd.w * 0.22, 0.85))
    {
        float4 safeSoftVis = float4(softVis.x, max(softVis.y, 0.74), max(softVis.z, 0.84), softVis.w);
        float tb = thinAlphaMask * 0.75;
        vis = lerp(vis, safeSoftVis, tb);
        gi = lerp(gi, softGi * 0.45, tb);
    }

    if (debugView == 3) return float4(clamp(max(gi.rgb, 0.0) * max(g_rtxParams.x, 0.5) * 1.5, 0.0, 64.0), hdr.a);
    if (debugView == 4) return float4((saturate(vis.g) * lerp(0.55, 1.0, saturate(vis.b))).xxx, hdr.a);
    if (debugView == 1 && i.uv.x < 0.5) return hdr;

    float3 wPos = worldFromUVZ(i.uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 toSurf = wPos - camWorld();
    float dist = length(toSurf);
    float3 viewDir = toSurf / max(dist, 1e-4);
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
    if (debugView == 5) return float4(saturate(wNrm * 0.5 + 0.5), hdr.a);

    // Fog transmittance matching scene.hlsl so shadows/lights never darken foreground haze
    float fogDens = max(g_worldFlags.y, 0.0);
    float fogFall = max(g_worldFlags.z, 1e-4);
    float camY = g_viewToW1.w;
    float rdy = viewDir.y;
    float fogAmt = (fogDens > 0.0)
        ? (abs(rdy) > 1e-4 ? fogDens * exp(-camY * fogFall) * (1.0 - exp(-dist * rdy * fogFall)) / (rdy * fogFall)
                           : fogDens * exp(-camY * fogFall) * dist)
        : 0.0;
    float fogTrans = saturate(exp(-max(fogAmt, 0.0)));

    uint flags = (uint)round(g_mipParams.w);
    float3 waterThrough = float3(1.0, 1.0, 1.0);
    float waterMask = 0.0;
    if ((flags & 16u) != 0u)
    {
        float4 wFog = t_waterFogComp.SampleLevel(s_pointClamp, i.uv, 0);
        if (all(isfinite(wFog)) && wFog.a > 1e-4)
        {
            float aW = clamp(wFog.a, 0.0, 0.999);
            float wClar = saturate(g_mipParams.y);
            float tauW = -log(1.0 - aW);
            float tauCW = tauW * lerp(1.0, 0.12, wClar);
            waterThrough = exp(-tauCW * lerp(float3(1.0, 1.0, 1.0), float3(1.9, 0.85, 0.6), wClar));
            waterMask = smoothstep(0.005, 0.06, aW);
        }
    }
    float3 albedo = float3(0.45, 0.45, 0.45);
    if ((flags & 1u) != 0u)
    {
        float3 a = t_albedoComp.SampleLevel(s_pointClamp, i.uv, 0).rgb;
        albedo = a * a;
    }

    bool hasSpec = ((flags & 2u) != 0u);
    float4 sp = hasSpec ? t_specComp.SampleLevel(s_pointClamp, i.uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
    float envRefl, roughness, specInt, isCar;
    float isGrass, roadSurf, flatRoad, dampPatch, puddleMask;
    decodeGameMaterialEx(sp, hasSpec, albedo, ((flags & 1u) != 0u), wPos, wNrm,
                         envRefl, roughness, specInt, isCar,
                         isGrass, roadSurf, flatRoad, dampPatch, puddleMask);

    float foliageThin = (isCar < 0.5) ? saturate(max(thinAlphaMask, isGrass * 0.85)) : 0.0;
    if (foliageThin > 0.01)
    {
        vis = lerp(vis, softVis, foliageThin * 0.55);
    }

    // Separate high-res reflection sampling ONLY on reflective pixels (skips ~70% matte pixels at 4K VR!)
    if (hiRefl && ((g_rtxParams.y > 0.01 && (isCar > 0.5 || roughness < 0.62 || waterMask > 0.01)) || debugView == 2))
    {
        if (abs(g_reflScreen.x - g_fullScreen.x) < 1.5 && abs(g_reflScreen.y - g_fullScreen.y) < 1.5)
        {
            int2 rpx = clamp(int2(i.uv * g_reflScreen.xy), int2(0, 0),
                             int2(max((int)g_reflScreen.x - 1, 0), max((int)g_reflScreen.y - 1, 0)));
            refl = t_reflComp.Load(int3(rpx, 0));
        }
        else
        {
            float2 rfPos = i.uv * g_reflScreen.xy - 0.5;
            int2 rBase = int2(floor(rfPos));
            float2 rFrac = frac(rfPos);
            int2 maxRefl = int2(max((int)g_reflScreen.x - 1, 0), max((int)g_reflScreen.y - 1, 0));
            float4 rfSum = 0.0;
            float rfWSum = 0.0;
            float bestRZ = 1e30;
            float4 bestRf = 0.0;
            [unroll] for (int oy = 0; oy <= 1; ++oy)
            {
                [unroll] for (int ox = 0; ox <= 1; ++ox)
                {
                    int2 tp = clamp(rBase + int2(ox, oy), int2(0, 0), maxRefl);
                    float4 ndR = t_ndReflComp.Load(int3(tp, 0));
                    if (ndR.w >= kSkyZ || ndR.w <= 0.05) continue;
                    float4 rfL = t_reflComp.Load(int3(tp, 0));
                    float zAbs = abs(ndR.w - nd.w);
                    if (zAbs < bestRZ) { bestRZ = zAbs; bestRf = rfL; }
                    float bx = (ox == 0) ? (1.0 - rFrac.x) : rFrac.x;
                    float by = (oy == 0) ? (1.0 - rFrac.y) : rFrac.y;
                    float zDiff = zAbs / max(nd.w * 0.04, 0.12);
                    float3 nR = ndR.xyz * rsqrt(max(dot(ndR.xyz, ndR.xyz), 1e-8));
                    float w = (bx * by) * exp(-zDiff * zDiff * 4.0) * pow(saturate(dot(nR, nCenterView)), 14.0);
                    rfSum += rfL * w;
                    rfWSum += w;
                }
            }
            refl = (rfWSum > 1e-4) ? (rfSum / rfWSum) : ((bestRZ < 1e20) ? bestRf : 0.0);
        }
    }
    float3 reflCol = max(refl.rgb, 0.0);

    // Subtle world-space micro-normal relief on dry/damp roads (flattened inside puddles)
    float3 specNrm = wNrm;
    if (isCar < 0.5 && roadSurf > 0.05 && g_rtxStyle.y > 0.01 && dist < 40.0)
    {
        float relScale = 0.030 * saturate(g_rtxStyle.y) * flatRoad * (1.0 - puddleMask) * smoothstep(40.0, 8.0, dist);
        if (relScale > 1e-4)
        {
            const float eps = 0.14;
            float2 rp = wPos.xz * 2.4;
            float h0 = rtxNoise2(rp);
            float hx = rtxNoise2(rp + float2(eps * 2.4, 0.0));
            float hz = rtxNoise2(rp + float2(0.0, eps * 2.4));
            specNrm = normalize(wNrm + float3((h0 - hx) * relScale / eps, 0.0, (h0 - hz) * relScale / eps));
        }
    }

    // Physically-based dielectric Fresnel with rough fade so grass/dirt/rock/foliage never haze over
    float smoothness = 1.0 - roughness;
    float gloss2 = smoothness * smoothness;
    float roughFade = smoothstep(0.62, 0.16, roughness);
    float ndv = saturate(dot(specNrm, -viewDir));
    float F0 = max(envRefl, 0.02 * gloss2 * roughFade);
    float F90 = max(F0, gloss2 * 0.60);
    float fresnel = F0 + (F90 - F0) * pow(1.0 - ndv, 5.0);
    float reflMask = saturate(fresnel * roughFade * smoothstep(0.02, 0.12, envRefl + gloss2 * 0.32) * saturate(refl.a));
    if (nearSkyEdge && isCar < 0.5)
    {
        reflMask *= smoothstep(0.10, 0.45, ndv);
    }

    if (debugView == 2)
    {
        float dbgW = reflMask;
        if ((flags & 64u) != 0u && waterMask > 0.01 && isCar < 0.5)
        {
            float3 waterNrmDbg = computeWaterRippleNormal(wPos, g_mipParams.z);
            float ndvDbg = saturate(dot(waterNrmDbg, -viewDir));
            float wfDbg = 0.02 + 0.88 * pow(1.0 - ndvDbg, 5.0);
            dbgW = max(dbgW, wfDbg * waterMask * saturate(refl.a));
        }
        return float4(clamp(reflCol * saturate(dbgW * 2.2) * max(g_rtxParams.y, 0.5), 0.0, 64.0), hdr.a);
    }

    float3 baseRgb = max(hdr.rgb, 0.0);
    float emissiveProtect = saturate(1.0 - smoothstep(1.2, 4.0, luma3(baseRgb)));
    float aoVis = saturate(vis.b);
    aoVis = lerp(aoVis, max(aoVis, 0.80), foliageThin * 0.85);
    float sunVis = saturate(vis.g);
    float shStr = saturate(g_rtxParams.z);
    float night = saturate(g_carUpAndNight.w);
    float tScale = clamp(g_skyColor.w, 0.45, 1.85);
    float3 rgb = baseRgb;
    float3 stableNrm = (isCar < 0.5)
        ? normalize(lerp(wNrm, normalize(float3(wNrm.x * 0.35, max(wNrm.y, 0.45), wNrm.z * 0.35)), isGrass * 0.65))
        : wNrm;

    // 0. Physical wet asphalt porosity darkening (gentle cap keeps night roads readable)
    if (isCar < 0.5 && waterMask < 0.5 && g_rtxStyle2.x > 0.01 && (dampPatch > 0.005 || puddleMask > 0.005))
    {
        float wetDark = lerp(1.0, 0.72, saturate(dampPatch * 0.62 + puddleMask * 0.72));
        rgb *= lerp(1.0, wetDark, emissiveProtect * fogTrans);
    }

    // 1. Grounded Contact AO (fog- and water-attenuated)
    rgb *= lerp(1.0, lerp(0.38, 1.0, aoVis), shStr * 0.80 * emissiveProtect * fogTrans * lerp(1.0, waterThrough.g, waterMask));

    // 2. RT-shadowed Black Hole direct diffuse + GGX specular, OR Day/Clear Sun RT shadow (gated by lightMask)
    float bhStr = g_worldFlags.x;
    float3 sDirNorm = g_sunWorld.xyz * rsqrt(max(dot(g_sunWorld.xyz, g_sunWorld.xyz), 1e-6));
    if (bhStr > 0.01 && g_sunWorld.w > 0.05)
    {
        float ndl = saturate(dot(wNrm, sDirNorm));
        float3 starFill = float3(0.036, 0.044, 0.068) * tScale * max(albedo, float3(0.05, 0.05, 0.05)) *
                          lerp(0.50, 1.0, 0.5 + 0.5 * wNrm.y) * lerp(0.50, 1.0, aoVis);
        rgb += starFill * fogTrans * emissiveProtect * waterThrough;
        float ndlWrap = saturate((dot(stableNrm, sDirNorm) + 0.08) / 1.08);
        if (ndlWrap > 0.001)
        {
            float3 bhRad = float3(1.0, 0.80, 0.56) * (bhStr * tScale * 0.98);
            float3 bhDiff = bhRad * max(albedo, float3(0.04, 0.04, 0.04)) * ndlWrap * waterThrough;
            float3 bhSpec = 0.0;
            float ndlS = saturate(dot(specNrm, sDirNorm));
            if (ndlS > 0.001)
            {
                float3 V = -viewDir;
                float3 H = normalize(V + sDirNorm);
                float ndh = saturate(dot(specNrm, H));
                float a = max(roughness * roughness, 0.002);
                float a2 = a * a;
                float denom = ndh * ndh * (a2 - 1.0) + 1.0;
                float D = a2 / max(kPi * denom * denom, 1e-5);
                float kSpec = max(envRefl, 0.04 * (0.35 + 0.65 * specInt));
                bhSpec = bhRad * (min(D, 18.0) * kSpec * ndlS * roughFade * 0.24);
                if (isCar > 0.5 && g_rtxStyle.x > 0.01)
                {
                    float paintMask = smoothstep(0.18, 0.45, specInt) * saturate(g_rtxStyle.x);
                    float aC = 0.055 * 0.055;
                    float aC2 = aC * aC;
                    float dC = ndh * ndh * (aC2 - 1.0) + 1.0;
                    float Dcc = aC2 / max(kPi * dC * dC, 1e-5);
                    float Fcc = 0.04 + 0.90 * pow(1.0 - saturate(dot(V, H)), 5.0);
                    bhSpec += bhRad * (min(Dcc, 24.0) * Fcc * ndlS * paintMask * 0.22);
                }
                else
                {
                    bhSpec *= (1.0 - thinAlphaMask * 0.88);
                }
                bhSpec *= waterThrough * (1.0 - waterMask * 0.75);
            }
            rgb += (bhDiff + bhSpec) * lerp(1.0, sunVis, shStr) * fogTrans * emissiveProtect;
        }
    }
    else if (bhStr <= 0.01 && g_sunWorld.w > 0.05)
    {
        float engLit = (g_worldFlags.w > 0.5) ? saturate(t_lightMaskComp.SampleLevel(s_pointClamp, i.uv, 0).r) : 1.0;
        float sunFace = saturate(dot(stableNrm, sDirNorm) * 2.2) * saturate(g_sunWorld.w);
        float wMask = lerp(1.0, waterThrough.g, waterMask);
        float styleDay = (g_rtxStyle2.w > 0.5) ? 1.0 : 0.0;

        // 2a. True Sun-vs-Shadow Dynamic Range (replaces flat 2011 lighting!)
        float shadowFloor = lerp(0.38, 0.24, styleDay);
        float sunDark = lerp(1.0, lerp(shadowFloor, 1.0, sunVis),
                             shStr * lerp(0.68, 0.85, styleDay) * sunFace * engLit * fogTrans * emissiveProtect * wMask);
        rgb *= sunDark;

        // 2b. Directional Sky-Hemisphere Ambient Relighting inside Shadows (kills muddy grey 2011 shadows!)
        float dayAmt = saturate(g_sunWorld.w) * (1.0 - night);
        if (dayAmt > 0.02 && styleDay > 0.5)
        {
            float3 hemiDir = normalize(lerp(wNrm, float3(0.0, 1.0, 0.0), 0.38));
            float3 skyIrr = ((flags & 32u) != 0u)
                ? 0.5 * (t_skyEnv360Comp.SampleLevel(s_linearWrap, dirToEquirectUV(wNrm), 0).rgb +
                         t_skyEnv360Comp.SampleLevel(s_linearWrap, dirToEquirectUV(hemiDir), 0).rgb)
                : 0.5 * (evalSkyDome(wNrm) + evalSkyDome(hemiDir));
            skyIrr = min(max(skyIrr, 0.0), 1.4);
            float shadowMask = saturate(1.0 - sunVis * engLit * sunFace);
            float skyFill = (0.10 + 0.18 * shadowMask) * lerp(0.42, 1.0, aoVis) * dayAmt *
                            (0.5 + 0.5 * wNrm.y) * fogTrans * emissiveProtect * (1.0 - thinAlphaMask * 0.65);
            rgb += skyIrr * max(albedo, float3(0.04, 0.04, 0.04)) * skyFill * waterThrough;

            // Crisp sunlit face lift so direct sunlight pops dramatically against cool sky shadows
            float sunLift = smoothstep(0.45, 0.88, sunVis) * saturate(dot(stableNrm, sDirNorm)) *
                            engLit * dayAmt * fogTrans * emissiveProtect * (1.0 - thinAlphaMask * 0.55) * 0.16;
            rgb += g_sunColor.rgb * max(albedo, float3(0.05, 0.05, 0.05)) * sunLift * waterThrough;
        }

        // 2c. Physical RT-Shadowed Sun GGX Specular on ALL Hard Surfaces (Roads, Concrete, Metal, Wet Asphalt, Cars!)
        float ndlS = saturate(dot(specNrm, sDirNorm));
        if (ndlS > 0.005 && dayAmt > 0.02)
        {
            float3 V = -viewDir;
            float3 H = normalize(V + sDirNorm);
            float ndh = saturate(dot(specNrm, H));
            float3 sunRad = g_sunColor.rgb * dayAmt;
            float sunGate = lerp(1.0, sunVis, shStr) * fogTrans * emissiveProtect;
            if (isCar > 0.5)
            {
                if (g_rtxStyle.x > 0.01)
                {
                    float paintMask = smoothstep(0.18, 0.45, specInt) * saturate(g_rtxStyle.x);
                    if (paintMask > 0.01)
                    {
                        float aC = 0.055 * 0.055;
                        float aC2 = aC * aC;
                        float dC = ndh * ndh * (aC2 - 1.0) + 1.0;
                        float Dcc = aC2 / max(kPi * dC * dC, 1e-5);
                        float Fcc = 0.04 + 0.90 * pow(1.0 - saturate(dot(V, H)), 5.0);
                        rgb += sunRad * (min(Dcc, 22.0) * Fcc * ndlS * paintMask * 0.22) *
                               sunGate * waterThrough * (1.0 - waterMask * 0.70);
                    }
                }
            }
            else if (styleDay > 0.5 && (roadSurf > 0.04 || envRefl > 0.03 || specInt > 0.14))
            {
                float a = max(roughness * roughness, 0.003);
                float a2 = a * a;
                float denom = ndh * ndh * (a2 - 1.0) + 1.0;
                float D = a2 / max(kPi * denom * denom, 1e-5);
                float F = max(envRefl, 0.04 * (0.35 + 0.65 * specInt));
                float Fsch = F + (0.95 - F) * pow(1.0 - saturate(dot(V, H)), 5.0);
                float surfBoost = lerp(0.12, 0.26, saturate(dampPatch * 0.7 + puddleMask + roadSurf * 0.35));
                rgb += sunRad * (min(D, 16.0) * Fsch * ndlS * roughFade * surfBoost) *
                       sunGate * (1.0 - thinAlphaMask * 0.88) * waterThrough * (1.0 - waterMask * 0.70);
            }
        }
    }

    // 3. RT Multi-Bounce GI + Importance-Sampled Direct Emissive Lighting
    float3 giCol = max(gi.rgb, 0.0);
    float gLum = luma3(giCol);
    float gComp = gLum / (1.0 + gLum * 0.28);
    giCol *= gComp / max(gLum, 1e-4);
    if (isCar < 0.5) giCol *= lerp(1.0, 0.45, thinAlphaMask * 0.85);
    giCol *= waterThrough;
    rgb += giCol * max(albedo, float3(0.05, 0.05, 0.05)) * g_rtxParams.x * 1.65 * lerp(0.35, 1.0, fogTrans);

    // 4. Energy-conserving PBR RT Reflections + Lagarde Specular Occlusion + Single Dielectric Car Clearcoat
    float specOcc = saturate(pow(ndv + aoVis, exp2(-16.0 * roughness - 1.0)) - 1.0 + aoVis);
    specOcc = lerp(1.0, specOcc, saturate(g_rtxStyle2.y * shStr));
    if (isCar > 0.5)
    {
        // SINGLE non-chrome dielectric automotive clearcoat layer:
        // Keeps ~94-96% of deep paint color at normal incidence, glossy reflection only toward grazing angles!
        float paintMask = smoothstep(0.18, 0.45, specInt);
        float ccBoost = saturate(g_rtxStyle.x);
        float isGlassHint = smoothstep(0.12, 0.03, luma3(albedo)) * smoothstep(0.35, 0.70, specInt);
        float F0_car = lerp(0.025, 0.055, paintMask) + isGlassHint * 0.035;
        float F90_car = lerp(0.30, lerp(0.68, 0.88, ccBoost), paintMask);
        float carFresnel = F0_car + (F90_car - F0_car) * pow(1.0 - ndv, 4.2);
        float carReflW = saturate(carFresnel * roughFade * saturate(refl.a) * g_rtxParams.y) * specOcc * emissiveProtect * lerp(1.0, waterThrough.g, waterMask);
        rgb = lerp(rgb, reflCol, carReflW);
    }
    else
    {
        float reflWeight = saturate(reflMask * g_rtxParams.y) * specOcc * emissiveProtect * (1.0 - waterMask);
        float metalHint = saturate((specInt - 0.35) * 1.8) * (1.0 - saturate(g_rtxExtra.y)) * (1.0 - saturate(dampPatch + puddleMask));
        float3 reflTint = lerp(float3(1.0, 1.0, 1.0), saturate(albedo * 1.35 + 0.18), metalHint * 0.65);
        rgb = lerp(rgb, reflCol * reflTint, reflWeight);

        // 360-degree RT water surface reflections + physical Schlick Fresnel + RT-shadowed wave GGX sparkle
        if ((flags & 64u) != 0u && waterMask > 0.01)
        {
            float3 waterNrmW = computeWaterRippleNormal(wPos, g_mipParams.z);
            float3 Vw = -viewDir;
            float ndvW = saturate(dot(waterNrmW, Vw));
            float waterFresnel = 0.02 + 0.88 * pow(1.0 - ndvW, 5.0);
            float waterReflW = saturate(waterFresnel * waterMask * saturate(refl.a) * g_rtxParams.y) * fogTrans * emissiveProtect;
            rgb = lerp(rgb, reflCol, waterReflW);

            float ndlW = saturate(dot(waterNrmW, sDirNorm));
            if (ndlW > 0.005 && g_sunWorld.w > 0.05)
            {
                float3 Hw = normalize(Vw + sDirNorm);
                float ndhW = saturate(dot(waterNrmW, Hw));
                const float aW = 0.045 * 0.045;
                const float aW2 = aW * aW;
                float dW = ndhW * ndhW * (aW2 - 1.0) + 1.0;
                float Dw = aW2 / max(kPi * dW * dW, 1e-5);
                float Fw = 0.02 + 0.96 * pow(1.0 - saturate(dot(Vw, Hw)), 5.0);
                float3 wSunCol = (bhStr > 0.01)
                    ? (float3(1.0, 0.80, 0.56) * (bhStr * tScale * 1.15))
                    : (g_sunColor.rgb * g_sunWorld.w * (1.0 - night) * 1.35);
                rgb += wSunCol * (min(Dw, 28.0) * Fw * ndlW * 0.28) *
                       lerp(1.0, sunVis, shStr) * waterMask * fogTrans * emissiveProtect;
            }
        }
    }

    // 5. Subsurface Foliage Backlight Glow (Valley trees, Lagoon palms, trackside grass)
    // Suppresses silhouette rim outlines via ndv fade, sky-edge damping, and zero constant albedo floor.
    if (isCar < 0.5 && g_rtxStyle.w > 0.01 && ((flags & 1u) != 0u) && isGrass > 0.15 && g_sunWorld.w > 0.05)
    {
        float backScatter = pow(saturate(dot(viewDir, sDirNorm)), 4.0) * 0.70 +
                            saturate(dot(-wNrm, sDirNorm) * 0.5 + 0.35) * (1.0 - saturate(dot(wNrm, sDirNorm))) * 0.30;
        float3 sssLight = (bhStr > 0.01)
            ? (float3(1.0, 0.78, 0.50) * (bhStr * tScale * 0.45))
            : (g_sunColor.rgb * g_sunWorld.w * (1.0 - night));
        float3 leafTint = float3(albedo.r * 0.85, albedo.g * 1.20, albedo.b * 0.35);
        float rimGuard = smoothstep(0.12, 0.45, ndv) * (nearSkyEdge ? 0.20 : 1.0);
        rgb += leafTint * sssLight * (backScatter * isGrass * lerp(0.08, 1.0, sunVis) *
               lerp(0.50, 1.0, aoVis) * fogTrans * emissiveProtect * g_rtxStyle.w * 0.28 * rimGuard * (1.0 - waterMask));
    }

    // 6. Subtle Volumetric Atmospheric Mie Scattering / Depth Polish (far silhouettes only)
    if (g_rtxStyle2.z > 0.01 && dist > 36.0)
    {
        float atmoDist = smoothstep(36.0, 260.0, dist) * (1.0 - exp(-dist * 0.0024));
        float cT = saturate(dot(viewDir, sDirNorm));
        float mie = pow(cT, 5.0) * 0.45 + pow(cT, 24.0) * 0.55;
        float3 atmoAdd = 0.0;
        if (bhStr > 0.01)
        {
            atmoAdd = (float3(1.0, 0.72, 0.40) * (mie * 0.058 * bhStr * tScale) +
                       float3(0.014, 0.022, 0.044) * 0.38) * atmoDist;
        }
        else if (night < 0.75 && g_sunWorld.w > 0.05)
        {
            float3 rayleigh = lerp(float3(0.38, 0.58, 0.95), g_skyColor.rgb, 0.55) * 0.028;
            atmoAdd = (g_sunColor.rgb * (mie * 0.042) + rayleigh) *
                      (g_sunWorld.w * (1.0 - night) * atmoDist);
        }
        rgb += atmoAdd * (g_rtxStyle2.z * emissiveProtect);
    }

    // Protect against NaN/Inf from any extreme HDR sample
    rgb = float3(
        isfinite(rgb.x) ? clamp(rgb.x, 0.0, 64.0) : max(hdr.r, 0.0),
        isfinite(rgb.y) ? clamp(rgb.y, 0.0, 64.0) : max(hdr.g, 0.0),
        isfinite(rgb.z) ? clamp(rgb.z, 0.0, 64.0) : max(hdr.b, 0.0));
    return float4(rgb, hdr.a);
}
