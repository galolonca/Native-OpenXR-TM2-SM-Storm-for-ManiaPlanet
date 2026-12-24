// Experimental [EXP] Hardware DXR Tier 1.1 Inline RayQuery (SM 6.5 via dxc.exe)
// Features:
//   - CS_DxrExtractLights: deterministic 8x4 tile (32-light) GPU emissive light extractor (zero atomics)
//   - CS_DxrBuildMesh: 320x180 G-buffer triangle mesh (Slot 0 live dynamic + Slots 1..3 static history)
//   - CS_DxrTrace: RT sun shadow + contact AO + 32-light RIS direct emissive + multi-bounce GI + GGX rough reflections

#define MAX_MESH_W          320
#define MAX_MESH_H          180
#define MAX_VERTS           (MAX_MESH_W * MAX_MESH_H)
#define MAX_INDICES         ((MAX_MESH_W - 1) * (MAX_MESH_H - 1) * 6)
#define MAX_EMISSIVE_LIGHTS 32
static const float kSkyZ = 50000.0;
static const float kPi = 3.14159265;

struct SurfAttr
{
    float4 normalAndValid; // xyz = world normal, w = valid (1 or 0)
    float4 radianceAndZ;   // rgb = linear HDR radiance, w = linear z
};

struct WorldLight
{
    float4 posAndRadius;  // xyz = worldPos, w = radius (m)
    float4 colorAndRange; // rgb = linear HDR radiance * power, w = max influence range (m)
    float4 dirAndCosCone; // xyz = world spotlight dir, w = cosOuter (<= -1.5 = omnidirectional point light)
};

cbuffer DxrCB : register(b0)
{
    float4 g_proj;          // P00, P11, P20, P21
    float4 g_viewToW0;      // view x axis in world, camEye.x
    float4 g_viewToW1;      // view y axis in world, camEye.y
    float4 g_viewToW2;      // view z axis in world, camEye.z
    float4 g_sunWorld;      // xyz = toward sun, w = daylight
    float4 g_sunColor;      // rgb, w = sun strength
    float4 g_skyColor;      // rgb, w = tmnfScale
    float4 g_halfParams;    // halfW, halfH, 1/halfW, 1/halfH
    float4 g_meshParams;    // meshW, meshH, slotIndex, validBlasCount
    float4 g_rtxParams;     // giStrength, reflectStrength, shadowStrength, maxRange
    float4 g_rtxControl;    // quality (0..2), frameIndex, eye, pad
    float4 g_carInfo;       // xyz = carPos, w = excludeMode (0=live keep all, 1=hist carve car 4.8m, 2=hist fallback z<7.5m)
    float4 g_carUpAndNight; // xyz = carUp,  w = nightFactor (0..1 from u_Sky.y)
    float4 g_headlight0;    // xyz = leftLamp, w = range
    float4 g_headlight1;    // xyz = rightLamp, w = strength
    float4 g_headlight2;    // xyz = aimDir, w = cosOuter
    float4 g_worldFlags;    // x = real3dActive (0 or 1), y = staticInstCount, z = dynTriCount, w = activeLightCount
    float4 g_bhParams;      // x = bhStrength, y = floodlights, z = carValid, w = cpuLightCount
    float4 g_rtxStyle;      // x = clearcoat, y = roadSheen, z = localSpec, w = foliageGlow
    float4 g_rtxStyle2;     // x = wetAsphalt, y = specOcclusion, z = atmoGlow, w = stylePreset
    float4 g_reflParams;    // x = reflW, y = reflH, z = 1/reflW, w = 1/reflH
    float4 g_reflControl;   // x = reflectQuality (0=Low, 1=Medium, 2=High), yzw = pad
};

float2 uvToNdc(float2 uv) { return float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0); }
float2 ndcToUV(float2 ndc) { return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5); }
float luma3(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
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

float3 sampleGGX(float3 n, float rough, float u1, float u2)
{
    float a = max(rough * rough, 0.0009);
    float a2 = a * a;
    float phi = 2.0 * kPi * u1;
    float cosTheta = sqrt(saturate((1.0 - u2) / max(1.0 + (a2 - 1.0) * u2, 1e-6)));
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    float3 t, b;
    buildOrthonormalBasis(n, t, b);
    float3 h = t * (cos(phi) * sinTheta) + b * (sin(phi) * sinTheta) + n * cosTheta;
    return h * rsqrt(max(dot(h, h), 1e-8));
}

float3 evalSkyDome(float3 dir)
{
    float up = saturate(dir.y * 0.5 + 0.5);
    float night = saturate(g_carUpAndNight.w);
    float dayVis = lerp(1.0, 0.06, night) * lerp(0.18, 1.0, saturate(g_sunWorld.w));
    float3 dayHoriz = g_skyColor.rgb * 0.85 * dayVis;
    float3 dayZenith = (g_skyColor.rgb * 0.72 + float3(0.02, 0.04, 0.09)) * dayVis;
    float3 horizon = lerp(float3(0.012, 0.016, 0.028), dayHoriz, 1.0 - night);
    float3 zenith = lerp(float3(0.004, 0.007, 0.016), dayZenith, 1.0 - night);
    float3 col = lerp(horizon, zenith, pow(up, 0.65));
    if (g_sunWorld.w > 0.02 && night < 0.85)
    {
        float sd = saturate(dot(normalize(dir), normalize(g_sunWorld.xyz)));
        col += g_sunColor.rgb * (pow(sd, 64.0) * 1.4 + pow(sd, 8.0) * 0.18) * g_sunWorld.w * (1.0 - night);
    }
    return col * max(g_skyColor.w * 0.45, 0.35);
}

bool isDynamicExcluded(float3 wPos, float viewZ)
{
    float mode = g_carInfo.w;
    if (mode < 0.5) return false;
    if (mode < 1.5)
    {
        float3 d = wPos - g_carInfo.xyz;
        return dot(d, d) < (4.8 * 4.8);
    }
    return viewZ < 7.5;
}

// =================================================================================
// 0. CS_DxrExtractLights: deterministic 8x4 tile = 32-light GPU extractor (zero atomics)
// =================================================================================
Texture2D<float4>              g_ndHalfExt  : register(t0);
Texture2D<float4>              g_colHalfExt : register(t1);
RWStructuredBuffer<WorldLight> g_lightListW : register(u0);

groupshared float3 gs_posSum[64];
groupshared float3 gs_radSum[64];
groupshared float  gs_wSum[64];
groupshared float  gs_hitCnt[64];

[numthreads(8, 8, 1)]
void CS_DxrExtractLights(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex)
{
    uint slot = 32u + gid.y * 8u + gid.x;
    if (g_bhParams.y <= 0.01)
    {
        if (gidx == 0u)
        {
            WorldLight zL;
            zL.posAndRadius = float4(0.0, 0.0, 0.0, 0.0);
            zL.colorAndRange = float4(0.0, 0.0, 0.0, 0.0);
            zL.dirAndCosCone = float4(0.0, -1.0, 0.0, -2.0);
            g_lightListW[slot] = zL;
        }
        return;
    }

    uint halfW = (uint)g_halfParams.x;
    uint halfH = (uint)g_halfParams.y;
    uint tx0 = (gid.x * halfW) / 8u;
    uint tx1 = ((gid.x + 1u) * halfW) / 8u;
    uint ty0 = (gid.y * halfH) / 4u;
    uint ty1 = ((gid.y + 1u) * halfH) / 4u;
    uint stepPx = (halfW >= 1024u) ? 2u : 1u;

    float3 posSum = 0.0;
    float3 radSum = 0.0;
    float wSum = 0.0;
    float hitCnt = 0.0;

    for (uint y = ty0 + gtid.y * stepPx; y < ty1; y += 8u * stepPx)
    {
        for (uint x = tx0 + gtid.x * stepPx; x < tx1; x += 8u * stepPx)
        {
            float4 nd = g_ndHalfExt.Load(int3(x, y, 0));
            if (nd.w > 0.25 && nd.w < 140.0)
            {
                float4 col = g_colHalfExt.Load(int3(x, y, 0));
                if (col.a > 0.06)
                {
                    float3 c = clamp(col.rgb, 0.0, 12.0);
                    float peakC = max(c.r, max(c.g, c.b));
                    float lum = max(luma3(c), peakC * 0.72);
                    float ew = col.a * (lum + 0.15);
                    if (ew > 0.04)
                    {
                        float2 uv = (float2(x, y) + 0.5) * g_halfParams.zw;
                        float3 wPos = worldFromUVZ(uv, nd.w);
                        if (g_bhParams.z > 0.5)
                        {
                            float3 dCar = wPos - g_carInfo.xyz;
                            if (dot(dCar, dCar) < (2.8 * 2.8)) continue;
                        }
                        posSum += wPos * ew;
                        radSum += c * ew;
                        wSum += ew;
                        hitCnt += 1.0;
                    }
                }
            }
        }
    }

    gs_posSum[gidx] = posSum;
    gs_radSum[gidx] = radSum;
    gs_wSum[gidx] = wSum;
    gs_hitCnt[gidx] = hitCnt;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint stride = 32u; stride > 0u; stride >>= 1u)
    {
        if (gidx < stride)
        {
            gs_posSum[gidx] += gs_posSum[gidx + stride];
            gs_radSum[gidx] += gs_radSum[gidx + stride];
            gs_wSum[gidx] += gs_wSum[gidx + stride];
            gs_hitCnt[gidx] += gs_hitCnt[gidx + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0u)
    {
        WorldLight outL;
        if (gs_wSum[0] > 0.25 && gs_hitCnt[0] >= 4.0)
        {
            float cnt = max(gs_hitCnt[0], 1.0);
            float3 pos = gs_posSum[0] / gs_wSum[0];
            float3 avgRad = clamp(gs_radSum[0] / max(gs_wSum[0], 1e-4), 0.0, 12.0);
            float world3dDamp = lerp(1.0, 0.30, saturate(g_bhParams.w / 10.0));
            float radius = clamp(sqrt(cnt) * 0.20, 0.45, 2.0);
            float power = clamp(sqrt(cnt) * 0.16, 0.14, 0.72) * g_bhParams.y * clamp(g_skyColor.w * 0.48, 0.35, 0.85) * world3dDamp;
            float range = clamp(7.0 + sqrt(cnt) * 1.1, 8.0, 15.0);
            outL.posAndRadius = float4(pos, radius);
            outL.colorAndRange = float4(avgRad * power, range);
            outL.dirAndCosCone = float4(0.0, -1.0, 0.0, -2.0);
        }
        else
        {
            outL.posAndRadius = float4(0.0, 0.0, 0.0, 0.0);
            outL.colorAndRange = float4(0.0, 0.0, 0.0, 0.0);
            outL.dirAndCosCone = float4(0.0, -1.0, 0.0, -2.0);
        }
        g_lightListW[slot] = outL;
    }
}

// =================================================================================
// 1. CS_DxrBuildMesh: rebuilds one BLAS slot's triangle mesh from half-res G-buffer
// =================================================================================
Texture2D<float4>            g_ndHalfBuild  : register(t0);
Texture2D<float4>            g_colHalfBuild : register(t1);
RWStructuredBuffer<float>    g_allPos       : register(u0);
RWStructuredBuffer<SurfAttr> g_allAttrW     : register(u1);
RWStructuredBuffer<uint>     g_allIndicesW  : register(u2);

[numthreads(8, 8, 1)]
void CS_DxrBuildMesh(uint3 tid : SV_DispatchThreadID)
{
    uint meshW = (uint)g_meshParams.x;
    uint meshH = (uint)g_meshParams.y;
    uint slot = (uint)g_meshParams.z;
    if (tid.x >= meshW || tid.y >= meshH) return;

    uint halfW = (uint)g_halfParams.x;
    uint halfH = (uint)g_halfParams.y;
    int2 maxHalf = int2(max((int)halfW - 1, 0), max((int)halfH - 1, 0));

    float2 uv = (float2(tid.xy) + 0.5) / float2(meshW, meshH);
    int2 px = clamp(int2(uv * float2(halfW, halfH)), int2(0, 0), maxHalf);
    float4 nd = g_ndHalfBuild.Load(int3(px, 0));

    // Emissive-preserving 3x3 radiance tap so thin taillights/neon/floodlights reflect crisply
    float3 sumCol = 0.0;
    float3 peakCol = 0.0;
    float peakLum = -1.0;
    [unroll] for (int oy = -1; oy <= 1; ++oy)
    {
        [unroll] for (int ox = -1; ox <= 1; ++ox)
        {
            int2 sp = clamp(px + int2(ox, oy), int2(0, 0), maxHalf);
            float3 c = clamp(g_colHalfBuild.Load(int3(sp, 0)).rgb, 0.0, 12.0);
            sumCol += c;
            float lum = luma3(c);
            if (lum > peakLum)
            {
                peakLum = lum;
                peakCol = c;
            }
        }
    }
    float3 avgCol = sumCol * (1.0 / 9.0);
    float3 col = clamp(lerp(avgCol, peakCol, smoothstep(0.45, 1.8, max(peakLum, 0.0)) * 0.78), 0.0, 12.0);

    uint vIdx = tid.y * meshW + tid.x;
    uint vBase = slot * MAX_VERTS + vIdx;

    bool vertValid = (nd.w < kSkyZ && nd.w > 0.05);
    float3 wPos = 0.0;
    if (vertValid)
    {
        wPos = worldFromUVZ(uv, nd.w);
        if (isDynamicExcluded(wPos, nd.w)) vertValid = false;
    }

    if (vertValid)
    {
        float3 wNrm = worldNormalFromView(nd.xyz);
        float3 viewDir = normalize(wPos - camWorld());
        if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;
        g_allPos[vBase * 3u + 0u] = wPos.x;
        g_allPos[vBase * 3u + 1u] = wPos.y;
        g_allPos[vBase * 3u + 2u] = wPos.z;
        SurfAttr a;
        a.normalAndValid = float4(wNrm, 1.0);
        a.radianceAndZ = float4(col, nd.w);
        g_allAttrW[vBase] = a;
    }
    else
    {
        // Write NaN for inactive sky/excluded dynamic vertices so hardware DXR ignores them without stretching AABBs to (0,0,0)
        float nanVal = asfloat(0x7fc00000u);
        g_allPos[vBase * 3u + 0u] = nanVal;
        g_allPos[vBase * 3u + 1u] = nanVal;
        g_allPos[vBase * 3u + 2u] = nanVal;
        SurfAttr a;
        a.normalAndValid = float4(0.0, 1.0, 0.0, 0.0);
        a.radianceAndZ = float4(0.0, 0.0, 0.0, kSkyZ);
        g_allAttrW[vBase] = a;
    }

    // Write two triangles for quad (tid.x, tid.y)
    if (tid.x + 1u < meshW && tid.y + 1u < meshH)
    {
        uint qIdx = tid.y * (meshW - 1u) + tid.x;
        uint iBase = slot * MAX_INDICES + qIdx * 6u;

        float2 uv10 = (float2(tid.x + 1u, tid.y) + 0.5) / float2(meshW, meshH);
        float2 uv01 = (float2(tid.x, tid.y + 1u) + 0.5) / float2(meshW, meshH);
        float2 uv11 = (float2(tid.x + 1u, tid.y + 1u) + 0.5) / float2(meshW, meshH);

        int2 p10 = clamp(int2(uv10 * float2(halfW, halfH)), int2(0, 0), maxHalf);
        int2 p01 = clamp(int2(uv01 * float2(halfW, halfH)), int2(0, 0), maxHalf);
        int2 p11 = clamp(int2(uv11 * float2(halfW, halfH)), int2(0, 0), maxHalf);

        float z00 = nd.w;
        float z10 = g_ndHalfBuild.Load(int3(p10, 0)).w;
        float z01 = g_ndHalfBuild.Load(int3(p01, 0)).w;
        float z11 = g_ndHalfBuild.Load(int3(p11, 0)).w;

        float minZ = min(min(z00, z10), min(z01, z11));
        float maxZ = max(max(z00, z10), max(z01, z11));
        bool validQuad = false;
        if (minZ > 0.05 && maxZ < 45000.0)
        {
            float3 w00 = worldFromUVZ(uv, z00);
            float3 w10 = worldFromUVZ(uv10, z10);
            float3 w01 = worldFromUVZ(uv01, z01);
            float3 w11 = worldFromUVZ(uv11, z11);
            if (maxZ < minZ * 1.22)
            {
                validQuad = true;
            }
            else
            {
                // Tangent-plane geometric continuity check so grazing roads and canyon walls stay solid
                float3 n00 = worldNormalFromView(nd.xyz);
                float planeErr = max(max(abs(dot(w10 - w00, n00)), abs(dot(w01 - w00, n00))), abs(dot(w11 - w00, n00)));
                float maxEdge = max(max(length(w10 - w00), length(w01 - w00)), max(length(w11 - w10), length(w11 - w01)));
                validQuad = (planeErr < max(0.45, minZ * 0.045) && maxEdge < max(8.0, minZ * 0.50) && maxZ < minZ * 2.6);
            }
            if (validQuad && g_carInfo.w > 0.5)
            {
                if (isDynamicExcluded(w00, z00) || isDynamicExcluded(w10, z10) ||
                    isDynamicExcluded(w01, z01) || isDynamicExcluded(w11, z11))
                {
                    validQuad = false;
                }
            }
        }

        if (validQuad)
        {
            uint i00 = vIdx;
            uint i10 = vIdx + 1u;
            uint i01 = vIdx + meshW;
            uint i11 = vIdx + meshW + 1u;
            g_allIndicesW[iBase + 0u] = i00;
            g_allIndicesW[iBase + 1u] = i10;
            g_allIndicesW[iBase + 2u] = i01;
            g_allIndicesW[iBase + 3u] = i10;
            g_allIndicesW[iBase + 4u] = i11;
            g_allIndicesW[iBase + 5u] = i01;
        }
        else
        {
            g_allIndicesW[iBase + 0u] = 0u;
            g_allIndicesW[iBase + 1u] = 0u;
            g_allIndicesW[iBase + 2u] = 0u;
            g_allIndicesW[iBase + 3u] = 0u;
            g_allIndicesW[iBase + 4u] = 0u;
            g_allIndicesW[iBase + 5u] = 0u;
        }
    }
}

// =================================================================================
// 2. CS_DxrTrace: true hardware DXR Tier 1.1 inline RayQuery against TLAS
// =================================================================================
struct WorldVert
{
    float3 pos;
    float  pad0;
    float3 nrm;
    float  pad1;
};

struct WorldGeoDesc
{
    uint   vtxOffset;
    uint   idxOffset;
    uint   flags;
    uint   pad;
    float4 baseAlbedo;
};

RaytracingAccelerationStructure   g_tlas         : register(t0);
Texture2D<float4>                 g_ndHalfTrace  : register(t1);
Texture2D<float4>                 g_colHalfTrace : register(t2);
StructuredBuffer<SurfAttr>        g_allAttrR     : register(t3);
StructuredBuffer<uint>            g_allIndicesR  : register(t4);
Texture2D<float4>                 g_matHalfTrace : register(t5);
StructuredBuffer<WorldLight>      g_lightListR   : register(t6);
StructuredBuffer<WorldVert>       g_worldVerts   : register(t7);
StructuredBuffer<uint>            g_worldIndices : register(t8);
StructuredBuffer<WorldGeoDesc>    g_worldGeoDesc : register(t9);
StructuredBuffer<WorldVert>       g_dynVerts     : register(t10);
StructuredBuffer<uint>            g_dynIndices   : register(t11);
Texture2D<float4>                 g_skyEnv360    : register(t12);
SamplerState                      g_skySamp      : register(s0);
RWTexture2D<float4>               g_giOut        : register(u0);
RWTexture2D<float4>               g_reflOut      : register(u1);
RWTexture2D<float4>               g_headVisOut   : register(u2);

float2 dirToEquirectUV(float3 d)
{
    d = d * rsqrt(max(dot(d, d), 1e-8));
    float u = atan2(d.x, d.z) * (1.0 / (2.0 * kPi)) + 0.5;
    float v = 0.5 - asin(clamp(d.y, -1.0, 1.0)) * (1.0 / kPi);
    return float2(frac(u), clamp(v, 0.004, 0.996));
}

float3 sampleSkyEnv360(float3 dir)
{
    if (g_rtxControl.w > 0.5)
    {
        float3 c = g_skyEnv360.SampleLevel(g_skySamp, dirToEquirectUV(dir), 0).rgb;
        return isfinite(c.x + c.y + c.z) ? clamp(c, 0.0, 12.0) : evalSkyDome(dir);
    }
    return evalSkyDome(dir);
}

float3 fetchHitRadiance(uint slot, uint primIdx, float2 bary)
{
    uint iBase = slot * MAX_INDICES + primIdx * 3u;
    uint i0 = g_allIndicesR[iBase + 0u];
    uint i1 = g_allIndicesR[iBase + 1u];
    uint i2 = g_allIndicesR[iBase + 2u];
    uint vBase = slot * MAX_VERTS;
    float w0 = saturate(1.0 - bary.x - bary.y);
    float3 r0 = g_allAttrR[vBase + i0].radianceAndZ.rgb;
    float3 r1 = g_allAttrR[vBase + i1].radianceAndZ.rgb;
    float3 r2 = g_allAttrR[vBase + i2].radianceAndZ.rgb;
    return clamp(r0 * w0 + r1 * bary.x + r2 * bary.y, 0.0, 14.0);
}

float3 fetchHitNormal(uint instId, uint primIdx, float2 bary, float3x4 o2w)
{
    float w0 = saturate(1.0 - bary.x - bary.y);
    if (instId >= 0x20000u)
    {
        uint i0 = g_dynIndices[primIdx * 3u + 0u];
        uint i1 = g_dynIndices[primIdx * 3u + 1u];
        uint i2 = g_dynIndices[primIdx * 3u + 2u];
        float3 n = g_dynVerts[i0].nrm * w0 + g_dynVerts[i1].nrm * bary.x + g_dynVerts[i2].nrm * bary.y;
        return n * rsqrt(max(dot(n, n), 1e-8));
    }
    if (instId >= 0x10000u)
    {
        WorldGeoDesc gd = g_worldGeoDesc[instId - 0x10000u];
        uint i0 = g_worldIndices[gd.idxOffset + primIdx * 3u + 0u];
        uint i1 = g_worldIndices[gd.idxOffset + primIdx * 3u + 1u];
        uint i2 = g_worldIndices[gd.idxOffset + primIdx * 3u + 2u];
        float3 ln = g_worldVerts[gd.vtxOffset + i0].nrm * w0 +
                    g_worldVerts[gd.vtxOffset + i1].nrm * bary.x +
                    g_worldVerts[gd.vtxOffset + i2].nrm * bary.y;
        float3 wn = mul((float3x3)o2w, ln);
        return wn * rsqrt(max(dot(wn, wn), 1e-8));
    }
    uint iBase = instId * MAX_INDICES + primIdx * 3u;
    uint i0 = g_allIndicesR[iBase + 0u];
    uint i1 = g_allIndicesR[iBase + 1u];
    uint i2 = g_allIndicesR[iBase + 2u];
    uint vBase = instId * MAX_VERTS;
    float3 n0 = g_allAttrR[vBase + i0].normalAndValid.xyz;
    float3 n1 = g_allAttrR[vBase + i1].normalAndValid.xyz;
    float3 n2 = g_allAttrR[vBase + i2].normalAndValid.xyz;
    float3 n = n0 * w0 + n1 * bary.x + n2 * bary.y;
    return n * rsqrt(max(dot(n, n), 1e-8));
}

float3 shadeRayHit(uint instId, uint primIdx, float2 bary, float hitT,
                   float3 rayOrigin, float3 rayDir, float3x4 o2w,
                   uint halfW, uint halfH, uint traceMask, bool allowShadowRay, int quality)
{
    if (instId < 0x10000u)
    {
        return fetchHitRadiance(instId, primIdx, bary);
    }

    float3 hitPos = rayOrigin + rayDir * hitT;
    float3 hNrm = fetchHitNormal(instId, primIdx, bary, o2w);
    if (dot(hNrm, rayDir) > 0.0) hNrm = -hNrm;

    float3 sDir = g_sunWorld.xyz * rsqrt(max(dot(g_sunWorld.xyz, g_sunWorld.xyz), 1e-6));
    float ndl = saturate(dot(hNrm, sDir));
    bool hasBh = (g_bhParams.x > 0.01 && g_sunWorld.w > 0.05);
    float tScale = clamp(g_skyColor.w, 0.45, 1.85);
    float3 bhRad = hasBh ? (float3(1.0, 0.80, 0.56) * (g_bhParams.x * tScale * 1.05)) : 0.0;

    // If hit point is currently on-screen and depth matches G-buffer, reuse live HDR radiance (+ BH bounce)!
    float3 vd = worldToViewDir(hitPos - camWorld());
    if (vd.z > 0.10)
    {
        float2 puv = ndcToUV(float2(vd.x * g_proj.x / vd.z + g_proj.z,
                                    vd.y * g_proj.y / vd.z + g_proj.w));
        if (all(puv >= 0.01) && all(puv <= 0.99))
        {
            int2 maxHalf = int2(max((int)halfW - 1, 0), max((int)halfH - 1, 0));
            int2 spx = clamp(int2(puv * float2(halfW, halfH)), int2(0, 0), maxHalf);
            float gz = g_ndHalfTrace.Load(int3(spx, 0)).w;
            if (gz > 0.05 && gz < kSkyZ && abs(gz - vd.z) <= max(0.45, vd.z * 0.08))
            {
                float3 liveC = g_colHalfTrace.Load(int3(spx, 0)).rgb;
                if (hasBh) liveC += float3(0.36, 0.36, 0.36) * bhRad * (ndl * 0.65);
                return clamp(liveC, 0.0, 14.0);
            }
        }
    }

    // Off-screen / behind-camera hit: shade analytically using real prototype linear albedo + live sun/BH/sky
    float3 albedo = (instId >= 0x20000u) ? float3(0.42, 0.42, 0.46)
                                         : g_worldGeoDesc[instId - 0x10000u].baseAlbedo.rgb;
    float night = saturate(g_carUpAndNight.w);
    float dayVis = lerp(1.0, 0.06, night) * lerp(0.18, 1.0, saturate(g_sunWorld.w));

    float sunVis = 1.0;
    (void)allowShadowRay; (void)quality; (void)traceMask;
    float3 baseHemi = g_skyColor.rgb * 0.58 * dayVis + float3(0.05, 0.06, 0.08) * dayVis;
    float3 skyHemi = sampleSkyEnv360(hNrm) * 0.55;
    float3 hemi = lerp(float3(0.014, 0.020, 0.036),
                       lerp(baseHemi, skyHemi, (g_rtxControl.w > 0.5) ? 0.65 : 0.0),
                       0.5 + 0.5 * hNrm.y);
    float3 sun = hasBh ? (bhRad * ndl) : (g_sunColor.rgb * (ndl * sunVis * g_sunWorld.w * (1.0 - night) * 1.05));
    float styleRich = (g_rtxStyle2.w > 0.5) ? lerp(0.92, 1.18, saturate(hNrm.y * 0.5 + 0.5)) : 1.0;
    return clamp(albedo * (hemi + sun * styleRich) * max(g_skyColor.w * 0.45, 0.35), 0.0, 12.0);
}

float3 shadeRayHitRefl(uint instId, uint primIdx, float2 bary, float hitT,
                       float3 rayOrigin, float3 rayDir, float3x4 o2w,
                       uint reflW, uint reflH, bool isCarPx,
                       Texture2D<float4> texNdRefl, Texture2D<float4> texColRefl)
{
    if (instId < 0x10000u)
    {
        return fetchHitRadiance(instId, primIdx, bary);
    }

    float3 hitPos = rayOrigin + rayDir * hitT;
    float3 hNrm = fetchHitNormal(instId, primIdx, bary, o2w);
    if (dot(hNrm, rayDir) > 0.0) hNrm = -hNrm;

    float3 sDir = g_sunWorld.xyz * rsqrt(max(dot(g_sunWorld.xyz, g_sunWorld.xyz), 1e-6));
    float ndl = saturate(dot(hNrm, sDir));
    bool hasBh = (g_bhParams.x > 0.01 && g_sunWorld.w > 0.05);
    float tScale = clamp(g_skyColor.w, 0.45, 1.85);
    float3 bhRad = hasBh ? (float3(1.0, 0.80, 0.56) * (g_bhParams.x * tScale * 1.05)) : 0.0;

    // On-screen hit: bilinear sample live HDR radiance from reflection-res color buffer (crisp textured reflections!)
    float3 vd = worldToViewDir(hitPos - camWorld());
    if (vd.z > 0.10)
    {
        float2 puv = ndcToUV(float2(vd.x * g_proj.x / vd.z + g_proj.z,
                                    vd.y * g_proj.y / vd.z + g_proj.w));
        if (all(puv >= 0.01) && all(puv <= 0.99))
        {
            int2 maxRefl = int2(max((int)reflW - 1, 0), max((int)reflH - 1, 0));
            int2 spx = clamp(int2(puv * float2(reflW, reflH)), int2(0, 0), maxRefl);
            float gz = texNdRefl.Load(int3(spx, 0)).w;
            if (gz > 0.05 && gz < kSkyZ && abs(gz - vd.z) <= max(0.45, vd.z * 0.08))
            {
                float3 liveC = texColRefl.SampleLevel(g_skySamp, puv, 0).rgb;
                if (hasBh) liveC += float3(0.36, 0.36, 0.36) * bhRad * (ndl * 0.65);
                return clamp(liveC, 0.0, 14.0);
            }
        }
    }

    // Off-screen / behind-camera hit: analytic shading blended toward 360° sky env to eliminate flat untextured triangle blobs
    float3 albedo = (instId >= 0x20000u) ? float3(0.42, 0.42, 0.46)
                                         : g_worldGeoDesc[instId - 0x10000u].baseAlbedo.rgb;
    float night = saturate(g_carUpAndNight.w);
    float dayVis = lerp(1.0, 0.06, night) * lerp(0.18, 1.0, saturate(g_sunWorld.w));
    float3 baseHemi = g_skyColor.rgb * 0.58 * dayVis + float3(0.05, 0.06, 0.08) * dayVis;
    float3 skyHemi = sampleSkyEnv360(hNrm) * 0.55;
    float3 hemi = lerp(float3(0.014, 0.020, 0.036),
                       lerp(baseHemi, skyHemi, (g_rtxControl.w > 0.5) ? 0.65 : 0.0),
                       0.5 + 0.5 * hNrm.y);
    float3 sun = hasBh ? (bhRad * ndl) : (g_sunColor.rgb * (ndl * g_sunWorld.w * (1.0 - night) * 1.05));
    float styleRich = (g_rtxStyle2.w > 0.5) ? lerp(0.92, 1.18, saturate(hNrm.y * 0.5 + 0.5)) : 1.0;
    float3 analytic = albedo * (hemi + sun * styleRich) * max(g_skyColor.w * 0.45, 0.35);

    float skyFade = smoothstep(5.0, 18.0, hitT) * (isCarPx ? 0.68 : 0.48);
    if (isCarPx) skyFade = max(skyFade, 0.22);
    float3 envCol = sampleSkyEnv360(rayDir);
    float horizTint = lerp(0.58, 1.0, smoothstep(-0.15, 0.20, rayDir.y));
    return clamp(lerp(analytic, envCol * horizTint, skyFade), 0.0, 12.0);
}

float3 evalLocalLightSpec(float3 n, float3 viewDir, float3 lDir, float roughness, float envRefl,
                          bool isCarPx, float clearcoat, float lightRad)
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

    if (isCarPx && clearcoat > 0.01 && roughness < 0.42)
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

float3 evalEnv(float3 dir, uint halfW, uint halfH)
{
    (void)halfW; (void)halfH;
    return sampleSkyEnv360(dir);
}

bool isNearCarBody(float3 wPos, bool isCarPx)
{
    if (isCarPx) return true;
    if (g_bhParams.z <= 0.5) return false;
    float3 dCar = wPos - g_carInfo.xyz;
    float upDist = dot(dCar, g_carUpAndNight.xyz);
    float horiz2 = max(dot(dCar, dCar) - upDist * upDist, 0.0);
    return (horiz2 < 10.24 && upDist > 0.16 && upDist < 2.2);
}

[numthreads(8, 8, 1)]
void CS_DxrTrace(uint3 tid : SV_DispatchThreadID)
{
    uint halfW = (uint)g_halfParams.x;
    uint halfH = (uint)g_halfParams.y;
    if (tid.x >= halfW || tid.y >= halfH) return;

    float4 nd = g_ndHalfTrace.Load(int3(tid.xy, 0));
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        g_giOut[tid.xy] = float4(0.0, 0.0, 0.0, 1.0);
        g_reflOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        g_headVisOut[tid.xy] = float4(1.0, 1.0, 1.0, 0.0);
        return;
    }

    float2 uv = (float2(tid.xy) + 0.5) * g_halfParams.zw;
    float3 wPos = worldFromUVZ(uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 viewDir = normalize(wPos - camWorld());
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;

    bool real3d = (g_worldFlags.x > 0.5);
    uint shadowGiMask     = real3d ? 0x0Du : 0x0Fu; // solid (0x01) + fallback (0x02) + car (0x04) + cutout foliage (0x08)
    uint staticShadowMask = real3d ? 0x09u : 0x0Bu; // solid (0x01) + fallback (0x02) + cutout foliage (0x08), NO car
    uint solidGiMask      = real3d ? 0x05u : 0x07u; // solid (0x01) + fallback (0x02) + car (0x04), NO cutout (0x08)
    uint solidReflMask    = real3d ? 0x01u : 0x03u; // solid static world ONLY (NO car, NO sawtooth leaf cards!)
    uint worldReflMask    = real3d ? 0x05u : 0x07u; // solid static world + live car (NO sawtooth leaf cards!)
    float pixelStep = nd.w * (2.0 / max(g_meshParams.y, 64.0));
    float biasN = real3d ? clamp(max(pixelStep * 0.20, 0.015), 0.015, 0.12)
                         : clamp(max(pixelStep * 0.65, 0.06), 0.06, 0.55);
    float3 origin = wPos + wNrm * biasN - viewDir * clamp(pixelStep * (real3d ? 0.10 : 0.35), 0.010, 0.18);
    float tMinTrace = real3d ? clamp(pixelStep * 0.22, 0.02, 0.12)
                             : clamp(pixelStep * 0.85, 0.10, 0.75);
    float tMinAo    = real3d ? clamp(pixelStep * 0.18, 0.015, 0.08)
                             : clamp(pixelStep * 0.50, 0.07, 0.35);

    float maxRange = max(g_rtxParams.w, 16.0);
    int quality = (int)round(g_rtxControl.x);
    float frame = g_rtxControl.y;

    float3 tangent, bitangent;
    buildOrthonormalBasis(wNrm, tangent, bitangent);

    float baseIgn  = ign(float2(tid.xy), frame);
    float baseIgn2 = ign(float2(tid.xy) + float2(17.0, 31.0), frame + 7.0);

    // Load material early so car-attached taillights skip the car body
    float4 mat = g_matHalfTrace.Load(int3(tid.xy, 0));
    float envRefl = mat.r;
    float matRough = clamp(mat.g, 0.03, 0.98);
    bool isCarPx = (mat.a > 0.5);

    int2 maxHalfCoord = int2(max((int)halfW - 1, 0), max((int)halfH - 1, 0));
    int discCnt = 0;
    int skyNbrCnt = 0;
    if (!isCarPx)
    {
        float3 nCenterH = nd.xyz * rsqrt(max(dot(nd.xyz, nd.xyz), 1e-8));
        static const int2 kCard4[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        [unroll] for (int ci = 0; ci < 4; ++ci)
        {
            int2 np = clamp(int2(tid.xy) + kCard4[ci], int2(0, 0), maxHalfCoord);
            float4 ndN = g_ndHalfTrace.Load(int3(np, 0));
            if (ndN.w >= kSkyZ || ndN.w <= 0.05)
            {
                ++discCnt;
                ++skyNbrCnt;
            }
            else
            {
                float3 nNbr = ndN.xyz * rsqrt(max(dot(ndN.xyz, ndN.xyz), 1e-8));
                if (abs(ndN.w - nd.w) > max(nd.w * 0.20, 0.75) || dot(nNbr, nCenterH) < 0.45)
                {
                    ++discCnt;
                }
            }
        }
    }
    bool isThinFeature = (!isCarPx) && (discCnt >= 2 || (discCnt >= 1 && skyNbrCnt >= 1));

    // 1. Hardware RT Sun/BlackHole Shadow + short grounded contact AO + dynamic car hit tag
    float sunVis = 1.0;
    float aoVis = 1.0;
    float isDynHit = 0.0;
    float3 sBase = g_sunWorld.xyz * rsqrt(max(dot(g_sunWorld.xyz, g_sunWorld.xyz), 1e-6));
    if (g_rtxParams.z > 0.01)
    {
        if (g_sunWorld.w > 0.05 && dot(wNrm, sBase) > -0.10)
        {
            // Ray 1: deterministic center ray so static world & thin foliage shadows never flicker
            float sunTMax = clamp(maxRange, 48.0, 140.0);
            uint sunMask = isThinFeature ? solidGiMask : shadowGiMask;
            RayDesc sRay1;
            sRay1.Origin = origin;
            sRay1.Direction = sBase;
            sRay1.TMin = tMinTrace;
            sRay1.TMax = sunTMax;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> sq1;
            sq1.TraceRayInline(g_tlas, RAY_FLAG_NONE, sunMask, sRay1);
            while (sq1.Proceed()) {}
            float vis1 = 1.0;
            if (sq1.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                uint hInst = sq1.CommittedInstanceID();
                if (hInst == 0x20000u)
                {
                    isDynHit = 1.0;
                    vis1 = 0.0;
                }
                else if (hInst >= 0x10000u && hInst < 0x20000u && (g_worldGeoDesc[hInst - 0x10000u].flags & 8u) != 0u)
                {
                    // Cutout foliage cards cast soft dappled shade instead of self-shadowing billboard faces
                    vis1 = (sq1.CommittedRayT() < 1.35) ? 0.85 : 0.48;
                }
                else
                {
                    vis1 = 0.0;
                }
            }

            // Ray 2: small-jitter penumbra ray for smooth shadow edges without foliage boil
            if (!isThinFeature && (quality >= 1 || isDynHit > 0.5))
            {
                float2 sXi = frac(float2(baseIgn, baseIgn2) + r2Seq(frame + 1.0));
                float3 st, sb;
                buildOrthonormalBasis(sBase, st, sb);
                float a = sXi.x * 2.0 * kPi;
                float rad = 0.0085 * sqrt(sXi.y);
                float3 jitter = (st * cos(a) + sb * sin(a)) * rad;
                RayDesc sRay2;
                sRay2.Origin = origin;
                sRay2.Direction = normalize(sBase + jitter);
                sRay2.TMin = tMinTrace;
                sRay2.TMax = clamp(maxRange, 40.0, 110.0);
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> sq2;
                sq2.TraceRayInline(g_tlas, RAY_FLAG_NONE, sunMask, sRay2);
                while (sq2.Proceed()) {}
                float vis2 = 1.0;
                if (sq2.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
                {
                    uint hInst2 = sq2.CommittedInstanceID();
                    if (hInst2 == 0x20000u)
                    {
                        isDynHit = 1.0;
                        vis2 = 0.0;
                    }
                    else if (hInst2 >= 0x10000u && hInst2 < 0x20000u && (g_worldGeoDesc[hInst2 - 0x10000u].flags & 8u) != 0u)
                    {
                        vis2 = (sq2.CommittedRayT() < 1.35) ? 0.85 : 0.48;
                    }
                    else
                    {
                        vis2 = 0.0;
                    }
                }
                sunVis = vis1 * 0.55 + vis2 * 0.45;
            }
            else
            {
                sunVis = vis1;
            }
        }
        if (nd.w < 24.0)
        {
            if (isThinFeature)
            {
                aoVis = 0.84;
            }
            else
            {
                float2 aXi = frac(float2(baseIgn, baseIgn2) + r2Seq(frame * 2.0 + 13.0));
                float phi = aXi.x * 2.0 * kPi;
                float cosT = sqrt(saturate(aXi.y));
                float sinT = sqrt(saturate(1.0 - aXi.y));
                RayDesc aRay;
                aRay.Origin = origin;
                aRay.Direction = normalize(tangent * (cos(phi) * sinT) + bitangent * (sin(phi) * sinT) + wNrm * cosT);
                aRay.TMin = tMinAo;
                aRay.TMax = 2.2;
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> aq;
                uint aoMask = isCarPx ? (real3d ? 0x01u : 0x03u) : solidGiMask;
                aq.TraceRayInline(g_tlas, RAY_FLAG_NONE, aoMask, aRay);
                while (aq.Proceed()) {}
                if (aq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
                {
                    uint hInst = aq.CommittedInstanceID();
                    if (hInst >= 0x10000u && hInst < 0x20000u && (g_worldGeoDesc[hInst - 0x10000u].flags & 8u) != 0u)
                    {
                        aoVis = 0.68;
                    }
                    else
                    {
                        aoVis = 0.0;
                    }
                    if (hInst == 0x20000u) isDynHit = 1.0;
                }
            }
        }
    }

    // 2. Direct 3D World Lights (1 RIS ray max on all quality levels) + 1-ray Diffuse GI
    float3 giRad = 0.0;
    float3 localSpecAcc = 0.0;
    bool wantLocalSpec = (g_rtxStyle.z > 0.01);
    if (g_rtxParams.x > 0.01)
    {
        int lightCount = clamp((int)round(g_worldFlags.w), 0, 64);
        if (lightCount > 0)
        {
            float uPick = frac(baseIgn + r2Seq(frame * 2.0 + 1.0).x);
            float totalW = 0.0;
            float selW = 0.0;
            int selIdx = -1;
            float3 selToL = 0.0;
            float selDist = 0.0;
            float selR2 = 0.0;
            float selNdotL = 0.0;
            float selReach = 0.0;
            float selCone = 0.0;

            float3 carDirect = 0.0;
            float  bestCarW = 0.0;
            int    bestCarIdx = -1;
            float3 bestCarDir = 0.0;
            float  bestCarDist = 0.0;
            float  bestCarRad = 0.0;
            float3 bestCarContrib = 0.0;
            float3 bestCarSpec = 0.0;

            [loop] for (int li = 0; li < lightCount; ++li)
            {
                WorldLight L = g_lightListR[li];
                if (L.colorAndRange.w <= 0.1) continue;
                bool isCarLight = (L.posAndRadius.w < 0.0);
                if (isCarLight && isCarPx) continue;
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
                    // Deterministic sum over all car-attached lights eliminates stochastic taillight/turbo flicker
                    float att = cone * reach / (dist2 + r2 + 0.35);
                    float3 c = L.colorAndRange.rgb * att * ndl * 0.85;
                    carDirect += c;
                    float3 cs = 0.0;
                    if (wantLocalSpec)
                    {
                        float3 spL = evalLocalLightSpec(wNrm, viewDir, lDir, matRough, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                        cs = L.colorAndRange.rgb * att * spL * 1.15;
                        localSpecAcc += cs;
                    }
                    if (w > bestCarW)
                    {
                        bestCarW = w;
                        bestCarIdx = li;
                        bestCarDir = lDir;
                        bestCarDist = dist;
                        bestCarRad = lightRad;
                        bestCarContrib = c;
                        bestCarSpec = cs;
                    }
                    continue;
                }

                totalW += w;
                float uStep = frac(uPick * 17.31 + (float)li * 0.61803399);
                if (uStep * totalW < w || selIdx < 0)
                {
                    selIdx = li;
                    selW = w;
                    selToL = lDir;
                    selDist = dist;
                    selR2 = r2;
                    selNdotL = ndl;
                    selReach = reach;
                    selCone = cone;
                }
            }

            if (bestCarIdx >= 0 && bestCarDist > 1.8 && bestCarDist > tMinTrace + 0.1)
            {
                RayDesc cRay;
                cRay.Origin = origin;
                cRay.Direction = bestCarDir;
                cRay.TMin = tMinTrace;
                cRay.TMax = max(bestCarDist - bestCarRad * 0.65 - 0.18, tMinTrace + 0.05);
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> cq;
                cq.TraceRayInline(g_tlas, RAY_FLAG_NONE, staticShadowMask, cRay);
                while (cq.Proceed()) {}
                if (cq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
                {
                    carDirect = max(carDirect - bestCarContrib, 0.0);
                    localSpecAcc = max(localSpecAcc - bestCarSpec, 0.0);
                }
            }
            giRad += min(carDirect, 6.0);

            if (selIdx >= 0 && selNdotL > 0.01 && selDist > tMinTrace + 0.1)
            {
                WorldLight L = g_lightListR[selIdx];
                float lightRad = abs(L.posAndRadius.w);
                RayDesc lRay;
                lRay.Origin = origin;
                lRay.Direction = selToL;
                lRay.TMin = tMinTrace;
                lRay.TMax = max(selDist - lightRad * 0.75 - 0.30, tMinTrace + 0.05);
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> lq;
                lq.TraceRayInline(g_tlas, RAY_FLAG_NONE, solidGiMask, lRay);
                while (lq.Proceed()) {}
                if (lq.CommittedStatus() == COMMITTED_NOTHING)
                {
                    float risGain = min(totalW / max(selW, 1e-4), 4.0);
                    float invAtt = risGain * selCone * selReach / (selDist * selDist + selR2 + 0.45);
                    float3 contrib = L.colorAndRange.rgb * invAtt * selNdotL * 0.82;
                    float cLum = luma3(contrib);
                    float compLum = cLum / (1.0 + cLum * 0.50);
                    giRad += contrib * (compLum / max(cLum, 1e-4));
                    if (wantLocalSpec)
                    {
                        float3 spW = evalLocalLightSpec(wNrm, viewDir, selToL, matRough, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                        float3 specC = L.colorAndRange.rgb * invAtt * spW * 1.35;
                        float sLum = luma3(specC);
                        localSpecAcc += specC * ((sLum / (1.0 + sLum * 0.45)) / max(sLum, 1e-4));
                    }
                }
            }
        }

        float giMaxRange = min(maxRange, (quality == 0) ? 18.0 : ((quality == 1) ? 26.0 : 36.0));
        float2 xi = isThinFeature
            ? float2(ign(float2(tid.xy), 0.0), ign(float2(tid.xy) + float2(17.0, 31.0), 0.0))
            : frac(float2(baseIgn, baseIgn2) + r2Seq(frame * 4.0 + 3.0));
        float phi = xi.x * 2.0 * kPi;
        float v = saturate(xi.y);
        float cosT = sqrt(v);
        float sinT = sqrt(saturate(1.0 - v));
        RayDesc gRay;
        gRay.Origin = origin;
        gRay.Direction = normalize(tangent * (cos(phi) * sinT) + bitangent * (sin(phi) * sinT) + wNrm * cosT);
        gRay.TMin = tMinTrace;
        gRay.TMax = giMaxRange;
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> gq;
        gq.TraceRayInline(g_tlas, RAY_FLAG_NONE, solidGiMask, gRay);
        while (gq.Proceed()) {}
        if (gq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            float3 hc = shadeRayHit(gq.CommittedInstanceID(), gq.CommittedPrimitiveIndex(),
                                    gq.CommittedTriangleBarycentrics(), gq.CommittedRayT(),
                                    gRay.Origin, gRay.Direction, gq.CommittedObjectToWorld3x4(),
                                    halfW, halfH, solidGiMask, false, quality);
            float hLum = luma3(hc);
            float compressedLum = hLum / (1.0 + hLum * 0.55);
            float3 softBounce = hc * (compressedLum / max(hLum, 1e-4));
            giRad += softBounce * 1.95;
        }
        else if (g_rtxControl.w > 0.5)
        {
            float night = saturate(g_carUpAndNight.w);
            float3 skyGi = sampleSkyEnv360(gRay.Direction);
            float sLum = luma3(skyGi);
            float skyCap = lerp(0.55, 1.80, night);
            float skyScale = lerp(0.06, 0.34, night);
            float cLum = min(sLum, skyCap);
            giRad += skyGi * (cLum / max(sLum, 1e-4)) * skyScale;
        }
    }

    // 3. True GGX Roughness-Driven Hardware RT Reflections (skipped when CS_DxrTraceRefl handles Medium/High)
    float3 reflRad = 0.0;
    float reflConf = 0.0;
    if (g_reflControl.x < 0.5)
    {
        if (g_rtxParams.y > 0.01 && !(!isCarPx && envRefl < 0.035 && matRough > 0.42) && !(envRefl < 0.03 && matRough > 0.56))
        {
            if (nd.w > 55.0 && matRough > 0.48)
            {
                reflRad = (envRefl > 0.08) ? evalEnv(reflect(viewDir, wNrm), halfW, halfH) : 0.0;
                reflConf = (envRefl > 0.08) ? 0.75 : 0.0;
            }
            else
            {
                bool nearCar = isNearCarBody(wPos, isCarPx);
                uint reflMask = nearCar ? solidReflMask : worldReflMask;
                float reflMaxRange = min(maxRange, (quality == 0) ? 32.0 : ((quality == 1) ? 52.0 : 72.0));
                float3 mirrorDir = reflect(viewDir, wNrm);
                float3 rDir = mirrorDir;
                if (matRough >= 0.14)
                {
                    float2 xi = frac(float2(baseIgn, baseIgn2) + r2Seq(frame * 2.0 + 9.0));
                    float3 H = sampleGGX(wNrm, matRough, xi.x, xi.y * 0.88);
                    float3 ggxDir = reflect(viewDir, H);
                    if (dot(ggxDir, wNrm) > 0.01)
                    {
                        rDir = normalize(lerp(mirrorDir, ggxDir, smoothstep(0.14, 0.22, matRough)));
                    }
                }
                rDir = rDir * rsqrt(max(dot(rDir, rDir), 1e-8));
                RayDesc rRay;
                rRay.Origin = origin;
                rRay.Direction = rDir;
                rRay.TMin = tMinTrace;
                rRay.TMax = reflMaxRange;
                RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> rq;
                rq.TraceRayInline(g_tlas, RAY_FLAG_NONE, reflMask, rRay);
                while (rq.Proceed()) {}
                if (rq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
                {
                    reflRad = shadeRayHitRefl(rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                              rq.CommittedTriangleBarycentrics(), rq.CommittedRayT(),
                                              rRay.Origin, rRay.Direction, rq.CommittedObjectToWorld3x4(),
                                              halfW, halfH, isCarPx, g_ndHalfTrace, g_colHalfTrace);
                    float maxReflLum = lerp(8.0, 1.8, smoothstep(0.06, 0.45, matRough));
                    float rLum = luma3(reflRad);
                    if (rLum > maxReflLum) reflRad *= (maxReflLum / rLum);
                    reflConf = 1.0;
                }
                else
                {
                    reflRad = evalEnv(rRay.Direction, halfW, halfH);
                    reflConf = 0.92;
                }
            }
        }
        if (wantLocalSpec && luma3(localSpecAcc) > 1e-4)
        {
            float3 lsAdd = min(localSpecAcc * g_rtxStyle.z, 8.0);
            reflRad += lsAdd;
            reflConf = max(reflConf, saturate(luma3(lsAdd) * 2.5));
        }
    }

    // 4. Hardware RT-Shadowed Car Headlights (1 alternating ray/px, static world ONLY!)
    float headVis = 1.0;
    if (g_headlight1.w > 0.01)
    {
        float3 lampL = g_headlight0.xyz;
        float3 lampR = g_headlight1.xyz;
        float3 lampMid = 0.5 * (lampL + lampR);
        float3 toPt = wPos - lampMid;
        float distMid = length(toPt);
        if (distMid > 1.8 && distMid < g_headlight0.w * 1.05 &&
            dot(toPt / distMid, g_headlight2.xyz) > (g_headlight2.w - 0.10))
        {
            float3 targetLamp = (baseIgn > 0.5) ? lampL : lampR;
            float3 dL = targetLamp - origin;
            float lenL = length(dL);
            if (lenL > 1.35)
            {
                RayDesc hRay;
                hRay.Origin = origin;
                hRay.Direction = dL / lenL;
                hRay.TMin = tMinAo;
                hRay.TMax = lenL - 1.15;
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> hq;
                hq.TraceRayInline(g_tlas, RAY_FLAG_NONE, staticShadowMask, hRay);
                while (hq.Proceed()) {}
                if (hq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) headVis = 0.0;
            }
        }
    }

    g_giOut[tid.xy] = float4(clamp(giRad, 0.0, 12.0), aoVis);
    g_reflOut[tid.xy] = float4(clamp(reflRad, 0.0, 14.0), reflConf);
    g_headVisOut[tid.xy] = float4(headVis, sunVis, aoVis, isDynHit);
}

// =================================================================================
// 3. CS_DxrTraceRefl: High-res (1280p / 1920p native) deterministic-mirror + GGX DXR Reflections
//    Same SRV layout as rsTrace (t0=TLAS, t1=ndRefl, t2=colRefl, t3..t4=allAttr/Indices, t5=matRefl,
//    t6=lights, t7..t11=world/dyn mesh, t12=skyEnv360), u0=reflHiOut.
// =================================================================================
Texture2D<float4>   g_ndReflTrace  : register(t1);
Texture2D<float4>   g_colReflTrace : register(t2);
Texture2D<float4>   g_matReflTrace : register(t5);
RWTexture2D<float4> g_reflHiOut    : register(u0);

[numthreads(8, 8, 1)]
void CS_DxrTraceRefl(uint3 tid : SV_DispatchThreadID)
{
    uint reflW = (uint)g_reflParams.x;
    uint reflH = (uint)g_reflParams.y;
    if (tid.x >= reflW || tid.y >= reflH) return;

    float4 nd = g_ndReflTrace.Load(int3(tid.xy, 0));
    if (nd.w >= kSkyZ || nd.w <= 0.05)
    {
        g_reflHiOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 mat = g_matReflTrace.Load(int3(tid.xy, 0));
    float envRefl = mat.r;
    float matRough = clamp(mat.g, 0.03, 0.98);
    bool isCarPx = (mat.a > 0.5);
    bool skipRefl = (g_rtxParams.y <= 0.01) ||
                    (!isCarPx && envRefl < 0.035 && matRough > 0.50) ||
                    (envRefl < 0.025 && matRough > 0.58);
    if (skipRefl)
    {
        g_reflHiOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float2 uv = (float2(tid.xy) + 0.5) * g_reflParams.zw;
    float3 wPos = worldFromUVZ(uv, nd.w);
    float3 wNrm = worldNormalFromView(nd.xyz);
    float3 viewDir = normalize(wPos - camWorld());
    if (dot(wNrm, viewDir) > 0.0) wNrm = -wNrm;

    bool real3d = (g_worldFlags.x > 0.5);
    uint shadowGiMask     = real3d ? 0x0Du : 0x0Fu;
    uint staticShadowMask = real3d ? 0x09u : 0x0Bu;
    uint solidReflMask    = real3d ? 0x01u : 0x03u;
    uint worldReflMask    = real3d ? 0x05u : 0x07u;
    bool nearCar = isNearCarBody(wPos, isCarPx);
    uint reflMask = nearCar ? solidReflMask : worldReflMask; // Zero car self-hit & sawtooth foliage cards; roads still reflect live 3D car!
    float pixelStep = nd.w * (2.0 / max(g_reflParams.y, 128.0));
    float biasN = real3d ? clamp(max(pixelStep * 0.25, 0.015), 0.015, 0.12)
                         : clamp(max(pixelStep * 0.65, 0.06), 0.06, 0.55);
    float3 origin = wPos + wNrm * biasN - viewDir * clamp(pixelStep * (real3d ? 0.12 : 0.35), 0.010, 0.18);
    float tMinTrace = real3d ? clamp(pixelStep * 0.28, 0.02, 0.12)
                             : clamp(pixelStep * 0.85, 0.10, 0.75);
    float maxRange = max(g_rtxParams.w, 16.0);
    int quality = (int)round(g_rtxControl.x);
    float frame = g_rtxControl.y;

    float3 reflRad = 0.0;
    float reflConf = 0.0;
    if (g_rtxParams.y > 0.01)
    {
        if (nd.w > 55.0 && matRough > 0.48)
        {
            reflRad = (envRefl > 0.08) ? sampleSkyEnv360(reflect(viewDir, wNrm)) : 0.0;
            reflConf = (envRefl > 0.08) ? 0.75 : 0.0;
        }
        else
        {
            float reflMaxRange = min(maxRange, (quality == 0) ? 32.0 : ((quality == 1) ? 52.0 : 72.0));
            float3 mirrorDir = reflect(viewDir, wNrm);
            float3 rDir = mirrorDir;
            if (matRough >= 0.14)
            {
                float baseIgn  = ign(float2(tid.xy), frame);
                float baseIgn2 = ign(float2(tid.xy) + float2(17.0, 31.0), frame + 7.0);
                float2 xi = frac(float2(baseIgn, baseIgn2) + r2Seq(frame * 2.0 + 9.0));
                float3 H = sampleGGX(wNrm, matRough, xi.x, xi.y * 0.88);
                float3 ggxDir = reflect(viewDir, H);
                if (dot(ggxDir, wNrm) > 0.01)
                {
                    rDir = normalize(lerp(mirrorDir, ggxDir, smoothstep(0.14, 0.22, matRough)));
                }
            }
            rDir = rDir * rsqrt(max(dot(rDir, rDir), 1e-8));
            RayDesc rRay;
            rRay.Origin = origin;
            rRay.Direction = rDir;
            rRay.TMin = tMinTrace;
            rRay.TMax = reflMaxRange;
            RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> rq;
            rq.TraceRayInline(g_tlas, RAY_FLAG_NONE, reflMask, rRay);
            while (rq.Proceed()) {}
            if (rq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                reflRad = shadeRayHitRefl(rq.CommittedInstanceID(), rq.CommittedPrimitiveIndex(),
                                          rq.CommittedTriangleBarycentrics(), rq.CommittedRayT(),
                                          rRay.Origin, rRay.Direction, rq.CommittedObjectToWorld3x4(),
                                          reflW, reflH, isCarPx, g_ndReflTrace, g_colReflTrace);
                float maxReflLum = lerp(8.0, 1.8, smoothstep(0.06, 0.45, matRough));
                float rLum = luma3(reflRad);
                if (rLum > maxReflLum) reflRad *= (maxReflLum / rLum);
                reflConf = 1.0;
            }
            else
            {
                reflRad = sampleSkyEnv360(rRay.Direction);
                reflConf = 0.92;
            }
        }
    }

    // High-res RT-shadowed local-light GGX specular (deterministic car lights + best world light)
    bool wantLocalSpec = (g_rtxStyle.z > 0.01);
    int lightCount = clamp((int)round(g_worldFlags.w), 0, 64);
    if (wantLocalSpec && lightCount > 0)
    {
        float3 localSpecAcc = 0.0;
        float bestCarW = 0.0;
        int bestCarIdx = -1;
        float3 bestCarDir = 0.0;
        float bestCarDist = 0.0, bestCarRad = 0.0;
        float3 bestCarSpec = 0.0;

        float bestWorldW = 0.0;
        int bestWorldIdx = -1;
        float3 bestWorldDir = 0.0;
        float bestWorldDist = 0.0, bestWorldRad = 0.0, bestWorldR2 = 0.0, bestWorldReach = 0.0, bestWorldCone = 0.0;

        [loop] for (int li = 0; li < lightCount; ++li)
        {
            WorldLight L = g_lightListR[li];
            if (L.colorAndRange.w <= 0.1) continue;
            bool isCarLight = (L.posAndRadius.w < 0.0);
            if (isCarLight && isCarPx) continue;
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
            if (ndl <= 0.005) continue;
            float w = luma3(L.colorAndRange.rgb) * cone * reach * ndl / (dist2 + r2 + 0.35);
            if (w <= 1e-5) continue;

            if (isCarLight)
            {
                float att = cone * reach / (dist2 + r2 + 0.35);
                float3 spL = evalLocalLightSpec(wNrm, viewDir, lDir, matRough, envRefl, isCarPx, g_rtxStyle.x, lightRad);
                float3 cs = L.colorAndRange.rgb * att * spL * 1.15;
                localSpecAcc += cs;
                if (w > bestCarW)
                {
                    bestCarW = w;
                    bestCarIdx = li;
                    bestCarDir = lDir;
                    bestCarDist = dist;
                    bestCarRad = lightRad;
                    bestCarSpec = cs;
                }
                continue;
            }

            if (w > bestWorldW)
            {
                bestWorldW = w;
                bestWorldIdx = li;
                bestWorldDir = lDir;
                bestWorldDist = dist;
                bestWorldRad = lightRad;
                bestWorldR2 = r2;
                bestWorldReach = reach;
                bestWorldCone = cone;
            }
        }

        bool traceReflShadows = (g_reflControl.x >= 1.5);
        if (traceReflShadows && bestCarIdx >= 0 && bestCarDist > 1.8 && bestCarDist > tMinTrace + 0.1)
        {
            RayDesc cRay;
            cRay.Origin = origin;
            cRay.Direction = bestCarDir;
            cRay.TMin = tMinTrace;
            cRay.TMax = max(bestCarDist - bestCarRad * 0.65 - 0.18, tMinTrace + 0.05);
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> cq;
            cq.TraceRayInline(g_tlas, RAY_FLAG_NONE, staticShadowMask, cRay);
            while (cq.Proceed()) {}
            if (cq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
            {
                localSpecAcc = max(localSpecAcc - bestCarSpec, 0.0);
            }
        }

        if (bestWorldIdx >= 0 && bestWorldDist > tMinTrace + 0.1)
        {
            WorldLight L = g_lightListR[bestWorldIdx];
            bool worldLit = true;
            if (traceReflShadows)
            {
                RayDesc lRay;
                lRay.Origin = origin;
                lRay.Direction = bestWorldDir;
                lRay.TMin = tMinTrace;
                lRay.TMax = max(bestWorldDist - bestWorldRad * 0.75 - 0.30, tMinTrace + 0.05);
                RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> lq;
                lq.TraceRayInline(g_tlas, RAY_FLAG_NONE, shadowGiMask, lRay);
                while (lq.Proceed()) {}
                worldLit = (lq.CommittedStatus() == COMMITTED_NOTHING);
            }
            if (worldLit)
            {
                float invAtt = bestWorldCone * bestWorldReach / (bestWorldDist * bestWorldDist + bestWorldR2 + 0.45);
                float3 spW = evalLocalLightSpec(wNrm, viewDir, bestWorldDir, matRough, envRefl, isCarPx, g_rtxStyle.x, bestWorldRad);
                float3 specC = L.colorAndRange.rgb * invAtt * spW * (traceReflShadows ? 1.45 : 1.05);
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

    g_reflHiOut[tid.xy] = float4(clamp(reflRad, 0.0, 14.0), reflConf);
}
