#include "openxr_manager.h"
#include "d3d11_hook.h"
#include "game_hooks.h"
#include "xinput_hook.h"
#include "vr_config.h"
#include "vr_settings_ui.h"
#include "vr_cockpit_overlay.h"
#include "tmvs_bridge.h"
#include "vr_autotest.h"
#include "log.h"
#include "openxr/openxr_loader_negotiation.h"

#include <d3dcompiler.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

thread_local bool t_capturingUI = false;
thread_local ID3D11DeviceContext* t_captureCtx = nullptr;
thread_local ID3D11RenderTargetView* t_capturedGameRTV = nullptr;
std::atomic<bool> g_peekHudKeyHeld{ false };

const char* g_blitVS = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv = uv;
    return o;
}
)";

const char* g_blitPS = R"(
Texture2D srcTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer Params : register(b0) {
    float4 uvRect;    // (uMin, vMin, uSize, vSize)
    float4 vigParams; // (strength, innerRadius, outerRadius, fadeBlack)
    float4 texelInfo; // (1/srcW, 1/srcH, casStrength, unused)
};
cbuffer PassthroughMaskCB : register(b1) {
    float4 ptEnabled;      // (enabled, feather, opacity, reposHighlight)
    float4 ptTanRect;      // (tanL, tanR, tanB, tanT)
    float4 ptCenterHalfW;  // (cx, cy, cz, halfW)
    float4 ptRightHalfH;   // (rx, ry, rz, halfH)
    float4 ptUpPad;        // (ux, uy, uz, 0)
};
float4 applyPassthroughCutout(float3 rgb, float2 uv) {
    if (ptEnabled.x < 0.5f) return float4(rgb, 1.0f);
    float3 rayDir = normalize(float3(lerp(ptTanRect.x, ptTanRect.y, uv.x),
                                     lerp(ptTanRect.w, ptTanRect.z, uv.y),
                                     -1.0f));
    float3 n = normalize(cross(ptRightHalfH.xyz, ptUpPad.xyz));
    float denom = dot(rayDir, n);
    if (abs(denom) < 1e-4f) return float4(rgb, 1.0f);
    float t = dot(ptCenterHalfW.xyz, n) / denom;
    if (t <= 0.05f || t > 3.5f) return float4(rgb, 1.0f);
    float3 rel = rayDir * t - ptCenterHalfW.xyz;
    float lx = dot(rel, ptRightHalfH.xyz);
    float ly = dot(rel, ptUpPad.xyz);
    float dx = abs(lx) - ptCenterHalfW.w;
    float dy = abs(ly) - ptRightHalfH.w;
    float sd = max(dx, dy);
    float f = max(ptEnabled.y, 0.005f);
    float inside = 1.0f - smoothstep(-f, f, sd);
    float hole = inside * saturate(ptEnabled.z);
    if (ptEnabled.w > 0.5f) {
        float rim = 1.0f - smoothstep(0.0f, 0.015f, abs(sd));
        rgb = lerp(rgb, float3(0.15f, 0.92f, 1.0f), rim * 0.90f);
        hole *= (1.0f - rim * 0.85f);
    }
    float keep = saturate(1.0f - hole);
    return float4(rgb * keep, keep);
}
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 sampleUV = uvRect.xy + uv * uvRect.zw;
    float4 c = srcTex.Sample(linSamp, sampleUV);
    if (texelInfo.z > 0.001f && texelInfo.x > 0.0f && texelInfo.y > 0.0f) {
        float3 b = srcTex.Sample(linSamp, sampleUV + float2(0.0f, -texelInfo.y)).rgb;
        float3 d = srcTex.Sample(linSamp, sampleUV + float2(-texelInfo.x, 0.0f)).rgb;
        float3 e = c.rgb;
        float3 f = srcTex.Sample(linSamp, sampleUV + float2(texelInfo.x, 0.0f)).rgb;
        float3 h = srcTex.Sample(linSamp, sampleUV + float2(0.0f, texelInfo.y)).rgb;
        float3 mn = min(min(min(b, d), min(f, h)), e);
        float3 mx = max(max(max(b, d), max(f, h)), e);
        float3 invMx = 1.0f / max(mx, float3(1e-5f, 1e-5f, 1e-5f));
        float3 amp = sqrt(clamp(min(mn, saturate(float3(1.0f, 1.0f, 1.0f) - mx)) * invMx,
                                float3(0.0f, 0.0f, 0.0f), float3(1.0f, 1.0f, 1.0f)));
        float3 w = -amp * lerp(0.0f, 0.175f, texelInfo.z);
        c.rgb = saturate((e + w * (b + d + f + h)) / max(float3(1.0f, 1.0f, 1.0f) + 4.0f * w, float3(1e-4f, 1e-4f, 1e-4f)));
    }
    if (vigParams.x > 0.001f) {
        float2 d = (uv - float2(0.5f, 0.5f)) * 2.0f;
        float dist = length(d);
        float v = smoothstep(vigParams.y, vigParams.z, dist) * vigParams.x;
        c.rgb *= saturate(1.0f - v);
    }
    if (vigParams.w > 0.001f) {
        c.rgb *= saturate(1.0f - vigParams.w);
    }
    return applyPassthroughCutout(c.rgb, uv);
}
)";

const char* g_fsrEasuPS = R"(
Texture2D srcTex : register(t0);
cbuffer Params : register(b0) {
    float4 uvRect;    // (uMin, vMin, uSize, vSize)
    float4 vigParams; // unused in EASU pass
    float4 texelInfo; // (1/srcW, 1/srcH, casStrength, unused)
    float4 sizeInfo;  // (srcW, srcH, dstW, dstH)
};

float FsrLuma(float3 c) {
    return c.r * 0.25f + c.g * 0.50f + c.b * 0.25f;
}

float3 LoadSrcClamped(int2 coord, int2 maxCoord) {
    int2 c = clamp(coord, int2(0, 0), maxCoord);
    return srcTex.Load(int3(c, 0)).rgb;
}

void FsrEasuSet(inout float2 dir, inout float len, float2 pp,
                bool biS, bool biT, bool biU, bool biV,
                float lA, float lB, float lC, float lD, float lE) {
    float w = 0.0f;
    if (biS) w = (1.0f - pp.x) * (1.0f - pp.y);
    if (biT) w =         pp.x  * (1.0f - pp.y);
    if (biU) w = (1.0f - pp.x) *         pp.y;
    if (biV) w =         pp.x  *         pp.y;
    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = (lenX > 1e-5f) ? saturate(abs(dirX) / lenX) : 0.0f;
    len += lenX * lenX * w;
    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = (lenY > 1e-5f) ? saturate(abs(dirY) / lenY) : 0.0f;
    len += lenY * lenY * w;
}

void FsrEasuTap(inout float3 aC, inout float aW, float2 off, float2 dir, float2 len2,
                float lob, float clp, float3 c) {
    float2 v = float2(dot(off, dir), dot(off, float2(-dir.y, dir.x)));
    v *= len2;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4f * d2 - 1.0f;
    float wA = lob * d2 - 1.0f;
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB - (25.0f / 16.0f - 1.0f);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 srcSz = max(sizeInfo.xy, float2(2.0f, 2.0f));
    int2 maxCoord = int2(srcSz) - int2(1, 1);
    float2 sampleUV = uvRect.xy + uv * uvRect.zw;
    float2 pp = sampleUV * srcSz - float2(0.5f, 0.5f);
    float2 fp = floor(pp);
    float2 sub = pp - fp;
    int2 ip = int2(fp);

    float3 b = LoadSrcClamped(ip + int2( 0, -1), maxCoord);
    float3 c = LoadSrcClamped(ip + int2( 1, -1), maxCoord);
    float3 e = LoadSrcClamped(ip + int2(-1,  0), maxCoord);
    float3 f = LoadSrcClamped(ip + int2( 0,  0), maxCoord);
    float3 g = LoadSrcClamped(ip + int2( 1,  0), maxCoord);
    float3 h = LoadSrcClamped(ip + int2( 2,  0), maxCoord);
    float3 i = LoadSrcClamped(ip + int2(-1,  1), maxCoord);
    float3 j = LoadSrcClamped(ip + int2( 0,  1), maxCoord);
    float3 k = LoadSrcClamped(ip + int2( 1,  1), maxCoord);
    float3 l = LoadSrcClamped(ip + int2( 2,  1), maxCoord);
    float3 n = LoadSrcClamped(ip + int2( 0,  2), maxCoord);
    float3 o = LoadSrcClamped(ip + int2( 1,  2), maxCoord);

    float bL = FsrLuma(b), cL = FsrLuma(c);
    float eL = FsrLuma(e), fL = FsrLuma(f), gL = FsrLuma(g), hL = FsrLuma(h);
    float iL = FsrLuma(i), jL = FsrLuma(j), kL = FsrLuma(k), lL = FsrLuma(l);
    float nL = FsrLuma(n), oL = FsrLuma(o);

    float2 dir = float2(0.0f, 0.0f);
    float len = 0.0f;
    FsrEasuSet(dir, len, sub, true,  false, false, false, bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len, sub, false, true,  false, false, cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, sub, false, false, true,  false, fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len, sub, false, false, false, true,  gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = (dirR < 1e-5f);
    dirR = zro ? 1.0f : rsqrt(dirR);
    dir = zro ? float2(1.0f, 0.0f) : (dir * dirR);

    len = len * 0.5f;
    len *= len;
    float stretch = 1.0f / max(max(abs(dir.x), abs(dir.y)), 1e-4f);
    float2 len2 = float2(1.0f + (stretch - 1.0f) * len, 1.0f - 0.5f * len);
    float lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
    float clp = 1.0f / max(lob, 0.05f);

    float3 min4 = min(min(f, g), min(j, k));
    float3 max4 = max(max(f, g), max(j, k));
    float3 aC = float3(0.0f, 0.0f, 0.0f);
    float aW = 0.0f;

    FsrEasuTap(aC, aW, float2( 0.0f, -1.0f) - sub, dir, len2, lob, clp, b);
    FsrEasuTap(aC, aW, float2( 1.0f, -1.0f) - sub, dir, len2, lob, clp, c);
    FsrEasuTap(aC, aW, float2(-1.0f,  0.0f) - sub, dir, len2, lob, clp, e);
    FsrEasuTap(aC, aW, float2( 0.0f,  0.0f) - sub, dir, len2, lob, clp, f);
    FsrEasuTap(aC, aW, float2( 1.0f,  0.0f) - sub, dir, len2, lob, clp, g);
    FsrEasuTap(aC, aW, float2( 2.0f,  0.0f) - sub, dir, len2, lob, clp, h);
    FsrEasuTap(aC, aW, float2(-1.0f,  1.0f) - sub, dir, len2, lob, clp, i);
    FsrEasuTap(aC, aW, float2( 0.0f,  1.0f) - sub, dir, len2, lob, clp, j);
    FsrEasuTap(aC, aW, float2( 1.0f,  1.0f) - sub, dir, len2, lob, clp, k);
    FsrEasuTap(aC, aW, float2( 2.0f,  1.0f) - sub, dir, len2, lob, clp, l);
    FsrEasuTap(aC, aW, float2( 0.0f,  2.0f) - sub, dir, len2, lob, clp, n);
    FsrEasuTap(aC, aW, float2( 1.0f,  2.0f) - sub, dir, len2, lob, clp, o);

    float3 outRGB = clamp(aC / max(aW, 1e-4f), min4, max4);
    return float4(saturate(outRGB), 1.0f);
}
)";

const char* g_fsrRcasPS = R"(
Texture2D srcTex : register(t0);
cbuffer Params : register(b0) {
    float4 uvRect;    // (uMin, vMin, uSize, vSize)
    float4 vigParams; // (strength, innerRadius, outerRadius, fadeBlack)
    float4 texelInfo; // (1/srcW, 1/srcH, sharpStrength, unused)
    float4 sizeInfo;  // (srcW, srcH, dstW, dstH)
};
cbuffer PassthroughMaskCB : register(b1) {
    float4 ptEnabled;
    float4 ptTanRect;
    float4 ptCenterHalfW;
    float4 ptRightHalfH;
    float4 ptUpPad;
};
float4 applyPassthroughCutout(float3 rgb, float2 uv) {
    if (ptEnabled.x < 0.5f) return float4(rgb, 1.0f);
    float3 rayDir = normalize(float3(lerp(ptTanRect.x, ptTanRect.y, uv.x),
                                     lerp(ptTanRect.w, ptTanRect.z, uv.y), -1.0f));
    float3 n = normalize(cross(ptRightHalfH.xyz, ptUpPad.xyz));
    float denom = dot(rayDir, n);
    if (abs(denom) < 1e-4f) return float4(rgb, 1.0f);
    float t = dot(ptCenterHalfW.xyz, n) / denom;
    if (t <= 0.05f || t > 3.5f) return float4(rgb, 1.0f);
    float3 rel = rayDir * t - ptCenterHalfW.xyz;
    float sd = max(abs(dot(rel, ptRightHalfH.xyz)) - ptCenterHalfW.w, abs(dot(rel, ptUpPad.xyz)) - ptRightHalfH.w);
    float f = max(ptEnabled.y, 0.005f);
    float hole = (1.0f - smoothstep(-f, f, sd)) * saturate(ptEnabled.z);
    if (ptEnabled.w > 0.5f) {
        float rim = 1.0f - smoothstep(0.0f, 0.015f, abs(sd));
        rgb = lerp(rgb, float3(0.15f, 0.92f, 1.0f), rim * 0.90f);
        hole *= (1.0f - rim * 0.85f);
    }
    float keep = saturate(1.0f - hole);
    return float4(rgb * keep, keep);
}

float RcasLuma(float3 c) {
    return c.r * 0.25f + c.g * 0.50f + c.b * 0.25f;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 srcSz = max(sizeInfo.xy, float2(2.0f, 2.0f));
    int2 maxCoord = int2(srcSz) - int2(1, 1);
    float2 sampleUV = uvRect.xy + uv * uvRect.zw;
    int2 p = clamp(int2(floor(sampleUV * srcSz)), int2(0, 0), maxCoord);

    float3 b = srcTex.Load(int3(clamp(p + int2( 0, -1), int2(0, 0), maxCoord), 0)).rgb;
    float3 d = srcTex.Load(int3(clamp(p + int2(-1,  0), int2(0, 0), maxCoord), 0)).rgb;
    float3 e = srcTex.Load(int3(p, 0)).rgb;
    float3 f = srcTex.Load(int3(clamp(p + int2( 1,  0), int2(0, 0), maxCoord), 0)).rgb;
    float3 h = srcTex.Load(int3(clamp(p + int2( 0,  1), int2(0, 0), maxCoord), 0)).rgb;

    float bL = RcasLuma(b), dL = RcasLuma(d), eL = RcasLuma(e), fL = RcasLuma(f), hL = RcasLuma(h);
    float mn4L = min(min(bL, dL), min(fL, hL));
    float mx4L = max(max(bL, dL), max(fL, hL));
    float hitMin = min(mn4L, eL) / max(4.0f * max(mx4L, eL), 1e-5f);
    float hitMax = (1.0f - max(mx4L, eL)) / max(4.0f * (1.0f - min(mn4L, eL)), 1e-5f);
    float sharp = saturate(texelInfo.z);
    float maxNegLobe = lerp(0.06f, 0.19f, sharp);
    float lobe = (sharp > 0.001f) ? clamp(-min(hitMin, hitMax), -maxNegLobe, 0.0f) : 0.0f;

    // Subtle noise suppression near high-frequency texels
    float nz = 0.25f * (bL + dL + fL + hL) - eL;
    float rangeL = max(max(mx4L, eL) - min(mn4L, eL), 1e-5f);
    lobe *= (1.0f - 0.35f * saturate(abs(nz) / rangeL));

    float3 outRGB = saturate((e + lobe * (b + d + f + h)) / max(1.0f + 4.0f * lobe, 1e-4f));
    if (vigParams.x > 0.001f) {
        float2 dv = (uv - float2(0.5f, 0.5f)) * 2.0f;
        float dist = length(dv);
        float v = smoothstep(vigParams.y, vigParams.z, dist) * vigParams.x;
        outRGB *= saturate(1.0f - v);
    }
    if (vigParams.w > 0.001f) {
        outRGB *= saturate(1.0f - vigParams.w);
    }
    return applyPassthroughCutout(outRGB, uv);
}
)";

const char* g_nisPS = R"(
Texture2D srcTex : register(t0);
cbuffer Params : register(b0) {
    float4 uvRect;    // (uMin, vMin, uSize, vSize)
    float4 vigParams; // (strength, innerRadius, outerRadius, fadeBlack)
    float4 texelInfo; // (1/srcW, 1/srcH, sharpStrength, unused)
    float4 sizeInfo;  // (srcW, srcH, dstW, dstH)
};
cbuffer PassthroughMaskCB : register(b1) {
    float4 ptEnabled;
    float4 ptTanRect;
    float4 ptCenterHalfW;
    float4 ptRightHalfH;
    float4 ptUpPad;
};
float4 applyPassthroughCutout(float3 rgb, float2 uv) {
    if (ptEnabled.x < 0.5f) return float4(rgb, 1.0f);
    float3 rayDir = normalize(float3(lerp(ptTanRect.x, ptTanRect.y, uv.x),
                                     lerp(ptTanRect.w, ptTanRect.z, uv.y), -1.0f));
    float3 n = normalize(cross(ptRightHalfH.xyz, ptUpPad.xyz));
    float denom = dot(rayDir, n);
    if (abs(denom) < 1e-4f) return float4(rgb, 1.0f);
    float t = dot(ptCenterHalfW.xyz, n) / denom;
    if (t <= 0.05f || t > 3.5f) return float4(rgb, 1.0f);
    float3 rel = rayDir * t - ptCenterHalfW.xyz;
    float sd = max(abs(dot(rel, ptRightHalfH.xyz)) - ptCenterHalfW.w, abs(dot(rel, ptUpPad.xyz)) - ptRightHalfH.w);
    float f = max(ptEnabled.y, 0.005f);
    float hole = (1.0f - smoothstep(-f, f, sd)) * saturate(ptEnabled.z);
    if (ptEnabled.w > 0.5f) {
        float rim = 1.0f - smoothstep(0.0f, 0.015f, abs(sd));
        rgb = lerp(rgb, float3(0.15f, 0.92f, 1.0f), rim * 0.90f);
        hole *= (1.0f - rim * 0.85f);
    }
    float keep = saturate(1.0f - hole);
    return float4(rgb * keep, keep);
}

float NisLuma(float3 c) {
    return dot(c, float3(0.27f, 0.67f, 0.06f));
}

float3 LoadNis(int2 coord, int2 maxCoord) {
    return srcTex.Load(int3(clamp(coord, int2(0, 0), maxCoord), 0)).rgb;
}

float4 BicubicWeights(float f) {
    float f2 = f * f;
    float f3 = f2 * f;
    // Catmull-Rom 4-tap kernel
    return float4(
        -0.5f * f + f2 - 0.5f * f3,
         1.0f - 2.5f * f2 + 1.5f * f3,
         0.5f * f + 2.0f * f2 - 1.5f * f3,
        -0.5f * f2 + 0.5f * f3
    );
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 srcSz = max(sizeInfo.xy, float2(2.0f, 2.0f));
    int2 maxCoord = int2(srcSz) - int2(1, 1);
    float2 sampleUV = uvRect.xy + uv * uvRect.zw;
    float2 pp = sampleUV * srcSz - float2(0.5f, 0.5f);
    float2 fp = floor(pp);
    float2 sub = pp - fp;
    int2 ip = int2(fp);

    float3 p[4][4];
    float l[4][4];
    [unroll]
    for (int j = 0; j < 4; ++j) {
        [unroll]
        for (int i = 0; i < 4; ++i) {
            p[j][i] = LoadNis(ip + int2(i - 1, j - 1), maxCoord);
            l[j][i] = NisLuma(p[j][i]);
        }
    }

    // 4-orientation directional edge detector (0 / 90 / 45 / 135 deg)
    float eH   = abs(l[1][0] - l[1][2]) + abs(l[2][0] - l[2][2]);
    float eV   = abs(l[0][1] - l[2][1]) + abs(l[0][2] - l[2][2]);
    float eD1  = abs(l[0][0] - l[2][2]) + abs(l[1][0] - l[2][1]);
    float eD2  = abs(l[0][2] - l[2][0]) + abs(l[1][2] - l[2][1]);
    float edgeDir = saturate(max(abs(eH - eV), abs(eD1 - eD2)) * 2.5f);

    float4 wx = BicubicWeights(sub.x);
    float4 wy = BicubicWeights(sub.y);
    float3 bicubic = float3(0.0f, 0.0f, 0.0f);
    [unroll]
    for (int jj = 0; jj < 4; ++jj) {
        float3 rowC = p[jj][0] * wx.x + p[jj][1] * wx.y + p[jj][2] * wx.z + p[jj][3] * wx.w;
        float w = (jj == 0) ? wy.x : ((jj == 1) ? wy.y : ((jj == 2) ? wy.z : wy.w));
        bicubic += rowC * w;
    }

    float3 c00 = p[1][1], c10 = p[1][2], c01 = p[2][1], c11 = p[2][2];
    float3 min4 = min(min(c00, c10), min(c01, c11));
    float3 max4 = max(max(c00, c10), max(c01, c11));
    float3 bilin = lerp(lerp(c00, c10, sub.x), lerp(c01, c11, sub.x), sub.y);
    float3 upscaled = clamp(lerp(bilin, bicubic, 0.55f + 0.45f * edgeDir), min4, max4);

    // NIS directional adaptive unsharp mask with halo clamp
    float sharp = saturate(texelInfo.z);
    if (sharp > 0.001f) {
        float3 localAvg = 0.25f * (p[0][1] + p[2][1] + p[1][0] + p[1][2]);
        float3 diagAvg  = 0.25f * (p[0][0] + p[0][2] + p[2][0] + p[2][2]);
        float3 blur     = lerp(localAvg, diagAvg, 0.35f);
        float3 diff     = upscaled - blur;
        float contrast  = max(max4.g - min4.g, 1e-4f);
        float gain      = sharp * lerp(0.85f, 1.35f, saturate(contrast * 3.0f));
        upscaled = clamp(upscaled + diff * gain, min4 * 0.92f, max4 + (1.0f - max4) * 0.08f);
    }

    float3 outRGB = saturate(upscaled);
    if (vigParams.x > 0.001f) {
        float2 dv = (uv - float2(0.5f, 0.5f)) * 2.0f;
        float dist = length(dv);
        float v = smoothstep(vigParams.y, vigParams.z, dist) * vigParams.x;
        outRGB *= saturate(1.0f - v);
    }
    if (vigParams.w > 0.001f) {
        outRGB *= saturate(1.0f - vigParams.w);
    }
    return applyPassthroughCutout(outRGB, uv);
}
)";

const char* g_depthCopyPS = R"(
#ifdef MSAA_DEPTH
Texture2DMS<float> srcDepth : register(t0);
#else
Texture2D<float> srcDepth : register(t0);
#endif
cbuffer Params : register(b0) {
    float4 uvRect;
    float4 vigParams; // x = invertZ (1 for Reverse-Z -> Standard-Z)
    float4 texelInfo;
    float4 sizeInfo;  // (srcW, srcH, dstW, dstH)
};

float LoadNormDepth(float2 uv) {
    float2 sz = max(sizeInfo.xy, float2(1.0f, 1.0f));
    int2 c = int2(clamp(floor(uv * sz), float2(0.0f, 0.0f), sz - float2(1.0f, 1.0f)));
#ifdef MSAA_DEPTH
    float d = srcDepth.Load(c, 0);
#else
    float d = srcDepth.Load(int3(c, 0));
#endif
    return (vigParams.x > 0.5f) ? saturate(1.0f - d) : saturate(d);
}

float4 main_rtv(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float z = LoadNormDepth(uv);
    return float4(z, z, z, 1.0f);
}

void main_dsv(float4 pos : SV_Position, float2 uv : TEXCOORD0, out float outDepth : SV_Depth) {
    outDepth = LoadNormDepth(uv);
}
)";

const char* g_mirrorPS = R"(
Texture2D srcTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer MirrorParams : register(b0) {
    float4 uvTransform; // (uShift, vShift, invZoom, targetAspect)
    float4 rotAndMode;  // (cosRoll, sinRoll, clearBlack, unused)
    float4 cropScale;   // (baseScale, vScale, fovAspect, unused)
};
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    if (rotAndMode.z > 0.5f) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float targetAspect = max(uvTransform.w, 0.1f);
    float fovAspect = max(cropScale.z, 0.1f);
    float2 p = uv - float2(0.5f, 0.5f);
    p.x *= targetAspect;
    float2 pr = float2(
        p.x * rotAndMode.x - p.y * rotAndMode.y,
        p.x * rotAndMode.y + p.y * rotAndMode.x
    );
    pr.x /= fovAspect;
    float2 sampleUV = clamp(pr * cropScale.x + float2(0.5f, 0.5f) + uvTransform.xy,
                            float2(0.0f, 0.0f), float2(1.0f, 1.0f));
    float4 c = srcTex.Sample(linSamp, sampleUV);
    return float4(c.rgb, 1.0f);
}
)";

const char* g_uiBlitPS = R"(
Texture2D uiTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer UIBlitParams : register(b0) {
    float4 uvRect;        // (uMin, vMin, uSize, vSize)
    float4 cursorInfo;    // (cursorU, cursorV, visible, isOpaqueMode)
    float4 texInfo;       // (texW, texH, hasUiTex, isLaserPointer)
    float4 panelStyle;    // (slateBacking, deskGrabBar, isDragging, fadeBlack)
    float4 opacityParams; // (uiOpacity, 0, 0, 0)
};

float sdTriangle(float2 p, float2 p0, float2 p1, float2 p2) {
    float2 e0 = p1 - p0, e1 = p2 - p1, e2 = p0 - p2;
    float2 v0 = p - p0,  v1 = p - p1,  v2 = p - p2;
    float2 pq0 = v0 - e0 * clamp(dot(v0, e0) / dot(e0, e0), 0.0f, 1.0f);
    float2 pq1 = v1 - e1 * clamp(dot(v1, e1) / dot(e1, e1), 0.0f, 1.0f);
    float2 pq2 = v2 - e2 * clamp(dot(v2, e2) / dot(e2, e2), 0.0f, 1.0f);
    float s = sign(e0.x * e2.y - e0.y * e2.x);
    float2 d = min(min(
        float2(dot(pq0, pq0), s * (v0.x * e0.y - v0.y * e0.x)),
        float2(dot(pq1, pq1), s * (v1.x * e1.y - v1.y * e1.x))),
        float2(dot(pq2, pq2), s * (v2.x * e2.y - v2.y * e2.x)));
    return -sqrt(d.x) * sign(d.y);
}

float sdCursorArrow(float2 p) {
    float d0 = sdTriangle(p, float2(0.0f, 0.0f), float2(0.0f, 21.0f), float2(6.0f, 16.0f));
    float d1 = sdTriangle(p, float2(0.0f, 0.0f), float2(6.0f, 16.0f), float2(15.0f, 15.0f));
    float d2 = sdTriangle(p, float2(5.5f, 15.0f), float2(8.5f, 14.0f), float2(12.5f, 22.5f));
    float d3 = sdTriangle(p, float2(5.5f, 15.0f), float2(12.5f, 22.5f), float2(9.5f, 23.5f));
    return min(min(d0, d1), min(d2, d3));
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 sampleUV = uvRect.xy + uv * uvRect.zw;
    float3 outRGB = float3(0.0f, 0.0f, 0.0f);
    float outA = 0.0f;

    if (texInfo.z > 0.5f) {
        float4 c = uiTex.Sample(linSamp, sampleUV);
        if (cursorInfo.w > 0.5f) {
            outRGB = c.rgb;
            outA = 1.0f;
        } else {
            outRGB = c.rgb;
            float alpha = saturate(1.0f - c.a);
            float maxC = max(c.r, max(c.g, c.b));
            outA = max(alpha, saturate(maxC));
        }
    } else if (cursorInfo.w > 0.5f) {
        outA = 1.0f;
    }

    if (cursorInfo.w < 0.5f) {
        float ua = saturate(opacityParams.x);
        outRGB *= ua;
        outA *= ua;
    }

    if (panelStyle.x > 0.5f && cursorInfo.w < 0.5f) {
        float2 panelPx = max(texInfo.xy * uvRect.zw, float2(64.0f, 64.0f));
        float2 distPx = min(uv, 1.0f - uv) * panelPx;
        float edgePx = min(distPx.x, distPx.y);

        float bgA = 0.58f;
        float3 bgRGB = float3(0.025f, 0.048f, 0.082f) * bgA;

        float border = 1.0f - smoothstep(1.5f, 4.5f, edgePx);
        float3 borderCol = (panelStyle.z > 0.5f) ? float3(0.22f, 0.96f, 0.58f) : float3(0.18f, 0.78f, 1.00f);
        float borderA = border * ((panelStyle.z > 0.5f) ? 0.95f : 0.80f);
        bgRGB = (borderCol * borderA) + bgRGB * (1.0f - borderA);
        bgA = borderA + bgA * (1.0f - borderA);

        if (panelStyle.y > 0.5f) {
            float handleX = smoothstep(0.14f, 0.11f, abs(uv.x - 0.50f));
            float handleY = smoothstep(4.5f, 2.0f, abs(distPx.y - 9.0f));
            float handleA = handleX * handleY * ((panelStyle.z > 0.5f) ? 0.92f : 0.65f);
            float3 handleCol = lerp(float3(0.65f, 0.88f, 1.00f), borderCol, 0.60f);
            bgRGB = (handleCol * handleA) + bgRGB * (1.0f - handleA);
            bgA = handleA + bgA * (1.0f - handleA);
        }

        outRGB = outRGB + bgRGB * (1.0f - outA);
        outA = outA + bgA * (1.0f - outA);
    }

    if (cursorInfo.z > 0.5f) {
        float scale = max(texInfo.y / 1080.0f, 0.5f);
        float2 p = (sampleUV - cursorInfo.xy) * texInfo.xy / scale;
        if (p.x >= -15.0f && p.x <= 24.0f && p.y >= -15.0f && p.y <= 32.0f) {
            if (texInfo.w > 0.5f) {
                float r = length(p);
                float darkHalo = exp(-pow((r - 9.0f) / 2.8f, 2.0f)) * 0.70f + exp(-pow(r / 5.0f, 2.0f)) * 0.65f;
                float ring = exp(-pow((r - 8.5f) / 1.8f, 2.0f));
                float dotGlow = exp(-pow(r / 2.6f, 2.0f));
                float3 laserCol = lerp(float3(0.15f, 0.92f, 1.0f), float3(1.0f, 1.0f, 1.0f), dotGlow * 0.75f);
                float laserA = saturate(ring * 0.90f + dotGlow * 0.98f);
                outRGB = outRGB * (1.0f - darkHalo * 0.65f);
                outA = max(outA, darkHalo * 0.65f);
                outRGB = lerp(outRGB, laserCol, laserA);
                outA = max(outA, laserA);
            } else if (p.x >= -6.0f) {
                float d = sdCursorArrow(p);
                float dShadow = sdCursorArrow(p - float2(1.5f, 2.0f));
                float outlineCov = clamp(smoothstep(2.2f, 0.9f, d), 0.0f, 1.0f);
                float fillCov = clamp(smoothstep(0.65f, -0.65f, d), 0.0f, 1.0f);
                float shadowA = 0.55f * clamp(smoothstep(3.2f, 0.2f, dShadow), 0.0f, 1.0f);

                float3 curPremul = float3(1.0f, 1.0f, 1.0f) * fillCov;
                float arrowA = max(outlineCov, fillCov);
                float curA = arrowA + shadowA * (1.0f - arrowA);

                outRGB = curPremul + outRGB * (1.0f - curA);
                outA = curA + outA * (1.0f - curA);
            }
        }
    }

    if (panelStyle.w > 0.001f) {
        float keep = saturate(1.0f - panelStyle.w);
        outRGB *= keep;
        if (cursorInfo.w < 0.5f) {
            outA *= keep;
        }
    }

    return float4(outRGB, outA);
}
)";

const char* g_compositePS = R"(
Texture2D worldTex : register(t0);
Texture2D uiTex    : register(t1);
SamplerState linSamp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 world = worldTex.Sample(linSamp, uv);
    float4 ui    = uiTex.Sample(linSamp, uv);
    return float4(ui.rgb + world.rgb * saturate(ui.a), 1.0f);
}
)";

const char* g_rearMirrorPS = R"(
Texture2D srcTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer BlitParams : register(b0) {
    float4 uvRect;     // (texW, texH, repositioning, pad)
    float4 vigParams;  // (unused, unused, unused, fadeBlack)
    float4 casParams;  // unused
};
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 texSz = max(uvRect.xy, float2(64.0f, 32.0f));
    float2 pPx = (uv - 0.5f) * texSz;
    float2 halfSz = 0.5f * texSz - float2(2.0f, 2.0f);
    float radius = 18.0f;
    float2 q = abs(pPx) - (halfSz - float2(radius, radius));
    float dOut = length(max(q, 0.0f)) + min(max(q.x, q.y), 0.0f) - radius;

    float outerA = smoothstep(1.2f, -0.8f, dOut);
    if (outerA <= 0.001f) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }

    float dGlass = dOut + 5.5f;
    float glassMask = smoothstep(0.9f, -0.9f, dGlass);

    float2 c = uv - 0.5f;
    float r2 = dot(c, c);
    float2 curveUV = 0.5f + c * (1.0f - 0.06f * r2);
    float2 mirUV = clamp(float2(1.0f - curveUV.x, curveUV.y), float2(0.002f, 0.002f), float2(0.998f, 0.998f));

    float3 mirRgb = srcTex.Sample(linSamp, mirUV).rgb;
    mirRgb *= float3(0.95f, 0.98f, 1.02f);
    float topSheen = smoothstep(0.60f, 0.0f, uv.y) * 0.025f;
    mirRgb = saturate(mirRgb + topSheen);

    float innerRim = smoothstep(2.2f, 0.0f, abs(dGlass));
    float3 bezelCol = (uvRect.z > 0.5f)
        ? float3(0.18f, 0.96f, 0.54f)
        : lerp(float3(0.045f, 0.055f, 0.072f), float3(0.32f, 0.37f, 0.44f), innerRim);

    float3 finalRgb = lerp(bezelCol, mirRgb, glassMask);
    float keep = saturate(1.0f - vigParams.w);
    float finalA = outerA * keep;
    return float4(finalRgb * finalA, finalA);
}
)";

struct BlitParams {
    float uMin;
    float vMin;
    float uSize;
    float vSize;
    float vigStrength;
    float vigInner;
    float vigOuter;
    float fadeBlack;
    float invSrcW;
    float invSrcH;
    float casStrength;
    float pad1;
    float srcW;
    float srcH;
    float dstW;
    float dstH;
};
static_assert(sizeof(BlitParams) == 64, "BlitParams must be 16-byte aligned");

struct PassthroughMaskParams {
    float enabled, feather, opacity, reposHighlight;
    float tanL, tanR, tanB, tanT;
    float cx, cy, cz, halfW;
    float rx, ry, rz, halfH;
    float ux, uy, uz, pad;
};
static_assert(sizeof(PassthroughMaskParams) == 80, "PassthroughMaskParams must be 16-byte aligned");

struct MirrorParams {
    float uShift;
    float vShift;
    float invZoom;
    float aspectRatio;
    float cosRoll;
    float sinRoll;
    float clearBlack;
    float pad0;
    float uScale;
    float vScale;
    float fovAspect;
    float pad1;
};
static_assert(sizeof(MirrorParams) == 48, "MirrorParams must be 16-byte aligned");

struct UIBlitParams {
    float uMin;
    float vMin;
    float uSize;
    float vSize;
    float cursorU;
    float cursorV;
    float cursorVisible;
    float isOpaqueMode;
    float texW;
    float texH;
    float hasUiTex;
    float isLaserPointer;
    float slateBacking;
    float deskGrabBar;
    float isDragging;
    float fadeBlack;
    float uiOpacity;
    float pad0;
    float pad1;
    float pad2;
};
static_assert(sizeof(UIBlitParams) == 80, "UIBlitParams must be 16-byte aligned");

class D3D11StateBackup {
public:
    explicit D3D11StateBackup(ID3D11DeviceContext* ctx) : m_ctx(ctx) {
        if (!m_ctx) return;
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, &m_dsv);
        m_ctx->RSGetViewports(&m_numViewports, m_viewports);
        m_ctx->RSGetState(&m_rs);
        m_ctx->OMGetBlendState(&m_blend, m_blendFactor, &m_sampleMask);
        m_ctx->OMGetDepthStencilState(&m_dss, &m_stencilRef);
        m_ctx->VSGetShader(&m_vs, nullptr, nullptr);
        m_ctx->PSGetShader(&m_ps, nullptr, nullptr);
        m_ctx->GSGetShader(&m_gs, nullptr, nullptr);
        m_ctx->HSGetShader(&m_hs, nullptr, nullptr);
        m_ctx->DSGetShader(&m_ds, nullptr, nullptr);
        m_ctx->IAGetInputLayout(&m_inputLayout);
        m_ctx->IAGetPrimitiveTopology(&m_topology);
        m_ctx->PSGetShaderResources(0, 2, m_psSrvs);
        m_ctx->PSGetSamplers(0, 1, &m_psSampler);
        m_ctx->PSGetConstantBuffers(0, 1, &m_psCb);
    }

    ~D3D11StateBackup() {
        if (!m_ctx) return;
        m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (m_rtvs[i]) m_rtvs[i]->Release();
        }
        if (m_dsv) m_dsv->Release();

        m_ctx->RSSetViewports(m_numViewports, m_viewports);
        m_ctx->RSSetState(m_rs);
        if (m_rs) m_rs->Release();

        D3D11Hook::CallOriginalOMSetBlendState(m_ctx, m_blend, m_blendFactor, m_sampleMask);
        if (m_blend) m_blend->Release();

        m_ctx->OMSetDepthStencilState(m_dss, m_stencilRef);
        if (m_dss) m_dss->Release();

        m_ctx->VSSetShader(m_vs, nullptr, 0);
        if (m_vs) m_vs->Release();
        m_ctx->PSSetShader(m_ps, nullptr, 0);
        if (m_ps) m_ps->Release();
        m_ctx->GSSetShader(m_gs, nullptr, 0);
        if (m_gs) m_gs->Release();
        m_ctx->HSSetShader(m_hs, nullptr, 0);
        if (m_hs) m_hs->Release();
        m_ctx->DSSetShader(m_ds, nullptr, 0);
        if (m_ds) m_ds->Release();

        m_ctx->IASetInputLayout(m_inputLayout);
        if (m_inputLayout) m_inputLayout->Release();
        m_ctx->IASetPrimitiveTopology(m_topology);

        m_ctx->PSSetShaderResources(0, 2, m_psSrvs);
        for (int i = 0; i < 2; ++i) {
            if (m_psSrvs[i]) m_psSrvs[i]->Release();
        }
        m_ctx->PSSetSamplers(0, 1, &m_psSampler);
        if (m_psSampler) m_psSampler->Release();
        m_ctx->PSSetConstantBuffers(0, 1, &m_psCb);
        if (m_psCb) m_psCb->Release();
    }

private:
    ID3D11DeviceContext* m_ctx = nullptr;
    ID3D11RenderTargetView* m_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* m_dsv = nullptr;
    UINT m_numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT m_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11BlendState* m_blend = nullptr;
    FLOAT m_blendFactor[4] = {};
    UINT m_sampleMask = 0xFFFFFFFFu;
    ID3D11DepthStencilState* m_dss = nullptr;
    UINT m_stencilRef = 0;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11GeometryShader* m_gs = nullptr;
    ID3D11HullShader* m_hs = nullptr;
    ID3D11DomainShader* m_ds = nullptr;
    ID3D11InputLayout* m_inputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY m_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11ShaderResourceView* m_psSrvs[2] = {};
    ID3D11SamplerState* m_psSampler = nullptr;
    ID3D11Buffer* m_psCb = nullptr;
};

bool IsSrgbFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

DXGI_FORMAT ToTypelessDepthFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24G8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32G8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_TYPELESS;
        default:
            return fmt;
    }
}

DXGI_FORMAT ToDepthSrvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

XrFovf ApplyFovCrop(const XrFovf& rawFov, float cropScale) {
    const float s = std::clamp(cropScale, 0.70f, 1.00f);
    if (s >= 0.999f) return rawFov;
    XrFovf out = rawFov;
    out.angleLeft  = std::atan(std::tan(rawFov.angleLeft)  * s);
    out.angleRight = std::atan(std::tan(rawFov.angleRight) * s);
    out.angleUp    = std::atan(std::tan(rawFov.angleUp)    * s);
    out.angleDown  = std::atan(std::tan(rawFov.angleDown)  * s);
    return out;
}

DXGI_FORMAT ToTypeless8Bit(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_B8G8R8X8_TYPELESS;
        default:
            return fmt;
    }
}

DXGI_FORMAT ChooseSrvFormat(DXGI_FORMAT bbFormat, DXGI_FORMAT targetSwapchainFormat) {
    bool wantSrgb = IsSrgbFormat(targetSwapchainFormat);
    switch (bbFormat) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM;
        default:
            return bbFormat;
    }
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], len);
    return w;
}

bool ExtractLibraryPathFromJson(const std::wstring& jsonPath, std::wstring& outDllPath) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, jsonPath.c_str(), L"rb") != 0 || !f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 1024 * 1024) {
        fclose(f);
        return false;
    }
    std::string content(static_cast<size_t>(sz), '\0');
    fread(&content[0], 1, static_cast<size_t>(sz), f);
    fclose(f);

    const char* key = "\"library_path\"";
    size_t pos = content.find(key);
    if (pos == std::string::npos) return false;
    pos = content.find(':', pos + strlen(key));
    if (pos == std::string::npos) return false;
    pos = content.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    ++pos;

    std::string raw;
    for (size_t i = pos; i < content.size(); ++i) {
        char c = content[i];
        if (c == '\\' && i + 1 < content.size()) {
            raw.push_back(content[++i]);
        } else if (c == '"') {
            break;
        } else {
            raw.push_back(c);
        }
    }
    if (raw.empty()) return false;

    std::wstring libWide = Utf8ToWide(raw);
    if (libWide.empty()) return false;

    bool isAbs = (libWide.size() >= 2 && libWide[1] == L':') ||
                 (libWide.size() >= 2 && libWide[0] == L'\\' && libWide[1] == L'\\');
    if (isAbs) {
        outDllPath = libWide;
        return true;
    }

    size_t slash = jsonPath.find_last_of(L"\\/");
    std::wstring dir = (slash != std::wstring::npos) ? jsonPath.substr(0, slash + 1) : L"";
    if (libWide.size() >= 2 && libWide[0] == L'.' && (libWide[1] == L'\\' || libWide[1] == L'/')) {
        libWide = libWide.substr(2);
    }
    outDllPath = dir + libWide;
    return true;
}

float ExtractOpenXRYaw(const XrQuaternionf& q) {
    float fwdX = -2.0f * (q.x * q.z + q.w * q.y);
    float fwdZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    if ((fwdX * fwdX + fwdZ * fwdZ) < 1e-4f) return 0.0f;
    return std::atan2(-fwdX, -fwdZ);
}

void ComputeRecenteredYawPitchXR(const XrQuaternionf& ori, float recenterYaw,
                                 float& outYawRad, float& outPitchRad) {
    const float ux = ori.x, uy = ori.y, uz = ori.z, uw = ori.w;
    const float n2 = ux * ux + uy * uy + uz * uz + uw * uw;
    XrQuaternionf nq{ 0.0f, 0.0f, 0.0f, 1.0f };
    if (n2 >= 1e-8f) {
        const float inv = 1.0f / std::sqrt(n2);
        nq = { ux * inv, uy * inv, uz * inv, uw * inv };
    }
    const float fwdX = -2.0f * (nq.x * nq.z + nq.w * nq.y);
    const float fwdY =  2.0f * (nq.w * nq.x - nq.y * nq.z);
    const float fwdZ = -(1.0f - 2.0f * (nq.x * nq.x + nq.y * nq.y));

    const float c = std::cos(-recenterYaw);
    const float s = std::sin(-recenterYaw);
    const float relX =  c * fwdX + s * fwdZ;
    const float relZ = -s * fwdX + c * fwdZ;

    outYawRad = ((relX * relX + relZ * relZ) >= 1e-4f)
        ? std::atan2(-relX, -relZ) : 0.0f;
    outPitchRad = -std::asin(std::clamp(fwdY, -1.0f, 1.0f));
}

XrVector3f RotateVecXR(const XrQuaternionf& q, const XrVector3f& v) {
    float ux = q.x, uy = q.y, uz = q.z, w = q.w;
    float tx = 2.0f * (uy * v.z - uz * v.y);
    float ty = 2.0f * (uz * v.x - ux * v.z);
    float tz = 2.0f * (ux * v.y - uy * v.x);
    float cx = uy * tz - uz * ty;
    float cy = uz * tx - ux * tz;
    float cz = ux * ty - uy * tx;
    return {
        v.x + w * tx + cx,
        v.y + w * ty + cy,
        v.z + w * tz + cz
    };
}

XrQuaternionf NormalizeQuatXR(const XrQuaternionf& q) {
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-8f) return { 0.0f, 0.0f, 0.0f, 1.0f };
    float inv = 1.0f / std::sqrt(n2);
    return { q.x * inv, q.y * inv, q.z * inv, q.w * inv };
}

XrQuaternionf MulQuatXR(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

XrQuaternionf ConjQuatXR(const XrQuaternionf& q) {
    return { -q.x, -q.y, -q.z, q.w };
}

XrQuaternionf QuatFromAxisAngleXR(const XrVector3f& axis, float rad) {
    float h = 0.5f * rad;
    float s = std::sin(h);
    return NormalizeQuatXR({ axis.x * s, axis.y * s, axis.z * s, std::cos(h) });
}

float ApplyDeadzone(float v, float dz) {
    float a = std::fabs(v);
    if (a <= dz) return 0.0f;
    float sign = (v >= 0.0f) ? 1.0f : -1.0f;
    float denom = 1.0f - dz;
    if (denom < 1e-4f) return 0.0f;
    return sign * std::clamp((a - dz) / denom, 0.0f, 1.0f);
}

void SendMouseClickButton(bool down) {
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    SendInput(1, &inp, sizeof(INPUT));
}

void SendMouseRightButton(bool down) {
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    SendInput(1, &inp, sizeof(INPUT));
}

void SendMouseWheelTicks(int ticks) {
    if (ticks == 0) return;
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
    inp.mi.mouseData = static_cast<DWORD>(ticks * WHEEL_DELTA);
    SendInput(1, &inp, sizeof(INPUT));
}

void SendKeyVK(WORD vk, bool down) {
    INPUT inp{};
    inp.type = INPUT_KEYBOARD;
    inp.ki.wVk = vk;
    inp.ki.wScan = static_cast<WORD>(MapVirtualKeyA(vk, MAPVK_VK_TO_VSC));
    inp.ki.dwFlags = down ? 0u : KEYEVENTF_KEYUP;
    SendInput(1, &inp, sizeof(INPUT));
}

void SendKeyTapVK(WORD vk) {
    SendKeyVK(vk, true);
    SendKeyVK(vk, false);
}

void SendCtrlKeyTap(WORD vk) {
    SendKeyVK(VK_CONTROL, true);
    SendKeyVK(vk, true);
    SendKeyVK(vk, false);
    SendKeyVK(VK_CONTROL, false);
}

D3D11_BLEND_DESC BuildTransmittanceUIBlendDesc(const D3D11_BLEND_DESC& src) {
    D3D11_BLEND_DESC d = src;
    d.IndependentBlendEnable = FALSE;
    D3D11_RENDER_TARGET_BLEND_DESC& rt = d.RenderTarget[0];
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    const bool isOpaque = (!rt.BlendEnable) ||
        (rt.SrcBlend == D3D11_BLEND_ONE && rt.DestBlend == D3D11_BLEND_ZERO && rt.BlendOp == D3D11_BLEND_OP_ADD);

    if (isOpaque) {
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D11_BLEND_ONE;
        rt.DestBlend = D3D11_BLEND_ZERO;
        rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
        rt.DestBlendAlpha = D3D11_BLEND_ZERO;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        return d;
    }

    rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (rt.DestBlend == D3D11_BLEND_INV_SRC_ALPHA) {
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    } else if (rt.DestBlend == D3D11_BLEND_ONE) {
        rt.DestBlendAlpha = D3D11_BLEND_ONE;
    } else if (rt.DestBlend == D3D11_BLEND_SRC_ALPHA) {
        rt.DestBlendAlpha = D3D11_BLEND_SRC_ALPHA;
    } else {
        rt.DestBlendAlpha = (rt.DestBlend == D3D11_BLEND_ZERO) ? D3D11_BLEND_ZERO : D3D11_BLEND_ONE;
    }
    return d;
}

} // namespace

OpenXRManager& OpenXRManager::Get() {
    static OpenXRManager instance;
    return instance;
}

void OpenXRManager::SetGameSwapChain(IDXGISwapChain* swapChain, HWND hwnd) {
    m_gameSwapChain.store(swapChain, std::memory_order_release);
    if (hwnd) {
        m_gameHwnd.store(hwnd, std::memory_order_release);
        VRSettingsUI::Get().AttachWindow(hwnd);
    }
}

void OpenXRManager::NotifyWorldRendered() {
    m_worldRenderedThisFrame.store(true, std::memory_order_relaxed);
}

bool OpenXRManager::ShouldSeparateUI() const {
    return m_initialized.load(std::memory_order_relaxed) &&
           m_sessionRunning.load(std::memory_order_relaxed) &&
           m_stereoOverrideActive.load(std::memory_order_relaxed) &&
           m_worldRenderedThisFrame.load(std::memory_order_relaxed) &&
           (m_psUiBlit != nullptr) &&
           (m_psComposite != nullptr);
}

bool OpenXRManager::IsCapturingUIOnThisThread(ID3D11DeviceContext* ctx) const {
    return t_capturingUI && ctx && (ctx == t_captureCtx);
}

bool OpenXRManager::GetDesiredRenderSize(uint32_t& outW, uint32_t& outH) const {
    if (m_mockHmdMode) return false;
    if (!m_initialized.load(std::memory_order_acquire) ||
        !m_nativeResRuntimeOk.load(std::memory_order_relaxed)) {
        return false;
    }
    const uint32_t recW = m_viewConfigs[0].recommendedImageRectWidth;
    const uint32_t recH = m_viewConfigs[0].recommendedImageRectHeight;
    if (recW < 640 || recH < 640) return false;

    bool enabled = true;
    bool squareAspect = false;
    float scale = 1.0f;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        enabled = cfg.nativeVrResolution;
        squareAspect = cfg.vrSquareAspectRender;
        scale = std::clamp(cfg.vrResolutionScale, 0.50f, 1.50f);
    }
    if (!enabled) return false;

    if (squareAspect) {
        auto align16 = [](double v) -> uint32_t {
            uint32_t r = static_cast<uint32_t>(std::lround(v / 16.0)) * 16u;
            return std::clamp(r, 1024u, 3072u);
        };
        outW = align16(static_cast<double>(recW) * static_cast<double>(scale));
        outH = align16(static_cast<double>(recH) * static_cast<double>(scale));
        return true;
    }

    double recPixels = static_cast<double>(recW) * static_cast<double>(recH);
    double targetH = std::sqrt(recPixels * (9.0 / 16.0)) * 1.09 * static_cast<double>(scale);
    uint32_t mult = std::clamp(static_cast<uint32_t>(std::lround(targetH / 144.0)), 5u, 16u);
    outW = mult * 256u; // 1280..4096, exact multiple of 16
    outH = mult * 144u; // 720..2304, exact multiple of 16, exact 16:9
    return true;
}

bool OpenXRManager::ShouldPreventFullscreen() const {
    if (VRAutotest::IsActive()) return true;
    if (!m_nativeResRuntimeOk.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    return GetVRConfig().nativeVrResolution;
}

bool OpenXRManager::IsNativeVrResolutionActive() const {
    uint32_t w = 0, h = 0;
    return GetDesiredRenderSize(w, h);
}

void OpenXRManager::DisableNativeVrResolutionRuntime() {
    m_nativeResRuntimeOk.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    VRConfig& cfg = GetVRConfig();
    cfg.nativeVrResolution = false;
    SaveVRConfigUnlocked(cfg);
    LOG("WARNING: Fallback triggered - disabled nativeVrResolution after ResizeBuffers failure");
}

void OpenXRManager::NotifyFullscreenBlocked() {
    m_blockedFullscreen.store(true, std::memory_order_release);
}

void OpenXRManager::EnsureBorderlessWindowFit(HWND hwnd) {
    if (VRAutotest::IsActive()) return;
    bool wasBlocked = m_blockedFullscreen.exchange(false, std::memory_order_acq_rel);
    if (!hwnd || !IsWindow(hwnd) || !IsNativeVrResolutionActive()) {
        return;
    }

    static ULONGLONG s_lastPeriodicFitMs = 0;
    const ULONGLONG now = GetTickCount64();
    const bool periodicDue = (now - s_lastPeriodicFitMs) >= 2000;
    if (!wasBlocked && m_borderlessApplied && m_borderlessRecheckFrames <= 0 && !periodicDue) {
        return;
    }
    if (m_borderlessRecheckFrames > 0) {
        --m_borderlessRecheckFrames;
    }
    s_lastPeriodicFitMs = now;

    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoA(hMon, &mi)) return;

    RECT crc{};
    if (!GetClientRect(hwnd, &crc)) return;
    POINT tl{ crc.left, crc.top };
    POINT br{ crc.right, crc.bottom };
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br)) return;

    const LONG monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const LONG monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    const LONG curW = br.x - tl.x;
    const LONG curH = br.y - tl.y;
    const bool overflowsMonitor =
        (tl.x < mi.rcMonitor.left - 2) || (tl.y < mi.rcMonitor.top - 2) ||
        (br.x > mi.rcMonitor.right + 2) || (br.y > mi.rcMonitor.bottom + 2);

    LONG style = GetWindowLongA(hwnd, GWL_STYLE);
    const bool hasFrame = (style & (WS_CAPTION | WS_THICKFRAME)) != 0;
    const bool sizeMismatch = (std::abs(curW - monW) > 2) || (std::abs(curH - monH) > 2);

    if (overflowsMonitor || hasFrame || sizeMismatch) {
        style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
        style |= WS_POPUP;
        SetWindowLongA(hwnd, GWL_STYLE, style);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, monW, monH,
                     SWP_FRAMECHANGED | SWP_NOACTIVATE);

        RECT newCrc{};
        if (GetClientRect(hwnd, &newCrc)) {
            POINT ntl{ newCrc.left, newCrc.top };
            POINT nbr{ newCrc.right, newCrc.bottom };
            if (ClientToScreen(hwnd, &ntl) && ClientToScreen(hwnd, &nbr)) {
                tl = ntl;
                br = nbr;
            }
        }
        LOG("Adjusted game window to Borderless Fullscreen (client %ldx%ld -> %ldx%ld, monitor %ldx%ld at %ld,%ld)",
            curW, curH, br.x - tl.x, br.y - tl.y, monW, monH, mi.rcMonitor.left, mi.rcMonitor.top);
    }
    if (!m_loggedWindowClientRect) {
        m_loggedWindowClientRect = true;
        LOG("Verified game client rect for cursor mapping: %ldx%ld at (%ld,%ld)-(%ld,%ld) [monitor %ldx%ld]",
            br.x - tl.x, br.y - tl.y, tl.x, tl.y, br.x, br.y, monW, monH);
    }
    m_borderlessApplied = true;
}

void OpenXRManager::GetControllerInput(VRControllerInput& outInput) {
    std::lock_guard<std::mutex> lock(m_ctrlMutex);
    outInput = m_ctrlInput;
}

void OpenXRManager::SetGameVibration(float left, float right) {
    std::lock_guard<std::mutex> lock(m_vibMutex);
    m_gameVibLeft = std::clamp(left, 0.0f, 1.0f);
    m_gameVibRight = std::clamp(right, 0.0f, 1.0f);
    m_lastGameVibMs = GetTickCount64();
}

void OpenXRManager::GetShootManiaVRInput(ShootManiaVRInput& outInput) {
    std::lock_guard<std::mutex> lock(m_smMutex);
    outInput = m_smInput;
}

bool OpenXRManager::GetShootManiaBodyPoses(ShootManiaBodyPoses& outPoses) {
    std::lock_guard<std::mutex> lock(m_smMutex);
    outPoses = m_smBodyPoses;
    return outPoses.valid;
}

float OpenXRManager::PeekShootManiaTurnDelta() {
    std::lock_guard<std::mutex> lock(m_smMutex);
    return m_smPendingTurnDeltaYaw;
}

float OpenXRManager::ConsumeShootManiaTurnDelta() {
    std::lock_guard<std::mutex> lock(m_smMutex);
    const float d = m_smPendingTurnDeltaYaw;
    m_smPendingTurnDeltaYaw = 0.0f;
    return d;
}

bool OpenXRManager::ConsumeShootManiaRecenterFlag() {
    std::lock_guard<std::mutex> lock(m_smMutex);
    const bool r = m_smRecenterRequested;
    m_smRecenterRequested = false;
    return r;
}

void OpenXRManager::NotifyNonVrDriveInput() {
    m_lastNonVrDriveMs.store(GetTickCount64(), std::memory_order_relaxed);
}

void OpenXRManager::StartRepositionMode(int mode) {
    if (mode < 1 || mode > REPOS_MODE_PASSTHROUGH) {
        m_repositionMode.store(0, std::memory_order_release);
        m_reposDragging = false;
        if (m_reposDirty) {
            SaveVRConfig();
            m_reposDirty = false;
            LOG("Flushed Grab-to-Place pose on mode exit");
        }
        return;
    }
    VRConfig cfg;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        cfg = GetVRConfig();
    }
    const bool isWheel  = (mode == REPOS_MODE_WHEEL);
    const bool isMirror = (mode == REPOS_MODE_MIRROR);
    const bool isChat   = (mode == REPOS_MODE_CHAT);
    const bool isPt     = (mode == REPOS_MODE_PASSTHROUGH);
    const bool isSmHud  = (mode >= REPOS_MODE_SM_HUD_BASE && mode <= REPOS_MODE_SM_HUD_END);
    const int panelIdx  = std::clamp(mode - 1, 0, HUD_PANEL_COUNT - 1);
    const int smIdx     = std::clamp(mode - REPOS_MODE_SM_HUD_BASE, 0, SM_HUD_PANEL_COUNT - 1);
    if (isSmHud) {
        bool dummyView = false;
        m_reposLivePose = ComputeSmHudPanelPose(cfg, smIdx, true, dummyView);
    } else if (isChat) {
        m_reposLivePose = ComputeChatPose(cfg);
    } else if (isPt) {
        m_reposLivePose = ComputePassthroughPose(cfg);
    } else {
        m_reposLivePose = isWheel ? ComputeAirWheelPose(cfg)
                                  : (isMirror ? ComputeMirrorPose(cfg) : ComputeHudPanelPose(cfg, panelIdx));
    }
    m_reposDragging = false;
    m_reposDirty = false;
    m_prevReposGrip[0] = m_prevReposGrip[1] = false;
    m_reposExitLatch = true;
    m_prevReposBtnX = true;
    m_prevReposBtnB = true;
    m_prevReposBtnMenu = true;
    m_lastReposUpdateMs = GetTickCount64();
    m_repositionMode.store(mode, std::memory_order_release);
    static const char* kPanelLogNames[HUD_PANEL_COUNT] = {
        "Speed/Telemetry", "Race Timer", "Checkpoints/Split", "Rank/Medals",
        "4-Wheel Grip", "CP Compass", "Split Delta Bar"
    };
    static const char* kSmPanelLogNames[SM_HUD_PANEL_COUNT] = {
        "SM Armor/Stamina", "SM Weapon/Ammo", "SM Match Timer", "SM Score/Combat"
    };
    LOG("Entered VR Grab-to-Place mode: %s (profile=[%s])",
        isSmHud ? kSmPanelLogNames[smIdx]
                : (isChat ? "VR Chat HUD"
                          : (isPt ? "MR Passthrough Window [EXP]"
                                  : (isWheel ? "Air Steering Wheel" : (isMirror ? "Rearview Mirror [EXP]" : kPanelLogNames[panelIdx])))),
        cfg.activeProfileKey.c_str());
}

bool OpenXRManager::LoadOpenXRRuntime() {
    if (m_pfnGetInstanceProcAddr) return true;

    std::wstring runtimeJsonPath;
    wchar_t envBuf[MAX_PATH] = {};
    DWORD envLen = GetEnvironmentVariableW(L"XR_RUNTIME_JSON", envBuf, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH) {
        runtimeJsonPath = envBuf;
    } else {
        wchar_t regBuf[MAX_PATH] = {};
        DWORD pathSize = sizeof(regBuf);
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            if (RegQueryValueExW(hKey, L"ActiveRuntime", nullptr, nullptr, reinterpret_cast<LPBYTE>(regBuf), &pathSize) == ERROR_SUCCESS) {
                runtimeJsonPath = regBuf;
            }
            RegCloseKey(hKey);
        }
    }

    std::wstring dllPath;
    if (!runtimeJsonPath.empty()) {
        LOG("OpenXR ActiveRuntime JSON: %ls", runtimeJsonPath.c_str());
        if (!ExtractLibraryPathFromJson(runtimeJsonPath, dllPath)) {
            LOG("WARNING: Could not parse library_path from ActiveRuntime JSON");
        }
    }

    if (!dllPath.empty() && GetFileAttributesW(dllPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        LOG("Loading OpenXR runtime DLL: %ls", dllPath.c_str());
        m_runtimeModule = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!m_runtimeModule) {
            m_runtimeModule = LoadLibraryW(dllPath.c_str());
        }
    }

    if (!m_runtimeModule) {
        LOG("Trying fallback openxr_loader.dll...");
        m_runtimeModule = LoadLibraryW(L"openxr_loader.dll");
    }

    if (!m_runtimeModule) {
        LOG("ERROR: Failed to load any OpenXR runtime or loader DLL (err=%lu)", GetLastError());
        return false;
    }

    m_pfnGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(
        GetProcAddress(m_runtimeModule, "xrGetInstanceProcAddr"));

    if (!m_pfnGetInstanceProcAddr) {
        auto pfnNegotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
            GetProcAddress(m_runtimeModule, "xrNegotiateLoaderRuntimeInterface"));
        if (pfnNegotiate) {
            XrNegotiateLoaderInfo loaderInfo{};
            loaderInfo.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
            loaderInfo.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
            loaderInfo.structSize = sizeof(XrNegotiateLoaderInfo);
            loaderInfo.minInterfaceVersion = 1;
            loaderInfo.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
            loaderInfo.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
            loaderInfo.maxApiVersion = XR_MAKE_VERSION(1, 0xFFFF, 0xFFFFFFFF);

            XrNegotiateRuntimeRequest runtimeRequest{};
            runtimeRequest.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
            runtimeRequest.structVersion = XR_RUNTIME_INFO_STRUCT_VERSION;
            runtimeRequest.structSize = sizeof(XrNegotiateRuntimeRequest);

            XrResult res = pfnNegotiate(&loaderInfo, &runtimeRequest);
            if (XR_SUCCEEDED(res) && runtimeRequest.getInstanceProcAddr) {
                m_pfnGetInstanceProcAddr = runtimeRequest.getInstanceProcAddr;
                LOG("Negotiated OpenXR runtime interface! getInstanceProcAddr=%p", m_pfnGetInstanceProcAddr);
            } else {
                LOG("ERROR: xrNegotiateLoaderRuntimeInterface failed: %d", res);
            }
        }
    }

    if (!m_pfnGetInstanceProcAddr) {
        LOG("ERROR: Failed to resolve xrGetInstanceProcAddr");
        FreeLibrary(m_runtimeModule);
        m_runtimeModule = nullptr;
        return false;
    }
    return true;
}

#define GET_XR_PROC(name) \
    if (XR_FAILED(m_pfnGetInstanceProcAddr(m_instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&m_##name)))) { \
        LOG("ERROR: Failed to resolve OpenXR proc: " #name); \
        return false; \
    }

#define GET_XR_PROC_OPT(name) \
    if (XR_FAILED(m_pfnGetInstanceProcAddr(m_instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&m_##name)))) { \
        m_##name = nullptr; \
    }

bool OpenXRManager::CreateInstance() {
    if (m_instance != XR_NULL_HANDLE) return true;

    PFN_xrCreateInstance pfnCreateInstance = nullptr;
    if (XR_FAILED(m_pfnGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance",
            reinterpret_cast<PFN_xrVoidFunction*>(&pfnCreateInstance))) || !pfnCreateInstance) {
        LOG("ERROR: xrCreateInstance unavailable");
        return false;
    }
    m_xrCreateInstance = pfnCreateInstance;

    m_extBdController = false;
    m_extHpReverb = false;
    m_extFbTouchPro = false;
    m_extMetaTouchPlus = false;
    m_extCompositionLayerDepth = false;
    m_depthRuntimeOk = true;
    m_loggedFirstDepthSubmit = false;
    m_extCompositionLayerCylinder = false;
    m_cylinderRuntimeOk = true;
    m_loggedFirstCylinder = false;

    std::vector<const char*> enabledExts;
    enabledExts.push_back(XR_KHR_D3D11_ENABLE_EXTENSION_NAME);

    PFN_xrEnumerateInstanceExtensionProperties pfnEnumExts = nullptr;
    if (XR_SUCCEEDED(m_pfnGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties",
            reinterpret_cast<PFN_xrVoidFunction*>(&pfnEnumExts))) && pfnEnumExts) {
        uint32_t extCount = 0;
        if (XR_SUCCEEDED(pfnEnumExts(nullptr, 0, &extCount, nullptr)) && extCount > 0) {
            std::vector<XrExtensionProperties> avail(extCount, { XR_TYPE_EXTENSION_PROPERTIES });
            if (XR_SUCCEEDED(pfnEnumExts(nullptr, extCount, &extCount, avail.data()))) {
                auto hasExt = [&](const char* extName) -> bool {
                    for (uint32_t i = 0; i < extCount; ++i) {
                        if (strcmp(avail[i].extensionName, extName) == 0) return true;
                    }
                    return false;
                };
                if (hasExt(XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME);
                    m_extBdController = true;
                }
                if (hasExt(XR_EXT_HP_MIXED_REALITY_CONTROLLER_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_EXT_HP_MIXED_REALITY_CONTROLLER_EXTENSION_NAME);
                    m_extHpReverb = true;
                }
                if (hasExt(XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_FB_TOUCH_CONTROLLER_PRO_EXTENSION_NAME);
                    m_extFbTouchPro = true;
                }
                if (hasExt(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
                    m_extMetaTouchPlus = true;
                }
                if (hasExt(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
                    m_extCompositionLayerDepth = true;
                }
                if (hasExt(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
                    m_extCompositionLayerCylinder = true;
                }
                if (hasExt(XR_FB_PASSTHROUGH_EXTENSION_NAME)) {
                    enabledExts.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
                    m_extFbPassthrough = true;
                }
            }
        }
    }

    XrInstanceCreateInfo createInfo{ XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(createInfo.applicationInfo.applicationName, "Trackmania 2 OpenXR VR");
    createInfo.applicationInfo.applicationVersion = 4;
    strcpy_s(createInfo.applicationInfo.engineName, "GameBox");
    createInfo.applicationInfo.engineVersion = 4;
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    createInfo.enabledExtensionNames = enabledExts.data();

    XrResult res = m_xrCreateInstance(&createInfo, &m_instance);
    if (XR_FAILED(res)) {
        // Fallback: retry with strictly core KHR_D3D11_enable if optional extensions failed
        m_extBdController = m_extHpReverb = m_extFbTouchPro = m_extMetaTouchPlus = m_extCompositionLayerDepth = m_extCompositionLayerCylinder = false;
        const char* coreExt = XR_KHR_D3D11_ENABLE_EXTENSION_NAME;
        createInfo.enabledExtensionCount = 1;
        createInfo.enabledExtensionNames = &coreExt;
        res = m_xrCreateInstance(&createInfo, &m_instance);
        if (XR_FAILED(res)) {
            LOG("xrCreateInstance failed: %d", res);
            return false;
        }
    }

    GET_XR_PROC(xrDestroyInstance);
    GET_XR_PROC(xrGetSystem);
    GET_XR_PROC(xrGetSystemProperties);
    GET_XR_PROC(xrCreateSession);
    GET_XR_PROC(xrDestroySession);
    GET_XR_PROC(xrBeginSession);
    GET_XR_PROC(xrEndSession);
    GET_XR_PROC(xrWaitFrame);
    GET_XR_PROC(xrBeginFrame);
    GET_XR_PROC(xrEndFrame);
    GET_XR_PROC(xrLocateViews);
    GET_XR_PROC(xrCreateReferenceSpace);
    GET_XR_PROC(xrDestroySpace);
    GET_XR_PROC(xrEnumerateViewConfigurationViews);
    GET_XR_PROC(xrEnumerateSwapchainFormats);
    GET_XR_PROC(xrCreateSwapchain);
    GET_XR_PROC(xrDestroySwapchain);
    GET_XR_PROC(xrEnumerateSwapchainImages);
    GET_XR_PROC(xrAcquireSwapchainImage);
    GET_XR_PROC(xrWaitSwapchainImage);
    GET_XR_PROC(xrReleaseSwapchainImage);
    GET_XR_PROC(xrPollEvent);
    GET_XR_PROC(xrGetD3D11GraphicsRequirementsKHR);

    GET_XR_PROC_OPT(xrStringToPath);
    GET_XR_PROC_OPT(xrCreateActionSet);
    GET_XR_PROC_OPT(xrDestroyActionSet);
    GET_XR_PROC_OPT(xrCreateAction);
    GET_XR_PROC_OPT(xrDestroyAction);
    GET_XR_PROC_OPT(xrSuggestInteractionProfileBindings);
    GET_XR_PROC_OPT(xrAttachSessionActionSets);
    GET_XR_PROC_OPT(xrCreateActionSpace);
    GET_XR_PROC_OPT(xrSyncActions);
    GET_XR_PROC_OPT(xrGetActionStateBoolean);
    GET_XR_PROC_OPT(xrGetActionStateFloat);
    GET_XR_PROC_OPT(xrGetActionStateVector2f);
    GET_XR_PROC_OPT(xrLocateSpace);
    GET_XR_PROC_OPT(xrApplyHapticFeedback);
    GET_XR_PROC_OPT(xrGetCurrentInteractionProfile);
    GET_XR_PROC_OPT(xrPathToString);
    GET_XR_PROC_OPT(xrEnumerateEnvironmentBlendModes);
    if (m_extFbPassthrough) {
        GET_XR_PROC_OPT(xrCreatePassthroughFB);
        GET_XR_PROC_OPT(xrDestroyPassthroughFB);
        GET_XR_PROC_OPT(xrPassthroughStartFB);
        GET_XR_PROC_OPT(xrPassthroughPauseFB);
        GET_XR_PROC_OPT(xrCreatePassthroughLayerFB);
        GET_XR_PROC_OPT(xrDestroyPassthroughLayerFB);
        GET_XR_PROC_OPT(xrPassthroughLayerPauseFB);
        GET_XR_PROC_OPT(xrPassthroughLayerResumeFB);
    }

    if (m_getSystemFailCount == 0) {
        LOG("OpenXR instance created successfully (%p, exts: BD=%d HP=%d FB=%d Meta=%d Depth=%d Cyl=%d PT=%d)",
            m_instance, m_extBdController ? 1 : 0, m_extHpReverb ? 1 : 0,
            m_extFbTouchPro ? 1 : 0, m_extMetaTouchPlus ? 1 : 0,
            m_extCompositionLayerDepth ? 1 : 0,
            m_extCompositionLayerCylinder ? 1 : 0,
            m_extFbPassthrough ? 1 : 0);
    }
    return true;
}

bool OpenXRManager::CreateSession(ID3D11Device* device) {
    XrSystemGetInfo systemInfo{ XR_TYPE_SYSTEM_GET_INFO };
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;

    XrResult res = m_xrGetSystem(m_instance, &systemInfo, &m_systemId);
    if (XR_FAILED(res)) {
        if (m_getSystemFailCount == 0 || (m_getSystemFailCount % 10) == 0) {
            LOG("xrGetSystem returned %d (HMD not ready yet, attempt=%u)", res, m_getSystemFailCount + 1);
        }
        ++m_getSystemFailCount;
        return false;
    }
    m_getSystemFailCount = 0;

    XrSystemProperties sysProps{ XR_TYPE_SYSTEM_PROPERTIES };
    XrSystemPassthroughPropertiesFB ptProps{ XR_TYPE_SYSTEM_PASSTHROUGH_PROPERTIES_FB };
    if (m_extFbPassthrough) {
        sysProps.next = &ptProps;
    }
    if (XR_SUCCEEDED(m_xrGetSystemProperties(m_instance, m_systemId, &sysProps))) {
        strcpy_s(m_systemName, sysProps.systemName);
        m_supportsFbPassthrough = m_extFbPassthrough && (ptProps.supportsPassthrough == XR_TRUE);
        LOG("OpenXR System: %s (systemId=%llu, fbPassthrough=%d)",
            sysProps.systemName, static_cast<unsigned long long>(m_systemId),
            m_supportsFbPassthrough ? 1 : 0);
    }
    m_supportsAlphaBlend = false;
    if (m_xrEnumerateEnvironmentBlendModes) {
        uint32_t bmCnt = 0;
        if (XR_SUCCEEDED(m_xrEnumerateEnvironmentBlendModes(m_instance, m_systemId,
                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &bmCnt, nullptr)) && bmCnt > 0) {
            std::vector<XrEnvironmentBlendMode> bms(bmCnt);
            if (XR_SUCCEEDED(m_xrEnumerateEnvironmentBlendModes(m_instance, m_systemId,
                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, bmCnt, &bmCnt, bms.data()))) {
                for (auto bm : bms) {
                    if (bm == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                        m_supportsAlphaBlend = true;
                        break;
                    }
                }
            }
        }
        LOG("OpenXR Environment Blend Modes: alphaBlend=%d", m_supportsAlphaBlend ? 1 : 0);
    }

    uint32_t viewCount = 0;
    m_xrEnumerateViewConfigurationViews(m_instance, m_systemId,
        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr);
    if (viewCount >= 2) {
        std::vector<XrViewConfigurationView> configs(viewCount, { XR_TYPE_VIEW_CONFIGURATION_VIEW });
        m_xrEnumerateViewConfigurationViews(m_instance, m_systemId,
            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount, configs.data());
        m_viewConfigs[0] = configs[0];
        m_viewConfigs[1] = configs[1];
        LOG("Recommended per-eye resolution: %ux%u",
            m_viewConfigs[0].recommendedImageRectWidth, m_viewConfigs[0].recommendedImageRectHeight);
    }

    XrGraphicsRequirementsD3D11KHR req{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
    res = m_xrGetD3D11GraphicsRequirementsKHR(m_instance, m_systemId, &req);
    if (XR_FAILED(res)) {
        LOG("ERROR: xrGetD3D11GraphicsRequirementsKHR failed: %d", res);
        return false;
    }

    XrGraphicsBindingD3D11KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
    binding.device = device;

    XrSessionCreateInfo sessionInfo{ XR_TYPE_SESSION_CREATE_INFO };
    sessionInfo.next = &binding;
    sessionInfo.systemId = m_systemId;

    res = m_xrCreateSession(m_instance, &sessionInfo, &m_session);
    if (XR_FAILED(res)) {
        LOG("ERROR: xrCreateSession failed: %d", res);
        return false;
    }

    XrReferenceSpaceCreateInfo spaceInfo{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    res = m_xrCreateReferenceSpace(m_session, &spaceInfo, &m_localSpace);
    if (XR_FAILED(res)) {
        LOG("ERROR: xrCreateReferenceSpace(LOCAL) failed: %d", res);
        return false;
    }

    XrReferenceSpaceCreateInfo viewSpaceInfo{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    viewSpaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    viewSpaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    if (XR_FAILED(m_xrCreateReferenceSpace(m_session, &viewSpaceInfo, &m_viewSpace))) {
        LOG("WARNING: xrCreateReferenceSpace(VIEW) unavailable; head-locked HUD disabled");
        m_viewSpace = XR_NULL_HANDLE;
    }

    uint32_t fmtCount = 0;
    m_xrEnumerateSwapchainFormats(m_session, 0, &fmtCount, nullptr);
    if (fmtCount > 0) {
        std::vector<int64_t> fmts(fmtCount);
        m_xrEnumerateSwapchainFormats(m_session, fmtCount, &fmtCount, fmts.data());
        const DXGI_FORMAT preferred[] = {
            DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
            DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_B8G8R8A8_UNORM
        };
        bool picked = false;
        for (DXGI_FORMAT pref : preferred) {
            for (int64_t f : fmts) {
                if (static_cast<DXGI_FORMAT>(f) == pref) {
                    m_swapchainFormat = pref;
                    picked = true;
                    break;
                }
            }
            if (picked) break;
        }
        if (!picked) {
            m_swapchainFormat = static_cast<DXGI_FORMAT>(fmts[0]);
        }
        LOG("Selected OpenXR swapchain format: %d", static_cast<int>(m_swapchainFormat));

        m_depthSwapchainFormat = DXGI_FORMAT_UNKNOWN;
        if (m_extCompositionLayerDepth) {
            const DXGI_FORMAT preferredDepth[] = {
                DXGI_FORMAT_D32_FLOAT,
                DXGI_FORMAT_D24_UNORM_S8_UINT,
                DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
                DXGI_FORMAT_D16_UNORM
            };
            for (DXGI_FORMAT prefD : preferredDepth) {
                for (int64_t f : fmts) {
                    if (static_cast<DXGI_FORMAT>(f) == prefD) {
                        m_depthSwapchainFormat = prefD;
                        break;
                    }
                }
                if (m_depthSwapchainFormat != DXGI_FORMAT_UNKNOWN) break;
            }
            LOG("OpenXR depth swapchain format: %d (supported=%d)",
                static_cast<int>(m_depthSwapchainFormat),
                (m_depthSwapchainFormat != DXGI_FORMAT_UNKNOWN) ? 1 : 0);
        }
    }

    if (!InitActions()) {
        LOG("WARNING: OpenXR Actions initialization failed; VR controller support unavailable");
    }

    return true;
}

bool OpenXRManager::InitActions() {
    if (m_actionsInitialized) return true;
    if (!m_xrStringToPath || !m_xrCreateActionSet || !m_xrCreateAction ||
        !m_xrSuggestInteractionProfileBindings || !m_xrAttachSessionActionSets ||
        !m_xrCreateActionSpace || !m_xrSyncActions || !m_xrGetActionStateBoolean ||
        !m_xrGetActionStateFloat || !m_xrGetActionStateVector2f || !m_xrLocateSpace) {
        return false;
    }

    if (XR_FAILED(m_xrStringToPath(m_instance, "/user/hand/left", &m_handPaths[0])) ||
        XR_FAILED(m_xrStringToPath(m_instance, "/user/hand/right", &m_handPaths[1]))) {
        return false;
    }

    XrActionSetCreateInfo asInfo{ XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy_s(asInfo.actionSetName, "tm2_gameplay");
    strcpy_s(asInfo.localizedActionSetName, "Trackmania 2 VR Controls");
    asInfo.priority = 0;
    if (XR_FAILED(m_xrCreateActionSet(m_instance, &asInfo, &m_actionSet))) {
        DestroyActions();
        return false;
    }

    auto createAct = [&](const char* name, const char* locName, XrActionType type, uint32_t subCount, XrAction& outAct) -> bool {
        XrActionCreateInfo info{ XR_TYPE_ACTION_CREATE_INFO };
        strcpy_s(info.actionName, name);
        strcpy_s(info.localizedActionName, locName);
        info.actionType = type;
        info.countSubactionPaths = subCount;
        info.subactionPaths = (subCount > 0) ? m_handPaths : nullptr;
        return XR_SUCCEEDED(m_xrCreateAction(m_actionSet, &info, &outAct));
    };

    if (!createAct("aim_pose",   "Aim Pose",        XR_ACTION_TYPE_POSE_INPUT,        2, m_actAimPose) ||
        !createAct("grip_pose",  "Grip Pose",       XR_ACTION_TYPE_POSE_INPUT,        2, m_actGripPose) ||
        !createAct("trigger",    "Trigger",         XR_ACTION_TYPE_FLOAT_INPUT,       2, m_actTrigger) ||
        !createAct("grip",       "Grip",            XR_ACTION_TYPE_FLOAT_INPUT,       2, m_actGrip) ||
        !createAct("thumbstick", "Thumbstick",      XR_ACTION_TYPE_VECTOR2F_INPUT,    2, m_actThumbstick) ||
        !createAct("stick_clk",  "ThumbstickClick", XR_ACTION_TYPE_BOOLEAN_INPUT,     2, m_actThumbstickClick) ||
        !createAct("btn_a",      "Button A",        XR_ACTION_TYPE_BOOLEAN_INPUT,     0, m_actBtnA) ||
        !createAct("btn_b",      "Button B",        XR_ACTION_TYPE_BOOLEAN_INPUT,     0, m_actBtnB) ||
        !createAct("btn_x",      "Button X",        XR_ACTION_TYPE_BOOLEAN_INPUT,     0, m_actBtnX) ||
        !createAct("btn_y",      "Button Y",        XR_ACTION_TYPE_BOOLEAN_INPUT,     0, m_actBtnY) ||
        !createAct("btn_menu",   "Button Menu",     XR_ACTION_TYPE_BOOLEAN_INPUT,     0, m_actBtnMenu) ||
        !createAct("haptic",     "Haptics",         XR_ACTION_TYPE_VIBRATION_OUTPUT,  2, m_actHaptic)) {
        DestroyActions();
        return false;
    }

    auto toPath = [&](const char* str) -> XrPath {
        XrPath p = XR_NULL_PATH;
        if (XR_FAILED(m_xrStringToPath(m_instance, str, &p))) return XR_NULL_PATH;
        return p;
    };

    auto suggestProfile = [&](const char* profilePathStr, const std::vector<std::pair<XrAction, const char*>>& defs) {
        XrPath profPath = toPath(profilePathStr);
        if (profPath == XR_NULL_PATH) return;
        std::vector<XrActionSuggestedBinding> bindings;
        bindings.reserve(defs.size());
        for (const auto& d : defs) {
            XrPath p = toPath(d.second);
            if (d.first != XR_NULL_HANDLE && p != XR_NULL_PATH) {
                bindings.push_back({ d.first, p });
            }
        }
        if (bindings.empty()) return;
        XrInteractionProfileSuggestedBinding sb{ XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
        sb.interactionProfile = profPath;
        sb.suggestedBindings = bindings.data();
        sb.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
        XrResult bRes = m_xrSuggestInteractionProfileBindings(m_instance, &sb);
        LOG("OpenXR bindings [%s]: %zu entries, res=%d", profilePathStr, bindings.size(), bRes);
    };

    // 1) Oculus Touch (Meta Quest, Rift S, Virtual Desktop VDXR)
    const std::vector<std::pair<XrAction, const char*>> kTouchStyleBindings = {
        { m_actAimPose,         "/user/hand/left/input/aim/pose" },
        { m_actAimPose,         "/user/hand/right/input/aim/pose" },
        { m_actGripPose,        "/user/hand/left/input/grip/pose" },
        { m_actGripPose,        "/user/hand/right/input/grip/pose" },
        { m_actTrigger,         "/user/hand/left/input/trigger/value" },
        { m_actTrigger,         "/user/hand/right/input/trigger/value" },
        { m_actGrip,            "/user/hand/left/input/squeeze/value" },
        { m_actGrip,            "/user/hand/right/input/squeeze/value" },
        { m_actThumbstick,      "/user/hand/left/input/thumbstick" },
        { m_actThumbstick,      "/user/hand/right/input/thumbstick" },
        { m_actThumbstickClick, "/user/hand/left/input/thumbstick/click" },
        { m_actThumbstickClick, "/user/hand/right/input/thumbstick/click" },
        { m_actBtnA,            "/user/hand/right/input/a/click" },
        { m_actBtnB,            "/user/hand/right/input/b/click" },
        { m_actBtnX,            "/user/hand/left/input/x/click" },
        { m_actBtnY,            "/user/hand/left/input/y/click" },
        { m_actBtnMenu,         "/user/hand/left/input/menu/click" },
        { m_actHaptic,          "/user/hand/left/output/haptic" },
        { m_actHaptic,          "/user/hand/right/output/haptic" }
    };
    suggestProfile("/interaction_profiles/oculus/touch_controller", kTouchStyleBindings);
    if (m_extFbTouchPro) {
        suggestProfile("/interaction_profiles/facebook/touch_controller_pro", kTouchStyleBindings);
    }
    if (m_extMetaTouchPlus) {
        suggestProfile("/interaction_profiles/meta/touch_controller_plus", kTouchStyleBindings);
    }

    // 2) Pico 4 / Pico Neo 3 (when XR_BD_controller_interaction enabled)
    if (m_extBdController) {
        suggestProfile("/interaction_profiles/bytedance/pico4_controller", kTouchStyleBindings);
    }

    // 3) Valve Index Knuckles
    suggestProfile("/interaction_profiles/valve/index_controller", {
        { m_actAimPose,         "/user/hand/left/input/aim/pose" },
        { m_actAimPose,         "/user/hand/right/input/aim/pose" },
        { m_actGripPose,        "/user/hand/left/input/grip/pose" },
        { m_actGripPose,        "/user/hand/right/input/grip/pose" },
        { m_actTrigger,         "/user/hand/left/input/trigger/value" },
        { m_actTrigger,         "/user/hand/right/input/trigger/value" },
        { m_actGrip,            "/user/hand/left/input/squeeze/value" },
        { m_actGrip,            "/user/hand/right/input/squeeze/value" },
        { m_actThumbstick,      "/user/hand/left/input/thumbstick" },
        { m_actThumbstick,      "/user/hand/right/input/thumbstick" },
        { m_actThumbstickClick, "/user/hand/left/input/thumbstick/click" },
        { m_actThumbstickClick, "/user/hand/right/input/thumbstick/click" },
        { m_actBtnA,            "/user/hand/right/input/a/click" },
        { m_actBtnB,            "/user/hand/right/input/b/click" },
        { m_actBtnX,            "/user/hand/left/input/a/click" },
        { m_actBtnY,            "/user/hand/left/input/b/click" },
        { m_actBtnMenu,         "/user/hand/left/input/trackpad/click" },
        { m_actHaptic,          "/user/hand/left/output/haptic" },
        { m_actHaptic,          "/user/hand/right/output/haptic" }
    });

    // 4) HTC Vive Wands
    suggestProfile("/interaction_profiles/htc/vive_controller", {
        { m_actAimPose,         "/user/hand/left/input/aim/pose" },
        { m_actAimPose,         "/user/hand/right/input/aim/pose" },
        { m_actGripPose,        "/user/hand/left/input/grip/pose" },
        { m_actGripPose,        "/user/hand/right/input/grip/pose" },
        { m_actTrigger,         "/user/hand/left/input/trigger/value" },
        { m_actTrigger,         "/user/hand/right/input/trigger/value" },
        { m_actGrip,            "/user/hand/left/input/squeeze/click" },
        { m_actGrip,            "/user/hand/right/input/squeeze/click" },
        { m_actThumbstick,      "/user/hand/left/input/trackpad" },
        { m_actThumbstick,      "/user/hand/right/input/trackpad" },
        { m_actThumbstickClick, "/user/hand/left/input/trackpad/click" },
        { m_actThumbstickClick, "/user/hand/right/input/trackpad/click" },
        { m_actBtnB,            "/user/hand/right/input/menu/click" },
        { m_actBtnMenu,         "/user/hand/left/input/menu/click" },
        { m_actHaptic,          "/user/hand/left/output/haptic" },
        { m_actHaptic,          "/user/hand/right/output/haptic" }
    });

    // 5) Windows Mixed Reality & HP Reverb G2
    suggestProfile("/interaction_profiles/microsoft/motion_controller", {
        { m_actAimPose,         "/user/hand/left/input/aim/pose" },
        { m_actAimPose,         "/user/hand/right/input/aim/pose" },
        { m_actGripPose,        "/user/hand/left/input/grip/pose" },
        { m_actGripPose,        "/user/hand/right/input/grip/pose" },
        { m_actTrigger,         "/user/hand/left/input/trigger/value" },
        { m_actTrigger,         "/user/hand/right/input/trigger/value" },
        { m_actGrip,            "/user/hand/left/input/squeeze/click" },
        { m_actGrip,            "/user/hand/right/input/squeeze/click" },
        { m_actThumbstick,      "/user/hand/left/input/thumbstick" },
        { m_actThumbstick,      "/user/hand/right/input/thumbstick" },
        { m_actThumbstickClick, "/user/hand/left/input/thumbstick/click" },
        { m_actThumbstickClick, "/user/hand/right/input/thumbstick/click" },
        { m_actBtnA,            "/user/hand/right/input/trackpad/click" },
        { m_actBtnB,            "/user/hand/right/input/menu/click" },
        { m_actBtnX,            "/user/hand/left/input/trackpad/click" },
        { m_actBtnMenu,         "/user/hand/left/input/menu/click" },
        { m_actHaptic,          "/user/hand/left/output/haptic" },
        { m_actHaptic,          "/user/hand/right/output/haptic" }
    });
    if (m_extHpReverb) {
        suggestProfile("/interaction_profiles/hp/mixed_reality_controller", kTouchStyleBindings);
    }

    // 6) Fallback generic KHR simple controller bindings
    suggestProfile("/interaction_profiles/khr/simple_controller", {
        { m_actAimPose,  "/user/hand/left/input/aim/pose" },
        { m_actAimPose,  "/user/hand/right/input/aim/pose" },
        { m_actGripPose, "/user/hand/left/input/grip/pose" },
        { m_actGripPose, "/user/hand/right/input/grip/pose" },
        { m_actTrigger,  "/user/hand/left/input/select/click" },
        { m_actTrigger,  "/user/hand/right/input/select/click" },
        { m_actBtnMenu,  "/user/hand/left/input/menu/click" },
        { m_actHaptic,   "/user/hand/left/output/haptic" },
        { m_actHaptic,   "/user/hand/right/output/haptic" }
    });

    XrSessionActionSetsAttachInfo attachInfo{ XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &m_actionSet;
    XrResult attRes = m_xrAttachSessionActionSets(m_session, &attachInfo);
    if (XR_FAILED(attRes)) {
        LOG("ERROR: xrAttachSessionActionSets failed: %d", attRes);
        DestroyActions();
        return false;
    }

    for (int h = 0; h < 2; ++h) {
        XrActionSpaceCreateInfo spInfo{ XR_TYPE_ACTION_SPACE_CREATE_INFO };
        spInfo.action = m_actAimPose;
        spInfo.subactionPath = m_handPaths[h];
        spInfo.poseInActionSpace.orientation.w = 1.0f;
        if (XR_FAILED(m_xrCreateActionSpace(m_session, &spInfo, &m_aimSpace[h]))) {
            LOG("WARNING: xrCreateActionSpace(aim) failed for hand %d", h);
            m_aimSpace[h] = XR_NULL_HANDLE;
        }

        XrActionSpaceCreateInfo gripSpInfo{ XR_TYPE_ACTION_SPACE_CREATE_INFO };
        gripSpInfo.action = m_actGripPose;
        gripSpInfo.subactionPath = m_handPaths[h];
        gripSpInfo.poseInActionSpace.orientation.w = 1.0f;
        if (XR_FAILED(m_xrCreateActionSpace(m_session, &gripSpInfo, &m_gripSpace[h]))) {
            LOG("WARNING: xrCreateActionSpace(grip) failed for hand %d", h);
            m_gripSpace[h] = XR_NULL_HANDLE;
        }
    }

    m_actionsInitialized = true;
    RefreshDetectedControllerProfile();
    LOG("OpenXR controller actions & aim/grip spaces initialized successfully!");
    return true;
}

void OpenXRManager::RefreshDetectedControllerProfile() {
    auto containsI = [](const char* hay, const char* needle) -> bool {
        if (!hay || !needle) return false;
        std::string h(hay), n(needle);
        for (char& c : h) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        for (char& c : n) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        return h.find(n) != std::string::npos;
    };

    m_xrProfileStr[0] = '\0';
    if (m_session != XR_NULL_HANDLE && m_xrGetCurrentInteractionProfile && m_xrPathToString) {
        for (int pass = 1; pass >= 0; --pass) {
            if (m_handPaths[pass] == XR_NULL_PATH) continue;
            XrInteractionProfileState st{ XR_TYPE_INTERACTION_PROFILE_STATE };
            if (XR_SUCCEEDED(m_xrGetCurrentInteractionProfile(m_session, m_handPaths[pass], &st)) &&
                st.interactionProfile != XR_NULL_PATH) {
                uint32_t len = 0;
                if (XR_SUCCEEDED(m_xrPathToString(m_instance, st.interactionProfile,
                        sizeof(m_xrProfileStr), &len, m_xrProfileStr)) &&
                    m_xrProfileStr[0] != '\0') {
                    break;
                }
            }
        }
    }

    int det = VR_CTRL_PROF_OCULUS_TOUCH;
    if (containsI(m_xrProfileStr, "pico")) {
        det = VR_CTRL_PROF_PICO;
    } else if (containsI(m_xrProfileStr, "index")) {
        det = VR_CTRL_PROF_VALVE_INDEX;
    } else if (containsI(m_xrProfileStr, "vive")) {
        det = VR_CTRL_PROF_HTC_VIVE;
    } else if (containsI(m_xrProfileStr, "hp/mixed_reality") ||
               containsI(m_xrProfileStr, "motion_controller")) {
        det = VR_CTRL_PROF_WMR_REVERB;
    } else {
        // Virtual Desktop / OpenXR bridges often report oculus/touch_controller; disambiguate via systemName
        if (containsI(m_systemName, "pico")) {
            det = VR_CTRL_PROF_PICO;
        } else if (containsI(m_systemName, "index")) {
            det = VR_CTRL_PROF_VALVE_INDEX;
        } else if (containsI(m_systemName, "vive")) {
            det = VR_CTRL_PROF_HTC_VIVE;
        } else if (containsI(m_systemName, "reverb") || containsI(m_systemName, "wmr") ||
                   containsI(m_systemName, "windows")) {
            det = VR_CTRL_PROF_WMR_REVERB;
        } else {
            det = VR_CTRL_PROF_OCULUS_TOUCH;
        }
    }
    m_detectedCtrlProfile = det;
    LOG("OpenXR controller profile detected -> %d (xrPath='%s', sys='%s')",
        det, m_xrProfileStr, m_systemName);
}

int OpenXRManager::GetEffectiveControllerProfile(int& outDetected,
                                                 char* outSysName, size_t sysCap,
                                                 char* outXrPath, size_t pathCap) const {
    outDetected = m_detectedCtrlProfile;
    if (outSysName && sysCap > 0) snprintf(outSysName, sysCap, "%s", m_systemName);
    if (outXrPath && pathCap > 0) snprintf(outXrPath, pathCap, "%s", m_xrProfileStr);
    int manual = VR_CTRL_PROF_AUTO;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        manual = GetVRConfig().controllerProfile;
    }
    return (manual != VR_CTRL_PROF_AUTO) ? std::clamp(manual, 1, VR_CTRL_PROF_COUNT - 1) : outDetected;
}

void OpenXRManager::DestroyActions() {
    ReleaseAllEditorInputs();
    ReleaseLaserMouseIfHeld();
    {
        std::lock_guard<std::mutex> lock(m_ctrlMutex);
        m_ctrlInput = {};
    }
    m_ctrlSyncedThisFrame = false;
    m_lastTrigL = 0.0f;
    m_lastTrigR = 0.0f;
    m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
    m_peekHudHeld = false;
    m_prevPhotoBtnA = false;
    m_menuComboDownMs = 0;
    m_menuComboLatched = false;
    m_prevRawBtnA = false;
    m_btnAConsumedByMenu = false;
    m_tapBtnAPulseUntilMs = 0;
    m_prevRawBtnMenu = false;
    m_btnMenuConsumedByMenu = false;
    m_tapBtnMenuPulseUntilMs = 0;
    m_settingsTriggerLatch[0] = m_settingsTriggerLatch[1] = false;
    m_editorTriggerLatch[0] = m_editorTriggerLatch[1] = false;
    m_laserTriggerLatch[0] = m_laserTriggerLatch[1] = false;
    m_editorBtnLatchA = m_editorBtnLatchB = m_editorBtnLatchX = m_editorBtnLatchY = false;
    m_editorBtnLatchMenu = m_editorBtnLatchL3 = m_editorBtnLatchR3 = false;
    m_prevEditorForceFullUi = false;
    m_editorClickBlockUntilMs = 0;
    m_handHadHit[0] = m_handHadHit[1] = false;
    m_handLastU[0] = m_handLastU[1] = 0.5f;
    m_handLastV[0] = m_handLastV[1] = 0.5f;
    m_handHitDist[0] = m_handHitDist[1] = 0.0f;
    m_ctrlVisuals[0] = {};
    m_ctrlVisuals[1] = {};
    m_handLastMoveMs[0] = m_handLastMoveMs[1] = 0;
    m_activeOffQuadSinceMs = 0;
    m_laserHitValid = false;
    m_hasPrevLaserUV = false;

    for (int h = 0; h < 2; ++h) {
        if (m_aimSpace[h] != XR_NULL_HANDLE && m_xrDestroySpace) {
            m_xrDestroySpace(m_aimSpace[h]);
            m_aimSpace[h] = XR_NULL_HANDLE;
        }
        if (m_gripSpace[h] != XR_NULL_HANDLE && m_xrDestroySpace) {
            m_xrDestroySpace(m_gripSpace[h]);
            m_gripSpace[h] = XR_NULL_HANDLE;
        }
    }

    auto destroyAct = [&](XrAction& a) {
        if (a != XR_NULL_HANDLE && m_xrDestroyAction) {
            m_xrDestroyAction(a);
            a = XR_NULL_HANDLE;
        }
    };
    destroyAct(m_actAimPose);
    destroyAct(m_actGripPose);
    destroyAct(m_actTrigger);
    destroyAct(m_actGrip);
    destroyAct(m_actThumbstick);
    destroyAct(m_actThumbstickClick);
    destroyAct(m_actBtnA);
    destroyAct(m_actBtnB);
    destroyAct(m_actBtnX);
    destroyAct(m_actBtnY);
    destroyAct(m_actBtnMenu);
    destroyAct(m_actHaptic);

    if (m_actionSet != XR_NULL_HANDLE && m_xrDestroyActionSet) {
        m_xrDestroyActionSet(m_actionSet);
        m_actionSet = XR_NULL_HANDLE;
    }

    m_handPaths[0] = XR_NULL_PATH;
    m_handPaths[1] = XR_NULL_PATH;
    m_actionsInitialized = false;
}

bool OpenXRManager::InitBlitResources() {
    if (m_vs) return true;

    auto compileShader = [](const char* src, const char* dbgName, const char* entry, const char* target,
                            const D3D_SHADER_MACRO* macros, ID3DBlob** outBlob) -> bool {
        ID3DBlob* errBlob = nullptr;
        HRESULT hr = D3DCompile(src, strlen(src), dbgName, macros, nullptr,
                                entry, target, 0, 0, outBlob, &errBlob);
        if (FAILED(hr)) {
            LOG("ERROR: %s (%s) compile failed: %s", dbgName, entry,
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "unknown");
            if (errBlob) errBlob->Release();
            return false;
        }
        if (errBlob) errBlob->Release();
        return true;
    };

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* uiPsBlob = nullptr;
    ID3DBlob* compPsBlob = nullptr;
    ID3DBlob* mirrorPsBlob = nullptr;
    ID3DBlob* rearMirrorPsBlob = nullptr;

    if (!compileShader(g_blitVS, "TM2VR_BlitVS", "main", "vs_5_0", nullptr, &vsBlob)) return false;
    if (!compileShader(g_blitPS, "TM2VR_BlitPS", "main", "ps_5_0", nullptr, &psBlob)) {
        vsBlob->Release();
        return false;
    }
    if (!compileShader(g_uiBlitPS, "TM2VR_UIBlitPS", "main", "ps_5_0", nullptr, &uiPsBlob)) {
        vsBlob->Release();
        psBlob->Release();
        return false;
    }
    if (!compileShader(g_compositePS, "TM2VR_CompositePS", "main", "ps_5_0", nullptr, &compPsBlob)) {
        vsBlob->Release();
        psBlob->Release();
        uiPsBlob->Release();
        return false;
    }
    if (!compileShader(g_mirrorPS, "TM2VR_MirrorPS", "main", "ps_5_0", nullptr, &mirrorPsBlob)) {
        vsBlob->Release();
        psBlob->Release();
        uiPsBlob->Release();
        compPsBlob->Release();
        return false;
    }
    if (!compileShader(g_rearMirrorPS, "TM2VR_RearMirrorPS", "main", "ps_5_0", nullptr, &rearMirrorPsBlob)) {
        vsBlob->Release();
        psBlob->Release();
        uiPsBlob->Release();
        compPsBlob->Release();
        mirrorPsBlob->Release();
        return false;
    }

    HRESULT hr = m_d3d11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vs);
    vsBlob->Release();
    if (FAILED(hr)) {
        psBlob->Release(); uiPsBlob->Release(); compPsBlob->Release(); mirrorPsBlob->Release(); rearMirrorPsBlob->Release();
        return false;
    }

    hr = m_d3d11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps);
    psBlob->Release();
    if (FAILED(hr)) {
        uiPsBlob->Release(); compPsBlob->Release(); mirrorPsBlob->Release(); rearMirrorPsBlob->Release();
        ReleaseBlitResources();
        return false;
    }

    hr = m_d3d11Device->CreatePixelShader(uiPsBlob->GetBufferPointer(), uiPsBlob->GetBufferSize(), nullptr, &m_psUiBlit);
    uiPsBlob->Release();
    if (FAILED(hr)) {
        compPsBlob->Release(); mirrorPsBlob->Release(); rearMirrorPsBlob->Release();
        ReleaseBlitResources();
        return false;
    }

    hr = m_d3d11Device->CreatePixelShader(compPsBlob->GetBufferPointer(), compPsBlob->GetBufferSize(), nullptr, &m_psComposite);
    compPsBlob->Release();
    if (FAILED(hr)) {
        mirrorPsBlob->Release(); rearMirrorPsBlob->Release();
        ReleaseBlitResources();
        return false;
    }

    hr = m_d3d11Device->CreatePixelShader(mirrorPsBlob->GetBufferPointer(), mirrorPsBlob->GetBufferSize(), nullptr, &m_psMirror);
    mirrorPsBlob->Release();
    if (FAILED(hr)) {
        rearMirrorPsBlob->Release();
        ReleaseBlitResources();
        return false;
    }

    hr = m_d3d11Device->CreatePixelShader(rearMirrorPsBlob->GetBufferPointer(), rearMirrorPsBlob->GetBufferSize(), nullptr, &m_psRearMirror);
    rearMirrorPsBlob->Release();
    if (FAILED(hr)) {
        ReleaseBlitResources();
        return false;
    }

    auto createOptionalPS = [&](const char* src, const char* dbgName, const char* entry,
                                const D3D_SHADER_MACRO* macros, ID3D11PixelShader*& outPs) {
        ID3DBlob* blob = nullptr;
        if (!compileShader(src, dbgName, entry, "ps_5_0", macros, &blob) || !blob) {
            LOG("WARNING: Optional Stage 3 shader %s (%s) unavailable; fallback active", dbgName, entry);
            return;
        }
        HRESULT chr = m_d3d11Device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &outPs);
        blob->Release();
        if (FAILED(chr)) {
            LOG("WARNING: CreatePixelShader failed for %s (%s) (hr=0x%08X)", dbgName, entry, chr);
            outPs = nullptr;
        }
    };
    const D3D_SHADER_MACRO msaaDepthMacro[] = { { "MSAA_DEPTH", "1" }, { nullptr, nullptr } };
    createOptionalPS(g_fsrEasuPS,   "TM2VR_FsrEasuPS",        "main",     nullptr,        m_psFsrEasu);
    createOptionalPS(g_fsrRcasPS,   "TM2VR_FsrRcasPS",        "main",     nullptr,        m_psFsrRcas);
    createOptionalPS(g_nisPS,       "TM2VR_NisPS",            "main",     nullptr,        m_psNis);
    createOptionalPS(g_depthCopyPS, "TM2VR_DepthToRtvPS",     "main_rtv", nullptr,        m_psDepthToRtv);
    createOptionalPS(g_depthCopyPS, "TM2VR_DepthToRtvMsaaPS", "main_rtv", msaaDepthMacro, m_psDepthToRtvMsaa);
    createOptionalPS(g_depthCopyPS, "TM2VR_DepthToDsvPS",     "main_dsv", nullptr,        m_psDepthToDsv);
    createOptionalPS(g_depthCopyPS, "TM2VR_DepthToDsvMsaaPS", "main_dsv", msaaDepthMacro, m_psDepthToDsvMsaa);

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_d3d11Device->CreateSamplerState(&sampDesc, &m_sampler))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.ScissorEnable = FALSE;
    rsDesc.DepthClipEnable = FALSE;
    if (FAILED(m_d3d11Device->CreateRasterizerState(&rsDesc, &m_rsState))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsDesc{};
    dsDesc.DepthEnable = FALSE;
    dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsDesc.StencilEnable = FALSE;
    if (FAILED(m_d3d11Device->CreateDepthStencilState(&dsDesc, &m_dsState))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsWriteDesc{};
    dsWriteDesc.DepthEnable = TRUE;
    dsWriteDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsWriteDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dsWriteDesc.StencilEnable = FALSE;
    if (FAILED(m_d3d11Device->CreateDepthStencilState(&dsWriteDesc, &m_dsDepthWriteState))) {
        LOG("WARNING: Could not create depth-write D3D11 state; OpenXR depth submission disabled");
        m_dsDepthWriteState = nullptr;
    }

    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].BlendEnable = FALSE;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_d3d11Device->CreateBlendState(&blendDesc, &m_blendState))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(BlitParams);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_d3d11Device->CreateBuffer(&cbDesc, nullptr, &m_cbParams))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_BUFFER_DESC cbUiDesc{};
    cbUiDesc.ByteWidth = sizeof(UIBlitParams);
    cbUiDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbUiDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbUiDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_d3d11Device->CreateBuffer(&cbUiDesc, nullptr, &m_cbUiParams))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_BUFFER_DESC cbMirDesc{};
    cbMirDesc.ByteWidth = sizeof(MirrorParams);
    cbMirDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbMirDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbMirDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_d3d11Device->CreateBuffer(&cbMirDesc, nullptr, &m_cbMirrorParams))) {
        ReleaseBlitResources();
        return false;
    }

    D3D11_BUFFER_DESC cbPtDesc{};
    cbPtDesc.ByteWidth = sizeof(PassthroughMaskParams);
    cbPtDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbPtDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbPtDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_d3d11Device->CreateBuffer(&cbPtDesc, nullptr, &m_cbPassthroughParams))) {
        ReleaseBlitResources();
        return false;
    }

    if (!m_ctrlRenderer.Initialize(m_d3d11Device, m_d3d11Context)) {
        LOG("WARNING: VRControllerRenderer initialization failed; menu 3D controllers disabled");
    }

    LOG("D3D11 blit & 2-layer UI composite shader pipeline initialized");
    return true;
}

void OpenXRManager::ReleaseCopyTexture() {
    if (m_copySRV) { m_copySRV->Release(); m_copySRV = nullptr; }
    if (m_copyTex) { m_copyTex->Release(); m_copyTex = nullptr; }
    m_copyW = 0;
    m_copyH = 0;
    m_copySrcFmt = DXGI_FORMAT_UNKNOWN;
    m_copySrvFmt = DXGI_FORMAT_UNKNOWN;
}

void OpenXRManager::ReleaseDualLeftTexture() {
    if (m_dualLeftSRV) { m_dualLeftSRV->Release(); m_dualLeftSRV = nullptr; }
    if (m_dualLeftRTV) { m_dualLeftRTV->Release(); m_dualLeftRTV = nullptr; }
    if (m_dualLeftTex) { m_dualLeftTex->Release(); m_dualLeftTex = nullptr; }
    m_dualLeftW = 0;
    m_dualLeftH = 0;
    m_dualLeftSrcFmt = DXGI_FORMAT_UNKNOWN;
    m_dualLeftSrvFmt = DXGI_FORMAT_UNKNOWN;
    m_dualLeftWorldRendered.store(false, std::memory_order_relaxed);
    m_dualLeftCaptured.store(false, std::memory_order_relaxed);
}

bool OpenXRManager::EnsureDualLeftTexture(const D3D11_TEXTURE2D_DESC& bbDesc) {
    DXGI_FORMAT targetSrvFmt = ChooseSrvFormat(bbDesc.Format, m_swapchainFormat);
    if (m_dualLeftTex && m_dualLeftSRV &&
        m_dualLeftW == bbDesc.Width && m_dualLeftH == bbDesc.Height &&
        m_dualLeftSrcFmt == bbDesc.Format && m_dualLeftSrvFmt == targetSrvFmt) {
        return true;
    }

    ReleaseDualLeftTexture();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = bbDesc.Width;
    desc.Height = bbDesc.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = ToTypeless8Bit(bbDesc.Format);
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    HRESULT hr = m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_dualLeftTex);
    if (FAILED(hr) || !m_dualLeftTex) {
        LOG("ERROR: CreateTexture2D for dualLeftTex failed (hr=0x%08X, fmt=%d)", hr, desc.Format);
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = bbDesc.Format;
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvDesc.Texture2D.MipSlice = 0;
    if (FAILED(m_d3d11Device->CreateRenderTargetView(m_dualLeftTex, &rtvDesc, &m_dualLeftRTV))) {
        m_dualLeftRTV = nullptr; // Fallback to CopyResource if RTV unsupported for this format
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = targetSrvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    hr = m_d3d11Device->CreateShaderResourceView(m_dualLeftTex, &srvDesc, &m_dualLeftSRV);
    if (FAILED(hr) || !m_dualLeftSRV) {
        LOG("ERROR: CreateShaderResourceView for dualLeftTex failed (hr=0x%08X, srvFmt=%d)", hr, targetSrvFmt);
        ReleaseDualLeftTexture();
        return false;
    }

    m_dualLeftW = bbDesc.Width;
    m_dualLeftH = bbDesc.Height;
    m_dualLeftSrcFmt = bbDesc.Format;
    m_dualLeftSrvFmt = targetSrvFmt;
    LOG("Dual-Eye Left texture ready: %ux%u (bbFmt=%d, texFmt=%d, srvFmt=%d, msaa=%u)",
        m_dualLeftW, m_dualLeftH, bbDesc.Format, desc.Format, targetSrvFmt, bbDesc.SampleDesc.Count);
    return true;
}

void OpenXRManager::ReleaseOverlayTextures() {
    for (int i = 0; i < 2; ++i) {
        if (m_uiPickStaging[i]) { m_uiPickStaging[i]->Release(); m_uiPickStaging[i] = nullptr; }
        m_uiPickValid[i] = false;
        if (m_uiDialogStaging[i]) { m_uiDialogStaging[i]->Release(); m_uiDialogStaging[i] = nullptr; }
        m_uiDialogValid[i] = false;
    }
    m_uiPickWriteIdx = 0;
    m_lastUiProbeAlpha = 0;
    m_uiDialogWriteIdx = 0;
    m_editorCenterDialogActive = false;
    m_editorCenterDialogLastSeenMs = 0;
    if (m_uiMirrorSRV) { m_uiMirrorSRV->Release(); m_uiMirrorSRV = nullptr; }
    if (m_uiCleanSRV) { m_uiCleanSRV->Release(); m_uiCleanSRV = nullptr; }
    if (m_uiCleanTex) { m_uiCleanTex->Release(); m_uiCleanTex = nullptr; }
    if (m_worldMirrorSRV) { m_worldMirrorSRV->Release(); m_worldMirrorSRV = nullptr; }
    if (m_worldCleanSRV) { m_worldCleanSRV->Release(); m_worldCleanSRV = nullptr; }
    if (m_worldCleanTex) { m_worldCleanTex->Release(); m_worldCleanTex = nullptr; }
    m_ovW = 0;
    m_ovH = 0;
    m_ovBbFmt = DXGI_FORMAT_UNKNOWN;
    m_ovXrSrvFmt = DXGI_FORMAT_UNKNOWN;
    m_ovMirrorSrvFmt = DXGI_FORMAT_UNKNOWN;
    m_uiCapturedThisFrame.store(false, std::memory_order_relaxed);
}

void OpenXRManager::ReleaseUIBlendCache() {
    std::lock_guard<std::mutex> lock(m_blendCacheMutex);
    for (auto& kv : m_uiBlendCache) {
        if (kv.second) kv.second->Release();
    }
    m_uiBlendCache.clear();
}

void OpenXRManager::ReleaseMirrorTexture() {
    if (m_mirrorSRV) { m_mirrorSRV->Release(); m_mirrorSRV = nullptr; }
    if (m_mirrorTex) { m_mirrorTex->Release(); m_mirrorTex = nullptr; }
    m_mirrorW = 0;
    m_mirrorH = 0;
    m_mirrorFmt = DXGI_FORMAT_UNKNOWN;
    m_mirrorHasFrame = false;
    m_mirrorSmoothValid = false;
}

void OpenXRManager::ReleaseRearMirrorTexture() {
    if (m_rearMirrorSRV) { m_rearMirrorSRV->Release(); m_rearMirrorSRV = nullptr; }
    if (m_rearMirrorRTV) { m_rearMirrorRTV->Release(); m_rearMirrorRTV = nullptr; }
    if (m_rearMirrorTex) { m_rearMirrorTex->Release(); m_rearMirrorTex = nullptr; }
    m_rearMirrorFmt = DXGI_FORMAT_UNKNOWN;
    m_rearMirrorHasFrame.store(false, std::memory_order_relaxed);
}

bool OpenXRManager::EnsureRearMirrorTexture() {
    if (!m_d3d11Device) return false;
    const DXGI_FORMAT effFmt = IsSrgbFormat(m_swapchainFormat)
        ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (m_rearMirrorTex && m_rearMirrorRTV && m_rearMirrorSRV && m_rearMirrorFmt == effFmt) {
        return true;
    }
    ReleaseRearMirrorTexture();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kRearMirrorW;
    td.Height = kRearMirrorH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_d3d11Device->CreateTexture2D(&td, nullptr, &m_rearMirrorTex)) || !m_rearMirrorTex) {
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = effFmt;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvd.Texture2D.MipSlice = 0;
    if (FAILED(m_d3d11Device->CreateRenderTargetView(m_rearMirrorTex, &rtvd, &m_rearMirrorRTV)) || !m_rearMirrorRTV) {
        ReleaseRearMirrorTexture();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = effFmt;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    srvd.Texture2D.MostDetailedMip = 0;
    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_rearMirrorTex, &srvd, &m_rearMirrorSRV)) || !m_rearMirrorSRV) {
        ReleaseRearMirrorTexture();
        return false;
    }

    m_rearMirrorFmt = effFmt;
    return true;
}

void OpenXRManager::ReleaseUpscaleTexture() {
    if (m_upscaleSRV) { m_upscaleSRV->Release(); m_upscaleSRV = nullptr; }
    if (m_upscaleRTV) { m_upscaleRTV->Release(); m_upscaleRTV = nullptr; }
    if (m_upscaleTex) { m_upscaleTex->Release(); m_upscaleTex = nullptr; }
    m_upscaleW = 0;
    m_upscaleH = 0;
    m_upscaleFmt = DXGI_FORMAT_UNKNOWN;
}

bool OpenXRManager::EnsureUpscaleTexture(uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (!m_d3d11Device || width == 0u || height == 0u) return false;
    if (m_upscaleTex && m_upscaleRTV && m_upscaleSRV &&
        m_upscaleW == width && m_upscaleH == height && m_upscaleFmt == format) {
        return true;
    }
    ReleaseUpscaleTexture();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = ToTypeless8Bit(format);
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_d3d11Device->CreateTexture2D(&td, nullptr, &m_upscaleTex)) || !m_upscaleTex) {
        ReleaseUpscaleTexture();
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = format;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rtvd.Texture2D.MipSlice = 0;
    if (FAILED(m_d3d11Device->CreateRenderTargetView(m_upscaleTex, &rtvd, &m_upscaleRTV)) || !m_upscaleRTV) {
        ReleaseUpscaleTexture();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = format;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    srvd.Texture2D.MostDetailedMip = 0;
    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_upscaleTex, &srvd, &m_upscaleSRV)) || !m_upscaleSRV) {
        ReleaseUpscaleTexture();
        return false;
    }

    m_upscaleW = width;
    m_upscaleH = height;
    m_upscaleFmt = format;
    return true;
}

void OpenXRManager::ReleaseDepthResources() {
    m_dualLeftDepthValid.store(false, std::memory_order_release);
    m_aerDepthCaptured[0] = m_aerDepthCaptured[1] = false;
    if (m_dualLeftDepthSRV) { m_dualLeftDepthSRV->Release(); m_dualLeftDepthSRV = nullptr; }
    if (m_dualLeftDepthRTV) { m_dualLeftDepthRTV->Release(); m_dualLeftDepthRTV = nullptr; }
    if (m_dualLeftDepthTex) { m_dualLeftDepthTex->Release(); m_dualLeftDepthTex = nullptr; }
    m_dualLeftDepthW = 0;
    m_dualLeftDepthH = 0;
    if (m_depthCopySRV) { m_depthCopySRV->Release(); m_depthCopySRV = nullptr; }
    if (m_depthCopyTex) { m_depthCopyTex->Release(); m_depthCopyTex = nullptr; }
    m_depthCopyW = 0;
    m_depthCopyH = 0;
    m_depthCopySamples = 1;
    m_depthCopySrcFmt = DXGI_FORMAT_UNKNOWN;
}

bool OpenXRManager::EnsureDepthCopyTexture(uint32_t width, uint32_t height, uint32_t sampleCount, DXGI_FORMAT srcFmt) {
    if (!m_d3d11Device || width == 0u || height == 0u) return false;
    const DXGI_FORMAT srvFmt = ToDepthSrvFormat(srcFmt);
    if (srvFmt == DXGI_FORMAT_UNKNOWN) return false;
    const uint32_t effSamples = (std::max)(sampleCount, 1u);
    if (m_depthCopyTex && m_depthCopySRV &&
        m_depthCopyW == width && m_depthCopyH == height &&
        m_depthCopySamples == effSamples && m_depthCopySrcFmt == srcFmt) {
        return true;
    }
    if (m_depthCopySRV) { m_depthCopySRV->Release(); m_depthCopySRV = nullptr; }
    if (m_depthCopyTex) { m_depthCopyTex->Release(); m_depthCopyTex = nullptr; }
    m_depthCopyW = 0;
    m_depthCopyH = 0;
    m_depthCopySamples = 1;
    m_depthCopySrcFmt = DXGI_FORMAT_UNKNOWN;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = ToTypelessDepthFormat(srcFmt);
    td.SampleDesc.Count = effSamples;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_d3d11Device->CreateTexture2D(&td, nullptr, &m_depthCopyTex)) || !m_depthCopyTex) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = srvFmt;
    if (effSamples > 1u) {
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
    } else {
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        srvd.Texture2D.MostDetailedMip = 0;
    }
    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_depthCopyTex, &srvd, &m_depthCopySRV)) || !m_depthCopySRV) {
        m_depthCopyTex->Release();
        m_depthCopyTex = nullptr;
        return false;
    }

    m_depthCopyW = width;
    m_depthCopyH = height;
    m_depthCopySamples = effSamples;
    m_depthCopySrcFmt = srcFmt;
    return true;
}

bool OpenXRManager::EnsureDualLeftDepthTexture(uint32_t width, uint32_t height) {
    if (!m_d3d11Device || width == 0u || height == 0u) return false;
    if (m_dualLeftDepthTex && m_dualLeftDepthRTV && m_dualLeftDepthSRV &&
        m_dualLeftDepthW == width && m_dualLeftDepthH == height) {
        return true;
    }
    m_dualLeftDepthValid.store(false, std::memory_order_release);
    if (m_dualLeftDepthSRV) { m_dualLeftDepthSRV->Release(); m_dualLeftDepthSRV = nullptr; }
    if (m_dualLeftDepthRTV) { m_dualLeftDepthRTV->Release(); m_dualLeftDepthRTV = nullptr; }
    if (m_dualLeftDepthTex) { m_dualLeftDepthTex->Release(); m_dualLeftDepthTex = nullptr; }
    m_dualLeftDepthW = 0;
    m_dualLeftDepthH = 0;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_d3d11Device->CreateTexture2D(&td, nullptr, &m_dualLeftDepthTex)) || !m_dualLeftDepthTex) {
        return false;
    }

    if (FAILED(m_d3d11Device->CreateRenderTargetView(m_dualLeftDepthTex, nullptr, &m_dualLeftDepthRTV)) || !m_dualLeftDepthRTV) {
        m_dualLeftDepthTex->Release();
        m_dualLeftDepthTex = nullptr;
        return false;
    }
    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_dualLeftDepthTex, nullptr, &m_dualLeftDepthSRV)) || !m_dualLeftDepthSRV) {
        m_dualLeftDepthRTV->Release(); m_dualLeftDepthRTV = nullptr;
        m_dualLeftDepthTex->Release(); m_dualLeftDepthTex = nullptr;
        return false;
    }

    m_dualLeftDepthW = width;
    m_dualLeftDepthH = height;
    return true;
}

void OpenXRManager::ReleaseBlitResources() {
    m_ctrlRenderer.Shutdown();
    ReleaseGpuPerfQueries();
    ReleaseCopyTexture();
    ReleaseDualLeftTexture();
    ReleaseUpscaleTexture();
    ReleaseDepthResources();
    ReleaseRearMirrorTexture();
    ReleaseMirrorTexture();
    ReleaseOverlayTextures();
    ReleaseUIBlendCache();
    if (m_cbPassthroughParams) { m_cbPassthroughParams->Release(); m_cbPassthroughParams = nullptr; }
    if (m_cbMirrorParams) { m_cbMirrorParams->Release(); m_cbMirrorParams = nullptr; }
    if (m_cbUiParams) { m_cbUiParams->Release(); m_cbUiParams = nullptr; }
    if (m_cbParams) { m_cbParams->Release(); m_cbParams = nullptr; }
    if (m_blendState) { m_blendState->Release(); m_blendState = nullptr; }
    if (m_dsDepthWriteState) { m_dsDepthWriteState->Release(); m_dsDepthWriteState = nullptr; }
    if (m_dsState) { m_dsState->Release(); m_dsState = nullptr; }
    if (m_rsState) { m_rsState->Release(); m_rsState = nullptr; }
    if (m_sampler) { m_sampler->Release(); m_sampler = nullptr; }
    if (m_psDepthToDsvMsaa) { m_psDepthToDsvMsaa->Release(); m_psDepthToDsvMsaa = nullptr; }
    if (m_psDepthToDsv) { m_psDepthToDsv->Release(); m_psDepthToDsv = nullptr; }
    if (m_psDepthToRtvMsaa) { m_psDepthToRtvMsaa->Release(); m_psDepthToRtvMsaa = nullptr; }
    if (m_psDepthToRtv) { m_psDepthToRtv->Release(); m_psDepthToRtv = nullptr; }
    if (m_psNis) { m_psNis->Release(); m_psNis = nullptr; }
    if (m_psFsrRcas) { m_psFsrRcas->Release(); m_psFsrRcas = nullptr; }
    if (m_psFsrEasu) { m_psFsrEasu->Release(); m_psFsrEasu = nullptr; }
    if (m_psRearMirror) { m_psRearMirror->Release(); m_psRearMirror = nullptr; }
    if (m_psMirror) { m_psMirror->Release(); m_psMirror = nullptr; }
    if (m_psComposite) { m_psComposite->Release(); m_psComposite = nullptr; }
    if (m_psUiBlit) { m_psUiBlit->Release(); m_psUiBlit = nullptr; }
    if (m_ps) { m_ps->Release(); m_ps = nullptr; }
    if (m_vs) { m_vs->Release(); m_vs = nullptr; }
}

bool OpenXRManager::EnsureCopyTexture(const D3D11_TEXTURE2D_DESC& bbDesc) {
    DXGI_FORMAT targetSrvFmt = ChooseSrvFormat(bbDesc.Format, m_swapchainFormat);
    if (m_copyTex && m_copySRV &&
        m_copyW == bbDesc.Width && m_copyH == bbDesc.Height &&
        m_copySrcFmt == bbDesc.Format && m_copySrvFmt == targetSrvFmt) {
        return true;
    }

    ReleaseCopyTexture();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = bbDesc.Width;
    desc.Height = bbDesc.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = ToTypeless8Bit(bbDesc.Format);
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_copyTex);
    if (FAILED(hr)) {
        LOG("ERROR: CreateTexture2D for copyTex failed (hr=0x%08X, fmt=%d)", hr, desc.Format);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = targetSrvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    hr = m_d3d11Device->CreateShaderResourceView(m_copyTex, &srvDesc, &m_copySRV);
    if (FAILED(hr)) {
        LOG("ERROR: CreateShaderResourceView failed (hr=0x%08X, srvFmt=%d)", hr, targetSrvFmt);
        ReleaseCopyTexture();
        return false;
    }

    m_copyW = bbDesc.Width;
    m_copyH = bbDesc.Height;
    m_copySrcFmt = bbDesc.Format;
    m_copySrvFmt = targetSrvFmt;
    LOG("Copy texture ready: %ux%u (bbFmt=%d, texFmt=%d, srvFmt=%d, msaa=%u)",
        m_copyW, m_copyH, bbDesc.Format, desc.Format, targetSrvFmt, bbDesc.SampleDesc.Count);
    return true;
}

bool OpenXRManager::EnsureOverlayTextures(const D3D11_TEXTURE2D_DESC& bbDesc, DXGI_FORMAT rtvFmt) {
    DXGI_FORMAT effectiveRtvFmt = (rtvFmt != DXGI_FORMAT_UNKNOWN) ? rtvFmt : bbDesc.Format;
    DXGI_FORMAT xrSrvFmt = ChooseSrvFormat(bbDesc.Format, m_swapchainFormat);
    DXGI_FORMAT mirrorSrvFmt = ChooseSrvFormat(bbDesc.Format, effectiveRtvFmt);

    if (m_worldCleanTex && m_worldCleanSRV && m_worldMirrorSRV &&
        m_uiCleanTex && m_uiCleanSRV && m_uiMirrorSRV &&
        m_ovW == bbDesc.Width && m_ovH == bbDesc.Height &&
        m_ovBbFmt == bbDesc.Format && m_ovXrSrvFmt == xrSrvFmt && m_ovMirrorSrvFmt == mirrorSrvFmt) {
        return true;
    }

    ReleaseOverlayTextures();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = bbDesc.Width;
    desc.Height = bbDesc.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = ToTypeless8Bit(bbDesc.Format);
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_worldCleanTex)) ||
        FAILED(m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_uiCleanTex))) {
        LOG("ERROR: Failed to create overlay separation textures (%ux%u fmt=%d)", bbDesc.Width, bbDesc.Height, desc.Format);
        ReleaseOverlayTextures();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = xrSrvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_worldCleanTex, &srvDesc, &m_worldCleanSRV)) ||
        FAILED(m_d3d11Device->CreateShaderResourceView(m_uiCleanTex, &srvDesc, &m_uiCleanSRV))) {
        LOG("ERROR: Failed to create XR overlay SRVs (fmt=%d)", xrSrvFmt);
        ReleaseOverlayTextures();
        return false;
    }

    if (mirrorSrvFmt == xrSrvFmt) {
        m_worldMirrorSRV = m_worldCleanSRV;
        m_worldMirrorSRV->AddRef();
        m_uiMirrorSRV = m_uiCleanSRV;
        m_uiMirrorSRV->AddRef();
    } else {
        srvDesc.Format = mirrorSrvFmt;
        if (FAILED(m_d3d11Device->CreateShaderResourceView(m_worldCleanTex, &srvDesc, &m_worldMirrorSRV)) ||
            FAILED(m_d3d11Device->CreateShaderResourceView(m_uiCleanTex, &srvDesc, &m_uiMirrorSRV))) {
            LOG("ERROR: Failed to create mirror overlay SRVs (fmt=%d)", mirrorSrvFmt);
            ReleaseOverlayTextures();
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width = 5;
    stDesc.Height = 5;
    stDesc.MipLevels = 1;
    stDesc.ArraySize = 1;
    stDesc.Format = desc.Format;
    stDesc.SampleDesc.Count = 1;
    stDesc.SampleDesc.Quality = 0;
    stDesc.Usage = D3D11_USAGE_STAGING;
    stDesc.BindFlags = 0;
    stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(m_d3d11Device->CreateTexture2D(&stDesc, nullptr, &m_uiPickStaging[i]))) {
            LOG("WARNING: Could not create 5x5 Editor UI alpha probe staging texture %d (fmt=%d)", i, stDesc.Format);
            m_uiPickStaging[i] = nullptr;
        }
        m_uiPickValid[i] = false;
    }
    m_uiPickWriteIdx = 0;
    m_lastUiProbeAlpha = 0;

    D3D11_TEXTURE2D_DESC dlgDesc = stDesc;
    dlgDesc.Width = 5;
    dlgDesc.Height = 1;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(m_d3d11Device->CreateTexture2D(&dlgDesc, nullptr, &m_uiDialogStaging[i]))) {
            LOG("WARNING: Could not create 5x1 Editor center-dialog probe staging texture %d (fmt=%d)", i, dlgDesc.Format);
            m_uiDialogStaging[i] = nullptr;
        }
        m_uiDialogValid[i] = false;
    }
    m_uiDialogWriteIdx = 0;
    m_editorCenterDialogActive = false;
    m_editorCenterDialogLastSeenMs = 0;

    m_ovW = bbDesc.Width;
    m_ovH = bbDesc.Height;
    m_ovBbFmt = bbDesc.Format;
    m_ovXrSrvFmt = xrSrvFmt;
    m_ovMirrorSrvFmt = mirrorSrvFmt;
    LOG("UI separation textures ready: %ux%u (bbFmt=%d, xrSrvFmt=%d, mirrorSrvFmt=%d)",
        m_ovW, m_ovH, bbDesc.Format, xrSrvFmt, mirrorSrvFmt);
    return true;
}

ID3D11BlendState* OpenXRManager::GetUIBlendState(ID3D11BlendState* orig) {
    if (!m_d3d11Device || !t_captureCtx) return nullptr;

    ID3D11RenderTargetView* curRTV = nullptr;
    t_captureCtx->OMGetRenderTargets(1, &curRTV, nullptr);
    if (curRTV) curRTV->Release();
    if (curRTV != nullptr && curRTV != t_capturedGameRTV) {
        return nullptr;
    }

    D3D11_BLEND_DESC origDesc{};
    if (orig) {
        orig->GetDesc(&origDesc);
    } else {
        origDesc.AlphaToCoverageEnable = FALSE;
        origDesc.IndependentBlendEnable = FALSE;
        origDesc.RenderTarget[0].BlendEnable = FALSE;
        origDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        origDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        origDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        origDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        origDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        origDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        origDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }

    D3D11_BLEND_DESC uiDesc = BuildTransmittanceUIBlendDesc(origDesc);

    std::lock_guard<std::mutex> lock(m_blendCacheMutex);
    for (const auto& entry : m_uiBlendCache) {
        if (memcmp(&entry.first, &uiDesc, sizeof(D3D11_BLEND_DESC)) == 0) {
            return entry.second;
        }
    }

    ID3D11BlendState* created = nullptr;
    if (FAILED(m_d3d11Device->CreateBlendState(&uiDesc, &created)) || !created) {
        return nullptr;
    }
    m_uiBlendCache.push_back({ uiDesc, created });
    return created;
}

bool OpenXRManager::BeginUIOverlayCapture(UIOverlayCaptureState& outState) {
    outState = {};
    if (!m_d3d11Context || !m_d3d11Device) return false;

    IDXGISwapChain* sc = m_gameSwapChain.load(std::memory_order_acquire);
    if (!sc) return false;

    ID3D11RenderTargetView* gameRTV = nullptr;
    m_d3d11Context->OMGetRenderTargets(1, &gameRTV, nullptr);
    if (!gameRTV) return false;

    ID3D11Resource* rtRes = nullptr;
    gameRTV->GetResource(&rtRes);
    ID3D11Texture2D* rtTex = nullptr;
    if (rtRes) {
        rtRes->QueryInterface(IID_PPV_ARGS(&rtTex));
        rtRes->Release();
    }

    ID3D11Texture2D* bbTex = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bbTex))) || !bbTex || rtTex != bbTex) {
        if (bbTex) bbTex->Release();
        if (rtTex) rtTex->Release();
        gameRTV->Release();
        return false;
    }
    rtTex->Release();

    D3D11_TEXTURE2D_DESC bbDesc{};
    bbTex->GetDesc(&bbDesc);
    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    gameRTV->GetDesc(&rtvDesc);

    if (!EnsureOverlayTextures(bbDesc, rtvDesc.Format)) {
        bbTex->Release();
        gameRTV->Release();
        return false;
    }

    if (!m_uiCapturedThisFrame.load(std::memory_order_acquire)) {
        if (bbDesc.SampleDesc.Count > 1) {
            m_d3d11Context->ResolveSubresource(m_worldCleanTex, 0, bbTex, 0, bbDesc.Format);
        } else {
            m_d3d11Context->CopyResource(m_worldCleanTex, bbTex);
        }
        const float clearUi[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        m_d3d11Context->ClearRenderTargetView(gameRTV, clearUi);
    } else {
        if (bbDesc.SampleDesc.Count > 1) {
            BlitSRVToRTV(gameRTV, m_uiMirrorSRV, bbDesc.Width, bbDesc.Height);
        } else {
            m_d3d11Context->CopyResource(bbTex, m_uiCleanTex);
        }
    }

    m_d3d11Context->OMGetBlendState(&outState.prevBlend, outState.prevFactor, &outState.prevMask);
    outState.gameRTV = gameRTV;
    outState.gameBB = bbTex;

    t_capturingUI = true;
    t_captureCtx = m_d3d11Context;
    t_capturedGameRTV = gameRTV;

    ID3D11BlendState* initState = GetUIBlendState(outState.prevBlend);
    if (initState) {
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, initState, outState.prevFactor, outState.prevMask);
    }

    return true;
}

void OpenXRManager::EndUIOverlayCapture(UIOverlayCaptureState& state) {
    t_capturingUI = false;
    t_captureCtx = nullptr;
    t_capturedGameRTV = nullptr;

    if (m_d3d11Context) {
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, state.prevBlend, state.prevFactor, state.prevMask);
    }
    if (state.prevBlend) {
        state.prevBlend->Release();
        state.prevBlend = nullptr;
    }

    if (m_d3d11Context && state.gameBB && state.gameRTV && m_uiCleanTex) {
        D3D11_TEXTURE2D_DESC bbDesc{};
        state.gameBB->GetDesc(&bbDesc);
        if (bbDesc.SampleDesc.Count > 1) {
            m_d3d11Context->ResolveSubresource(m_uiCleanTex, 0, state.gameBB, 0, bbDesc.Format);
        } else {
            m_d3d11Context->CopyResource(m_uiCleanTex, state.gameBB);
        }

        m_uiCapturedThisFrame.store(true, std::memory_order_release);
        if (!m_loggedFirstUICapture.exchange(true, std::memory_order_relaxed)) {
            LOG("First separated 3D World + transparent UI frame captured!");
        }

        CompositeWorldAndUIToRTV(state.gameRTV, bbDesc.Width, bbDesc.Height);
    }

    if (state.gameBB) {
        state.gameBB->Release();
        state.gameBB = nullptr;
    }
    if (state.gameRTV) {
        state.gameRTV->Release();
        state.gameRTV = nullptr;
    }
}

void OpenXRManager::CompositeWorldAndUIToRTV(ID3D11RenderTargetView* targetRTV, uint32_t width, uint32_t height) {
    if (!m_d3d11Context || !targetRTV || !m_psComposite || !m_worldMirrorSRV || !m_uiMirrorSRV) return;

    D3D11StateBackup guard(m_d3d11Context);

    m_d3d11Context->OMSetRenderTargets(1, &targetRTV, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_d3d11Context->RSSetViewports(1, &vp);
    m_d3d11Context->RSSetState(m_rsState);

    const float bf[4] = { 0, 0, 0, 0 };
    D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
    m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

    m_d3d11Context->IASetInputLayout(nullptr);
    m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
    m_d3d11Context->PSSetShader(m_psComposite, nullptr, 0);
    m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
    m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
    m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

    ID3D11ShaderResourceView* srvs[2] = { m_worldMirrorSRV, m_uiMirrorSRV };
    m_d3d11Context->PSSetShaderResources(0, 2, srvs);
    m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);

    m_d3d11Context->Draw(3, 0);
}

void OpenXRManager::BlitSRVToRTV(ID3D11RenderTargetView* targetRTV, ID3D11ShaderResourceView* srcSRV,
                                 uint32_t width, uint32_t height) {
    if (!m_d3d11Context || !targetRTV || !srcSRV || !m_ps) return;

    D3D11StateBackup guard(m_d3d11Context);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        auto* p = static_cast<BlitParams*>(mapped.pData);
        p->uMin = 0.0f;
        p->vMin = 0.0f;
        p->uSize = 1.0f;
        p->vSize = 1.0f;
        p->vigStrength = 0.0f;
        p->vigInner = 0.55f;
        p->vigOuter = 1.25f;
        p->fadeBlack = 0.0f;
        p->invSrcW = 0.0f;
        p->invSrcH = 0.0f;
        p->casStrength = 0.0f;
        p->pad1 = 0.0f;
        p->srcW = static_cast<float>(width);
        p->srcH = static_cast<float>(height);
        p->dstW = static_cast<float>(width);
        p->dstH = static_cast<float>(height);
        m_d3d11Context->Unmap(m_cbParams, 0);
    }

    m_d3d11Context->OMSetRenderTargets(1, &targetRTV, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_d3d11Context->RSSetViewports(1, &vp);
    m_d3d11Context->RSSetState(m_rsState);

    const float bf[4] = { 0, 0, 0, 0 };
    D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
    m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

    m_d3d11Context->IASetInputLayout(nullptr);
    m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
    m_d3d11Context->PSSetShader(m_ps, nullptr, 0);
    m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
    m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
    m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

    m_d3d11Context->PSSetShaderResources(0, 1, &srcSRV);
    m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
    m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);

    m_d3d11Context->Draw(3, 0);
}

void OpenXRManager::DestroySwapchain(OpenXRSwapchain& sc) {
    for (auto* rtv : sc.rtvs) {
        if (rtv) rtv->Release();
    }
    sc.rtvs.clear();
    sc.images.clear();
    if (sc.handle != XR_NULL_HANDLE && m_xrDestroySwapchain) {
        m_xrDestroySwapchain(sc.handle);
        sc.handle = XR_NULL_HANDLE;
    }
    sc.width = 0;
    sc.height = 0;
    sc.format = DXGI_FORMAT_UNKNOWN;
}

void OpenXRManager::DestroyAllSwapchains() {
    DestroySwapchain(m_eyeSwapchains[0]);
    DestroySwapchain(m_eyeSwapchains[1]);
    DestroyDepthSwapchain(m_depthSwapchains[0]);
    DestroyDepthSwapchain(m_depthSwapchains[1]);
    DestroySwapchain(m_ctrlEyeSwapchains[0]);
    DestroySwapchain(m_ctrlEyeSwapchains[1]);
    DestroySwapchain(m_quadSwapchain);
    DestroySwapchain(m_settingsSwapchain);
    DestroySwapchain(m_overlaySwapchain);
    DestroySwapchain(m_perfSwapchain);
    DestroySwapchain(m_rearMirrorSwapchain);
    DestroySwapchain(m_chatSwapchain);
    DestroySwapchain(m_smHitSwapchain);
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        DestroySwapchain(m_hudSwapchains[i]);
    }
}

void OpenXRManager::DestroyDepthSwapchain(OpenXRDepthSwapchain& sc) {
    for (auto* dsv : sc.dsvs) {
        if (dsv) dsv->Release();
    }
    sc.dsvs.clear();
    sc.images.clear();
    if (sc.handle != XR_NULL_HANDLE && m_xrDestroySwapchain) {
        m_xrDestroySwapchain(sc.handle);
        sc.handle = XR_NULL_HANDLE;
    }
    sc.width = 0;
    sc.height = 0;
    sc.format = DXGI_FORMAT_UNKNOWN;
}

bool OpenXRManager::EnsureDepthSwapchain(OpenXRDepthSwapchain& sc, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_UNKNOWN || width == 0u || height == 0u) return false;
    if (sc.handle != XR_NULL_HANDLE && sc.width == width && sc.height == height && sc.format == format) {
        return true;
    }

    DestroyDepthSwapchain(sc);

    XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
    info.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = format;
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;

    XrResult res = m_xrCreateSwapchain(m_session, &info, &sc.handle);
    if (XR_FAILED(res)) {
        LOG("ERROR: xrCreateSwapchain depth (%ux%u fmt=%d) failed: %d", width, height, format, res);
        m_depthRuntimeOk = false;
        return false;
    }

    uint32_t count = 0;
    m_xrEnumerateSwapchainImages(sc.handle, 0, &count, nullptr);
    sc.images.resize(count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    m_xrEnumerateSwapchainImages(sc.handle, count, &count,
                                 reinterpret_cast<XrSwapchainImageBaseHeader*>(sc.images.data()));

    sc.dsvs.resize(count, nullptr);
    for (uint32_t i = 0; i < count; ++i) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = format;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dsvd.Texture2D.MipSlice = 0;
        HRESULT hr = m_d3d11Device->CreateDepthStencilView(sc.images[i].texture, &dsvd, &sc.dsvs[i]);
        if (FAILED(hr)) {
            LOG("ERROR: CreateDepthStencilView failed for depth swapchain image %u (hr=0x%08X)", i, hr);
            DestroyDepthSwapchain(sc);
            m_depthRuntimeOk = false;
            return false;
        }
    }

    sc.width = width;
    sc.height = height;
    sc.format = format;
    LOG("OpenXR Depth Swapchain created: %ux%u fmt=%d (%u images)", width, height, format, count);
    return true;
}

void OpenXRManager::ComputeEyeSwapchainSize(uint32_t bbW, uint32_t bbH, int upscalerMode,
                                            uint32_t& outW, uint32_t& outH) const {
    outW = bbW;
    outH = bbH;
    if (bbW == 0u || bbH == 0u) return;
    if (upscalerMode != VR_UPSCALE_FSR1 && upscalerMode != VR_UPSCALE_NIS) return;

    const uint32_t recW = m_viewConfigs[0].recommendedImageRectWidth;
    const uint32_t recH = m_viewConfigs[0].recommendedImageRectHeight;
    if (recW < 640u || recH < 640u) return;

    const double aspect = static_cast<double>(bbW) / static_cast<double>(bbH);
    const double recPixels = static_cast<double>(recW) * static_cast<double>(recH);
    const double nativeH = std::sqrt(recPixels / (std::max)(aspect, 0.5)) * 1.09;
    uint32_t targetH = static_cast<uint32_t>(std::lround(nativeH));
    targetH = (targetH + 7u) & ~7u;
    targetH = std::clamp(targetH, bbH, 2304u);
    uint32_t targetW = static_cast<uint32_t>(std::lround(static_cast<double>(targetH) * aspect));
    targetW = (targetW + 7u) & ~7u;
    targetW = std::clamp(targetW, bbW, 4096u);
    outW = targetW;
    outH = targetH;
}

bool OpenXRManager::ResolveSceneDepthToRTV(ID3D11RenderTargetView* dstRtv, uint32_t dstW, uint32_t dstH,
                                           float& outNearZ, float& outFarZ) {
    if (!dstRtv || !m_d3d11Context || !m_vs || !m_cbParams || !m_psDepthToRtv) return false;

    D3D11Hook::CapturedSceneDepth snap{};
    if (!D3D11Hook::AcquireSceneDepthSnapshot(snap)) return false;

    ID3D11ShaderResourceView* srcSRV = snap.srv;
    if (!srcSRV) {
        if (EnsureDepthCopyTexture(snap.width, snap.height, snap.sampleCount, snap.format)) {
            m_d3d11Context->CopyResource(m_depthCopyTex, snap.tex);
            srcSRV = m_depthCopySRV;
        }
    }
    const bool isMsaa = (snap.sampleCount > 1u);
    const uint32_t srcW = snap.width;
    const uint32_t srcH = snap.height;

    if (!srcSRV) {
        if (snap.srv) snap.srv->Release();
        if (snap.tex) snap.tex->Release();
        return false;
    }

    ID3D11PixelShader* ps = isMsaa ? m_psDepthToRtvMsaa : m_psDepthToRtv;
    if (!ps) {
        if (snap.srv) snap.srv->Release();
        if (snap.tex) snap.tex->Release();
        return false;
    }

    uint32_t zMode = 2u;
    GameHooks::GetLastSceneDepthParams(outNearZ, outFarZ, zMode);
    const bool invertZ = (zMode >= 2u);

    {
        D3D11StateBackup guard(m_d3d11Context);

        // Bind target BEFORE binding depth SRV so source depth texture is unbound from DSV first
        m_d3d11Context->OMSetRenderTargets(1, &dstRtv, nullptr);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            *p = {};
            p->uSize = 1.0f;
            p->vSize = 1.0f;
            p->vigStrength = invertZ ? 1.0f : 0.0f;
            p->srcW = static_cast<float>(srcW);
            p->srcH = static_cast<float>(srcH);
            p->dstW = static_cast<float>(dstW);
            p->dstH = static_cast<float>(dstH);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH), 0.0f, 1.0f };
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);
        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);
        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(ps, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->PSSetShaderResources(0, 1, &srcSRV);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);
        m_d3d11Context->Draw(3, 0);
    }

    if (snap.srv) snap.srv->Release();
    if (snap.tex) snap.tex->Release();
    return true;
}

bool OpenXRManager::BlitDepthSRVToDepthSwapchain(OpenXRDepthSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                                                 uint32_t srcW, uint32_t srcH, bool isMsaa, bool invertZ) {
    if (sc.handle == XR_NULL_HANDLE || !srcSRV || !m_d3d11Context || !m_vs || !m_cbParams || !m_dsDepthWriteState) {
        return false;
    }
    ID3D11PixelShader* ps = isMsaa ? m_psDepthToDsvMsaa : m_psDepthToDsv;
    if (!ps) return false;

    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(m_xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
        return false;
    }

    XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(m_xrWaitSwapchainImage(sc.handle, &waitInfo))) {
        XrSwapchainImageReleaseInfo relInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        m_xrReleaseSwapchainImage(sc.handle, &relInfo);
        return false;
    }

    {
        D3D11StateBackup guard(m_d3d11Context);

        ID3D11DepthStencilView* dsv = sc.dsvs[imageIndex];
        m_d3d11Context->OMSetRenderTargets(0, nullptr, dsv);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            *p = {};
            p->uSize = 1.0f;
            p->vSize = 1.0f;
            p->vigStrength = invertZ ? 1.0f : 0.0f;
            p->srcW = static_cast<float>(srcW);
            p->srcH = static_cast<float>(srcH);
            p->dstW = static_cast<float>(sc.width);
            p->dstH = static_cast<float>(sc.height);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(sc.width), static_cast<float>(sc.height), 0.0f, 1.0f };
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);
        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsDepthWriteState, 0);
        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(ps, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->PSSetShaderResources(0, 1, &srcSRV);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);
        m_d3d11Context->Draw(3, 0);
    }

    XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    m_xrReleaseSwapchainImage(sc.handle, &releaseInfo);
    return true;
}

bool OpenXRManager::CaptureLiveSceneDepthToSwapchain(OpenXRDepthSwapchain& sc, float& outNearZ, float& outFarZ) {
    D3D11Hook::CapturedSceneDepth snap{};
    if (!D3D11Hook::AcquireSceneDepthSnapshot(snap)) return false;

    ID3D11ShaderResourceView* srcSRV = snap.srv;
    if (!srcSRV) {
        if (EnsureDepthCopyTexture(snap.width, snap.height, snap.sampleCount, snap.format)) {
            m_d3d11Context->CopyResource(m_depthCopyTex, snap.tex);
            srcSRV = m_depthCopySRV;
        }
    }
    bool ok = false;
    if (srcSRV) {
        uint32_t zMode = 2u;
        GameHooks::GetLastSceneDepthParams(outNearZ, outFarZ, zMode);
        ok = BlitDepthSRVToDepthSwapchain(sc, srcSRV, snap.width, snap.height,
                                          snap.sampleCount > 1u, zMode >= 2u);
    }
    if (snap.srv) snap.srv->Release();
    if (snap.tex) snap.tex->Release();
    return ok;
}

bool OpenXRManager::EnsureSwapchain(OpenXRSwapchain& sc, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (sc.handle != XR_NULL_HANDLE && sc.width == width && sc.height == height && sc.format == format) {
        return true;
    }

    DestroySwapchain(sc);

    XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = format;
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;

    XrResult res = m_xrCreateSwapchain(m_session, &info, &sc.handle);
    if (XR_FAILED(res)) {
        LOG("ERROR: xrCreateSwapchain (%ux%u fmt=%d) failed: %d", width, height, format, res);
        return false;
    }

    uint32_t count = 0;
    m_xrEnumerateSwapchainImages(sc.handle, 0, &count, nullptr);
    sc.images.resize(count, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
    m_xrEnumerateSwapchainImages(sc.handle, count, &count,
                                 reinterpret_cast<XrSwapchainImageBaseHeader*>(sc.images.data()));

    sc.rtvs.resize(count, nullptr);
    for (uint32_t i = 0; i < count; ++i) {
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = format;
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        HRESULT hr = m_d3d11Device->CreateRenderTargetView(sc.images[i].texture, &rtvDesc, &sc.rtvs[i]);
        if (FAILED(hr)) {
            LOG("ERROR: CreateRenderTargetView failed for swapchain image %u (hr=0x%08X)", i, hr);
            DestroySwapchain(sc);
            return false;
        }
    }

    sc.width = width;
    sc.height = height;
    sc.format = format;
    LOG("Swapchain created: %ux%u fmt=%d (%u images)", width, height, format, count);
    return true;
}

bool OpenXRManager::BlitSRVToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                                       float uMin, float vMin, float uSize, float vSize,
                                       float vigStrength, float vigInner, float vigOuter,
                                       float casStrength, uint32_t srcW, uint32_t srcH,
                                       float fadeBlack, int upscalerMode,
                                       bool allowPassthroughMask, int eyeIdx,
                                       const XrView* eyeView, const VRConfig* ptCfg,
                                       bool ptHighlightBorder) {
    (void)eyeIdx;
    if (!srcSRV) return false;

    const uint32_t effSrcW = (srcW > 0u) ? srcW : sc.width;
    const uint32_t effSrcH = (srcH > 0u) ? srcH : sc.height;
    const bool useFsrTwoPass = (upscalerMode == VR_UPSCALE_FSR1) &&
        m_psFsrEasu && m_psFsrRcas &&
        (sc.width > effSrcW || sc.height > effSrcH) &&
        EnsureUpscaleTexture(sc.width, sc.height, sc.format);

    if (useFsrTwoPass) {
        D3D11StateBackup guard(m_d3d11Context);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            p->uMin = uMin;
            p->vMin = vMin;
            p->uSize = uSize;
            p->vSize = vSize;
            p->vigStrength = 0.0f;
            p->vigInner = vigInner;
            p->vigOuter = vigOuter;
            p->fadeBlack = 0.0f;
            p->invSrcW = 1.0f / static_cast<float>(effSrcW);
            p->invSrcH = 1.0f / static_cast<float>(effSrcH);
            p->casStrength = std::clamp(casStrength, 0.0f, 1.0f);
            p->pad1 = 0.0f;
            p->srcW = static_cast<float>(effSrcW);
            p->srcH = static_cast<float>(effSrcH);
            p->dstW = static_cast<float>(sc.width);
            p->dstH = static_cast<float>(sc.height);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }

        m_d3d11Context->OMSetRenderTargets(1, &m_upscaleRTV, nullptr);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(sc.width);
        vp.Height = static_cast<float>(sc.height);
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);
        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);
        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(m_psFsrEasu, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->PSSetShaderResources(0, 1, &srcSRV);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);
        m_d3d11Context->Draw(3, 0);
    }

    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(m_xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
        return false;
    }

    XrSwapchainImageWaitInfo waitImageInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitImageInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(m_xrWaitSwapchainImage(sc.handle, &waitImageInfo))) {
        XrSwapchainImageReleaseInfo relInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        m_xrReleaseSwapchainImage(sc.handle, &relInfo);
        return false;
    }

    {
        D3D11StateBackup guard(m_d3d11Context);

        ID3D11ShaderResourceView* passSrcSRV = useFsrTwoPass ? m_upscaleSRV : srcSRV;
        const float passU = useFsrTwoPass ? 0.0f : uMin;
        const float passV = useFsrTwoPass ? 0.0f : vMin;
        const float passUSz = useFsrTwoPass ? 1.0f : uSize;
        const float passVSz = useFsrTwoPass ? 1.0f : vSize;
        const uint32_t passSrcW = useFsrTwoPass ? sc.width : effSrcW;
        const uint32_t passSrcH = useFsrTwoPass ? sc.height : effSrcH;

        ID3D11PixelShader* passPS = m_ps;
        if (upscalerMode == VR_UPSCALE_FSR1 && m_psFsrRcas) {
            passPS = m_psFsrRcas;
        } else if (upscalerMode == VR_UPSCALE_NIS && m_psNis) {
            passPS = m_psNis;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            p->uMin = passU;
            p->vMin = passV;
            p->uSize = passUSz;
            p->vSize = passVSz;
            p->vigStrength = vigStrength;
            p->vigInner = vigInner;
            p->vigOuter = vigOuter;
            p->fadeBlack = std::clamp(fadeBlack, 0.0f, 1.0f);
            p->invSrcW = (passSrcW > 0u) ? (1.0f / static_cast<float>(passSrcW)) : 0.0f;
            p->invSrcH = (passSrcH > 0u) ? (1.0f / static_cast<float>(passSrcH)) : 0.0f;
            p->casStrength = std::clamp(casStrength, 0.0f, 1.0f);
            p->pad1 = 0.0f;
            p->srcW = static_cast<float>(passSrcW);
            p->srcH = static_cast<float>(passSrcH);
            p->dstW = static_cast<float>(sc.width);
            p->dstH = static_cast<float>(sc.height);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }

        ID3D11RenderTargetView* rtv = sc.rtvs[imageIndex];
        m_d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(sc.width);
        vp.Height = static_cast<float>(sc.height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);

        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(passPS, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

        m_d3d11Context->PSSetShaderResources(0, 1, &passSrcSRV);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);
        if (m_cbPassthroughParams) {
            D3D11_MAPPED_SUBRESOURCE ptMap{};
            if (SUCCEEDED(m_d3d11Context->Map(m_cbPassthroughParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &ptMap))) {
                auto* pt = static_cast<PassthroughMaskParams*>(ptMap.pData);
                memset(pt, 0, sizeof(*pt));
                if (allowPassthroughMask && eyeView && ptCfg) {
                    const XrPosef ptPose = (m_repositionMode.load(std::memory_order_relaxed) == REPOS_MODE_PASSTHROUGH)
                        ? m_reposLivePose : ComputePassthroughPose(*ptCfg);
                    const XrQuaternionf invEyeQ = ConjQuatXR(NormalizeQuatXR(eyeView->pose.orientation));
                    const XrVector3f dPos{
                        ptPose.position.x - eyeView->pose.position.x,
                        ptPose.position.y - eyeView->pose.position.y,
                        ptPose.position.z - eyeView->pose.position.z
                    };
                    const XrVector3f centerE = RotateVecXR(invEyeQ, dPos);
                    const XrQuaternionf relQ = NormalizeQuatXR(MulQuatXR(invEyeQ, NormalizeQuatXR(ptPose.orientation)));
                    const XrVector3f rightE = RotateVecXR(relQ, { 1.0f, 0.0f, 0.0f });
                    const XrVector3f upE    = RotateVecXR(relQ, { 0.0f, 1.0f, 0.0f });
                    pt->enabled        = 1.0f;
                    pt->feather        = std::clamp(ptCfg->mrPassthroughFeather, 0.005f, 0.20f);
                    pt->opacity        = std::clamp(ptCfg->mrPassthroughOpacity, 0.0f, 1.0f);
                    pt->reposHighlight = ptHighlightBorder ? 1.0f : 0.0f;
                    pt->tanL = std::tan(eyeView->fov.angleLeft);
                    pt->tanR = std::tan(eyeView->fov.angleRight);
                    pt->tanB = std::tan(eyeView->fov.angleDown);
                    pt->tanT = std::tan(eyeView->fov.angleUp);
                    pt->cx = centerE.x; pt->cy = centerE.y; pt->cz = centerE.z;
                    pt->halfW = 0.5f * std::clamp(ptCfg->mrPassthroughPose.width, 0.16f, 1.50f);
                    pt->rx = rightE.x; pt->ry = rightE.y; pt->rz = rightE.z;
                    pt->halfH = 0.5f * std::clamp(ptCfg->mrPassthroughHeight, 0.12f, 0.85f);
                    pt->ux = upE.x; pt->uy = upE.y; pt->uz = upE.z;
                }
                m_d3d11Context->Unmap(m_cbPassthroughParams, 0);
            }
            m_d3d11Context->PSSetConstantBuffers(1, 1, &m_cbPassthroughParams);
        }

        m_d3d11Context->Draw(3, 0);
    }

    XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    m_xrReleaseSwapchainImage(sc.handle, &releaseInfo);
    return true;
}

bool OpenXRManager::BlitRearMirrorToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                                              bool repositioning, float fadeBlack) {
    if (!srcSRV || !m_psRearMirror || !m_vs || !m_cbParams) return false;

    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(m_xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
        return false;
    }

    XrSwapchainImageWaitInfo waitImageInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitImageInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(m_xrWaitSwapchainImage(sc.handle, &waitImageInfo))) {
        XrSwapchainImageReleaseInfo relInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        m_xrReleaseSwapchainImage(sc.handle, &relInfo);
        return false;
    }

    {
        D3D11StateBackup guard(m_d3d11Context);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            p->uMin = static_cast<float>(sc.width);
            p->vMin = static_cast<float>(sc.height);
            p->uSize = repositioning ? 1.0f : 0.0f;
            p->vSize = 1.0f;
            p->vigStrength = 0.0f;
            p->vigInner = 0.0f;
            p->vigOuter = 0.0f;
            p->fadeBlack = std::clamp(fadeBlack, 0.0f, 1.0f);
            p->invSrcW = 0.0f;
            p->invSrcH = 0.0f;
            p->casStrength = 0.0f;
            p->pad1 = 0.0f;
            p->srcW = static_cast<float>(sc.width);
            p->srcH = static_cast<float>(sc.height);
            p->dstW = static_cast<float>(sc.width);
            p->dstH = static_cast<float>(sc.height);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }

        ID3D11RenderTargetView* rtv = sc.rtvs[imageIndex];
        m_d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(sc.width);
        vp.Height = static_cast<float>(sc.height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);

        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(m_psRearMirror, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

        m_d3d11Context->PSSetShaderResources(0, 1, &srcSRV);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);

        m_d3d11Context->Draw(3, 0);
    }

    XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    m_xrReleaseSwapchainImage(sc.handle, &releaseInfo);
    return true;
}

bool OpenXRManager::BlitToSwapchain(OpenXRSwapchain& sc, ID3D11Texture2D* gameBackBuffer,
                                    float uMin, float vMin, float uSize, float vSize,
                                    float vigStrength, float vigInner, float vigOuter,
                                    float casStrength, float fadeBlack) {
    D3D11_TEXTURE2D_DESC bbDesc{};
    gameBackBuffer->GetDesc(&bbDesc);
    if (!EnsureCopyTexture(bbDesc)) return false;

    if (bbDesc.SampleDesc.Count > 1) {
        m_d3d11Context->ResolveSubresource(m_copyTex, 0, gameBackBuffer, 0, bbDesc.Format);
    } else {
        m_d3d11Context->CopyResource(m_copyTex, gameBackBuffer);
    }

    return BlitSRVToSwapchain(sc, m_copySRV, uMin, vMin, uSize, vSize, vigStrength, vigInner, vigOuter,
                              casStrength, bbDesc.Width, bbDesc.Height, fadeBlack);
}

bool OpenXRManager::EnsureMirrorTexture(const D3D11_TEXTURE2D_DESC& bbDesc, DXGI_FORMAT rtvFmt) {
    const DXGI_FORMAT effRtvFmt = (rtvFmt != DXGI_FORMAT_UNKNOWN) ? rtvFmt : bbDesc.Format;
    const DXGI_FORMAT targetSrvFmt = ChooseSrvFormat(bbDesc.Format, effRtvFmt);
    if (m_mirrorTex && m_mirrorSRV &&
        m_mirrorW == bbDesc.Width && m_mirrorH == bbDesc.Height &&
        m_mirrorFmt == targetSrvFmt) {
        return true;
    }

    ReleaseMirrorTexture();

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = bbDesc.Width;
    desc.Height = bbDesc.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = ToTypeless8Bit(bbDesc.Format);
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_mirrorTex)) || !m_mirrorTex) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = targetSrvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;
    if (FAILED(m_d3d11Device->CreateShaderResourceView(m_mirrorTex, &srvDesc, &m_mirrorSRV)) || !m_mirrorSRV) {
        ReleaseMirrorTexture();
        return false;
    }

    m_mirrorW = bbDesc.Width;
    m_mirrorH = bbDesc.Height;
    m_mirrorFmt = targetSrvFmt;
    return true;
}

void OpenXRManager::RenderDesktopMirror(ID3D11Texture2D* gameBackBuffer, VRDesktopMirrorMode mode, float zoom, bool crop16x9) {
    if (mode == VR_MIRROR_RAW) return;
    if (!gameBackBuffer || !m_d3d11Device || !m_d3d11Context || !m_vs || !m_psMirror || !m_cbMirrorParams) {
        return;
    }
    if (mode != VR_MIRROR_OFF && (!m_mirrorHasFrame || !m_mirrorSRV)) {
        return;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    gameBackBuffer->GetDesc(&bbDesc);
    if (bbDesc.Width == 0 || bbDesc.Height == 0) return;

    const bool isTypeless =
        bbDesc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
        bbDesc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
        bbDesc.Format == DXGI_FORMAT_B8G8R8X8_TYPELESS;
    ID3D11RenderTargetView* bbRTV = nullptr;
    if (isTypeless) {
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = ChooseSrvFormat(bbDesc.Format,
            (m_ovBbFmt != DXGI_FORMAT_UNKNOWN) ? m_ovBbFmt : m_swapchainFormat);
        rtvDesc.ViewDimension = (bbDesc.SampleDesc.Count > 1)
            ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(m_d3d11Device->CreateRenderTargetView(gameBackBuffer, &rtvDesc, &bbRTV))) {
            return;
        }
    } else {
        if (FAILED(m_d3d11Device->CreateRenderTargetView(gameBackBuffer, nullptr, &bbRTV))) {
            return;
        }
    }

    const bool isCinemaMirror = (mode == VR_MIRROR_CINEMA);
    const float effZoom = isCinemaMirror
        ? std::clamp((std::max)(zoom, 1.15f), 1.00f, 1.40f)
        : std::clamp(zoom, 1.00f, 1.40f);
    const float invZoom = 1.0f / effZoom;
    const float bbAspect = static_cast<float>(bbDesc.Width) / static_cast<float>(bbDesc.Height);
    const float targetAspect = crop16x9 ? (16.0f / 9.0f) : bbAspect;

    const float rawTanH = std::fabs(std::tan(m_mirrorEyeFov.angleRight) - std::tan(m_mirrorEyeFov.angleLeft));
    const float rawTanV = std::fabs(std::tan(m_mirrorEyeFov.angleUp) - std::tan(m_mirrorEyeFov.angleDown));
    const float tanH = (rawTanH > 0.2f) ? rawTanH : 1.8f;
    const float tanV = (rawTanV > 0.2f) ? rawTanV : 1.8f;
    const float fovAspect = crop16x9 ? std::clamp(tanH / tanV, 0.50f, 2.20f) : targetAspect;

    float uScale = invZoom;
    float vScale = invZoom;
    if (crop16x9) {
        if (targetAspect >= fovAspect) {
            uScale = invZoom;
            vScale = invZoom * (fovAspect / targetAspect);
        } else {
            uScale = invZoom * (targetAspect / fovAspect);
            vScale = invZoom;
        }
    }

    float uShift = 0.0f;
    float vShift = 0.0f;
    float cosRoll = 1.0f;
    float sinRoll = 0.0f;
    const bool clearBlack = (mode == VR_MIRROR_OFF);

    if (mode == VR_MIRROR_STABILIZED || isCinemaMirror) {
        const ULONGLONG now = GetTickCount64();
        float dt = 0.011f;
        if (m_mirrorLastTickMs != 0 && now >= m_mirrorLastTickMs) {
            dt = std::clamp(static_cast<float>(now - m_mirrorLastTickMs) / 1000.0f, 0.001f, 0.05f);
        }
        m_mirrorLastTickMs = now;

        const XrQuaternionf targetQ = NormalizeQuatXR(m_mirrorEyeQuat);
        if (!m_mirrorSmoothValid) {
            m_mirrorSmoothQuat = targetQ;
            m_mirrorSmoothValid = true;
        } else {
            const float rate = isCinemaMirror ? 2.8f : 7.5f;
            const float alpha = 1.0f - std::exp(-dt * rate);
            float dot = m_mirrorSmoothQuat.x * targetQ.x + m_mirrorSmoothQuat.y * targetQ.y +
                        m_mirrorSmoothQuat.z * targetQ.z + m_mirrorSmoothQuat.w * targetQ.w;
            XrQuaternionf adjT = targetQ;
            if (dot < 0.0f) {
                adjT.x = -adjT.x; adjT.y = -adjT.y; adjT.z = -adjT.z; adjT.w = -adjT.w;
            }
            m_mirrorSmoothQuat = NormalizeQuatXR({
                m_mirrorSmoothQuat.x + (adjT.x - m_mirrorSmoothQuat.x) * alpha,
                m_mirrorSmoothQuat.y + (adjT.y - m_mirrorSmoothQuat.y) * alpha,
                m_mirrorSmoothQuat.z + (adjT.z - m_mirrorSmoothQuat.z) * alpha,
                m_mirrorSmoothQuat.w + (adjT.w - m_mirrorSmoothQuat.w) * alpha
            });
        }

        const XrQuaternionf qDiff = NormalizeQuatXR(MulQuatXR(ConjQuatXR(m_mirrorSmoothQuat), targetQ));
        const XrVector3f f = RotateVecXR(qDiff, { 0.0f, 0.0f, -1.0f });
        const XrVector3f u = RotateVecXR(qDiff, { 0.0f, 1.0f, 0.0f });
        const float dYaw = std::atan2(-f.x, -f.z);
        const float dPitch = std::asin(std::clamp(f.y, -0.95f, 0.95f));
        const float rollScale = isCinemaMirror ? 0.55f : 0.35f;
        const float maxRoll = (std::max)(0.0f, (1.0f - invZoom) * rollScale);
        const float dRoll = std::clamp(std::atan2(u.x, u.y), -maxRoll, maxRoll);

        const float maxMarginU = (std::max)(0.0f, 0.5f * (1.0f - uScale) - 0.006f);
        const float maxMarginV = (std::max)(0.0f, 0.5f * (1.0f - vScale) - 0.006f);
        uShift = std::clamp(dYaw / (std::max)(0.5f, tanH), -maxMarginU, maxMarginU);
        vShift = std::clamp(dPitch / (std::max)(0.5f, tanV), -maxMarginV, maxMarginV);
        cosRoll = std::cos(-dRoll);
        sinRoll = std::sin(-dRoll);
    }

    {
        D3D11StateBackup guard(m_d3d11Context);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbMirrorParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<MirrorParams*>(mapped.pData);
            p->uShift = uShift;
            p->vShift = vShift;
            p->invZoom = invZoom;
            p->aspectRatio = targetAspect;
            p->cosRoll = cosRoll;
            p->sinRoll = sinRoll;
            p->clearBlack = clearBlack ? 1.0f : 0.0f;
            p->pad0 = 0.0f;
            p->uScale = vScale;
            p->vScale = vScale;
            p->fovAspect = fovAspect;
            p->pad1 = 0.0f;
            m_d3d11Context->Unmap(m_cbMirrorParams, 0);
        }

        m_d3d11Context->OMSetRenderTargets(1, &bbRTV, nullptr);
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(bbDesc.Width);
        vp.Height = static_cast<float>(bbDesc.Height);
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);

        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(m_psMirror, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

        ID3D11ShaderResourceView* srv = clearBlack ? nullptr : m_mirrorSRV;
        m_d3d11Context->PSSetShaderResources(0, 1, &srv);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbMirrorParams);

        m_d3d11Context->Draw(3, 0);
    }

    bbRTV->Release();
}

bool OpenXRManager::BlitUIQuadToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* uiSRV,
                                          uint32_t texW, uint32_t texH,
                                          float cursorU, float cursorV, bool cursorVisible,
                                          bool isOpaqueMode, bool isLaser,
                                          float uMin, float vMin, float uSize, float vSize,
                                          bool slateBacking, bool deskGrabBar, bool isDragging,
                                          float fadeBlack, float uiOpacity) {
    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(m_xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
        return false;
    }

    XrSwapchainImageWaitInfo waitImageInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    waitImageInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(m_xrWaitSwapchainImage(sc.handle, &waitImageInfo))) {
        XrSwapchainImageReleaseInfo relInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        m_xrReleaseSwapchainImage(sc.handle, &relInfo);
        return false;
    }

    {
        D3D11StateBackup guard(m_d3d11Context);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbUiParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<UIBlitParams*>(mapped.pData);
            p->uMin = uMin;
            p->vMin = vMin;
            p->uSize = uSize;
            p->vSize = vSize;
            p->cursorU = cursorU;
            p->cursorV = cursorV;
            p->cursorVisible = cursorVisible ? 1.0f : 0.0f;
            p->isOpaqueMode = isOpaqueMode ? 1.0f : 0.0f;
            p->texW = static_cast<float>(texW > 0 ? texW : sc.width);
            p->texH = static_cast<float>(texH > 0 ? texH : sc.height);
            p->hasUiTex = (uiSRV != nullptr) ? 1.0f : 0.0f;
            p->isLaserPointer = isLaser ? 1.0f : 0.0f;
            p->slateBacking = slateBacking ? 1.0f : 0.0f;
            p->deskGrabBar = deskGrabBar ? 1.0f : 0.0f;
            p->isDragging = isDragging ? 1.0f : 0.0f;
            p->fadeBlack = std::clamp(fadeBlack, 0.0f, 1.0f);
            p->uiOpacity = std::clamp(uiOpacity, 0.05f, 1.0f);
            p->pad0 = 0.0f;
            p->pad1 = 0.0f;
            p->pad2 = 0.0f;
            m_d3d11Context->Unmap(m_cbUiParams, 0);
        }

        ID3D11RenderTargetView* rtv = sc.rtvs[imageIndex];
        m_d3d11Context->OMSetRenderTargets(1, &rtv, nullptr);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(sc.width);
        vp.Height = static_cast<float>(sc.height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);

        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);

        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(m_psUiBlit, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);

        ID3D11ShaderResourceView* srvs[1] = { uiSRV };
        m_d3d11Context->PSSetShaderResources(0, 1, srvs);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbUiParams);

        m_d3d11Context->Draw(3, 0);
    }

    XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    m_xrReleaseSwapchainImage(sc.handle, &releaseInfo);
    return true;
}

bool OpenXRManager::EnsureGpuPerfQueries() {
    if (m_gpuQueriesFailed || !m_d3d11Device) return false;
    if (m_gpuDisjointQ[0] && m_gpuStartQ[0] && m_gpuEndQ[0]) return true;

    ReleaseGpuPerfQueries();
    D3D11_QUERY_DESC qdDisjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    D3D11_QUERY_DESC qdStamp{ D3D11_QUERY_TIMESTAMP, 0 };
    for (int i = 0; i < kGpuQueryRing; ++i) {
        if (FAILED(m_d3d11Device->CreateQuery(&qdDisjoint, &m_gpuDisjointQ[i])) ||
            FAILED(m_d3d11Device->CreateQuery(&qdStamp, &m_gpuStartQ[i])) ||
            FAILED(m_d3d11Device->CreateQuery(&qdStamp, &m_gpuEndQ[i]))) {
            LOG("WARNING: D3D11 GPU timestamp queries unavailable; disabling GPU ms telemetry");
            ReleaseGpuPerfQueries();
            m_gpuQueriesFailed = true;
            return false;
        }
        m_gpuQueryIssued[i] = false;
    }
    m_gpuQueryWriteIdx = 0;
    m_gpuActiveSlot = -1;
    return true;
}

void OpenXRManager::ReleaseGpuPerfQueries() {
    if (m_gpuActiveSlot >= 0 && m_d3d11Context && m_gpuActiveSlot < kGpuQueryRing) {
        int s = m_gpuActiveSlot;
        if (m_gpuEndQ[s]) m_d3d11Context->End(m_gpuEndQ[s]);
        if (m_gpuDisjointQ[s]) m_d3d11Context->End(m_gpuDisjointQ[s]);
    }
    m_gpuActiveSlot = -1;
    m_gpuQueryWriteIdx = 0;
    for (int i = 0; i < kGpuQueryRing; ++i) {
        m_gpuQueryIssued[i] = false;
        if (m_gpuEndQ[i])      { m_gpuEndQ[i]->Release();      m_gpuEndQ[i] = nullptr; }
        if (m_gpuStartQ[i])    { m_gpuStartQ[i]->Release();    m_gpuStartQ[i] = nullptr; }
        if (m_gpuDisjointQ[i]) { m_gpuDisjointQ[i]->Release(); m_gpuDisjointQ[i] = nullptr; }
    }
}

void OpenXRManager::BeginGpuFrameTiming() {
    if (!m_d3d11Context || m_gpuQueriesFailed || m_gpuActiveSlot >= 0) return;
    if (!EnsureGpuPerfQueries()) return;

    const int slot = m_gpuQueryWriteIdx;
    if (m_gpuQueryIssued[slot]) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        HRESULT hr = m_d3d11Context->GetData(
            m_gpuDisjointQ[slot], &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE) {
            return;
        }
        m_gpuQueryIssued[slot] = false;
    }

    m_d3d11Context->Begin(m_gpuDisjointQ[slot]);
    m_d3d11Context->End(m_gpuStartQ[slot]);
    m_gpuActiveSlot = slot;
}

void OpenXRManager::EndAndPollGpuFrameTiming() {
    if (!m_d3d11Context) return;
    if (m_gpuActiveSlot >= 0 && m_gpuActiveSlot < kGpuQueryRing) {
        const int s = m_gpuActiveSlot;
        if (m_gpuEndQ[s]) m_d3d11Context->End(m_gpuEndQ[s]);
        if (m_gpuDisjointQ[s]) m_d3d11Context->End(m_gpuDisjointQ[s]);
        m_gpuActiveSlot = -1;
        m_gpuQueryIssued[s] = true;
        m_gpuQueryWriteIdx = (s + 1) % kGpuQueryRing;
    }

    for (int k = 0; k < kGpuQueryRing; ++k) {
        const int idx = (m_gpuQueryWriteIdx + k) % kGpuQueryRing;
        if (!m_gpuQueryIssued[idx] || !m_gpuDisjointQ[idx] || !m_gpuStartQ[idx] || !m_gpuEndQ[idx]) {
            continue;
        }
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
        HRESULT hrD = m_d3d11Context->GetData(
            m_gpuDisjointQ[idx], &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hrD == S_FALSE) {
            continue;
        }
        if (hrD != S_OK || disjoint.Disjoint || disjoint.Frequency == 0) {
            m_gpuQueryIssued[idx] = false;
            continue;
        }

        uint64_t t0 = 0, t1 = 0;
        HRESULT hr0 = m_d3d11Context->GetData(m_gpuStartQ[idx], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT hr1 = m_d3d11Context->GetData(m_gpuEndQ[idx], &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr0 == S_FALSE || hr1 == S_FALSE) {
            continue;
        }
        m_gpuQueryIssued[idx] = false;
        if (hr0 == S_OK && hr1 == S_OK && t1 >= t0) {
            const double rawMs = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(disjoint.Frequency);
            if (rawMs >= 0.05 && rawMs <= 200.0) {
                const float gpuF = static_cast<float>(rawMs);
                if (!m_gpuMsValid) {
                    m_smoothedGpuMs = gpuF;
                    m_gpuMsValid = true;
                } else {
                    m_smoothedGpuMs += (gpuF - m_smoothedGpuMs) * 0.12f;
                }
            }
        }
    }
}

void OpenXRManager::UpdatePerfTimingsOnSubmit() {
    LARGE_INTEGER qpcNow{}, qpcFreq{};
    QueryPerformanceCounter(&qpcNow);
    QueryPerformanceFrequency(&qpcFreq);
    if (qpcFreq.QuadPart <= 0) return;

    if (m_perfLastFrameQpc.QuadPart != 0) {
        const double dtMs = static_cast<double>(qpcNow.QuadPart - m_perfLastFrameQpc.QuadPart) * 1000.0 /
                            static_cast<double>(qpcFreq.QuadPart);
        const float clampedMs = std::clamp(static_cast<float>(dtMs), 1.0f, 250.0f);
        if (m_smoothedFrameMs <= 0.01f) {
            m_smoothedFrameMs = clampedMs;
        } else {
            m_smoothedFrameMs += (clampedMs - m_smoothedFrameMs) * 0.10f;
        }
        m_smoothedFps = (m_smoothedFrameMs > 0.1f) ? (1000.0f / m_smoothedFrameMs) : 0.0f;
    }
    m_perfLastFrameQpc = qpcNow;

    if (m_perfFrameWorkStartQpc.QuadPart != 0) {
        const int64_t postWaitTicks = (qpcNow.QuadPart > m_perfFrameWorkStartQpc.QuadPart)
            ? (qpcNow.QuadPart - m_perfFrameWorkStartQpc.QuadPart) : 0LL;
        const int64_t totalCpuTicks = m_perfPreWaitCpuTicks + postWaitTicks;
        const double cpuMs = static_cast<double>(totalCpuTicks) * 1000.0 / static_cast<double>(qpcFreq.QuadPart);
        const float clampedCpuMs = std::clamp(static_cast<float>(cpuMs), 0.1f, 200.0f);
        if (m_smoothedCpuMs <= 0.01f) {
            m_smoothedCpuMs = clampedCpuMs;
        } else {
            m_smoothedCpuMs += (clampedCpuMs - m_smoothedCpuMs) * 0.10f;
        }
    }

    const float target = (m_targetFrameMs > 1.0f) ? m_targetFrameMs : 11.11f;
    if (m_smoothedFrameMs > target * 1.15f) {
        if (m_reprojStreak < 10) ++m_reprojStreak;
        if (m_reprojStreak >= 4) m_isReprojecting = true;
    } else {
        if (m_reprojStreak > 0) --m_reprojStreak;
        if (m_reprojStreak == 0) m_isReprojecting = false;
    }
}

VRPerfMetrics OpenXRManager::BuildPerfMetrics(const VRConfig& cfg) const {
    VRPerfMetrics pm{};
    pm.fps = m_smoothedFps;
    pm.frameMs = m_smoothedFrameMs;
    pm.cpuMs = m_smoothedCpuMs;
    pm.gpuMs = m_smoothedGpuMs;
    pm.targetMs = m_targetFrameMs;
    pm.gpuValid = m_gpuMsValid;
    pm.dualEyeActive = (cfg.stereoMethod == VR_STEREO_DUAL_EYE) && GameHooks::IsDualEyeHookReady();
    pm.reprojecting = m_isReprojecting;
    return pm;
}

bool OpenXRManager::BuildPerfMonitorQuadLayer(const VRPerfMetrics& perf, bool ru, XrCompositionLayerQuad& outLayer) {
    if (m_viewSpace == XR_NULL_HANDLE) return false;
    if (!EnsureSwapchain(m_perfSwapchain, VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight, m_swapchainFormat)) {
        return false;
    }
    uint32_t imgIdx = 0;
    XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    if (XR_FAILED(m_xrAcquireSwapchainImage(m_perfSwapchain.handle, &acq, &imgIdx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
    wt.timeout = XR_INFINITE_DURATION;
    bool rendered = false;
    if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_perfSwapchain.handle, &wt))) {
        rendered = VRCockpitOverlay::Get().RenderPerfMonitorToRTV(
            m_perfSwapchain.rtvs[imgIdx], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight,
            IsSrgbFormat(m_swapchainFormat), perf, ru);
    }
    XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    m_xrReleaseSwapchainImage(m_perfSwapchain.handle, &rel);
    if (!rendered) return false;

    constexpr float kDeg2Rad = 0.0174532925f;
    outLayer = { XR_TYPE_COMPOSITION_LAYER_QUAD };
    outLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    outLayer.space = m_viewSpace;
    outLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    outLayer.subImage.swapchain = m_perfSwapchain.handle;
    outLayer.subImage.imageRect.offset = { 0, 0 };
    outLayer.subImage.imageRect.extent = {
        static_cast<int32_t>(VRCockpitOverlay::kWidth),
        static_cast<int32_t>(VRCockpitOverlay::kHeight)
    };
    outLayer.pose.orientation = QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, 12.0f * kDeg2Rad);
    outLayer.pose.position = { 0.0f, 0.27f, -0.94f };
    outLayer.size = { 0.34f, 0.17f };
    return true;
}

void OpenXRManager::UpdateMockHmdViews() {
    float yawRad = 0.0f, pitchRad = 0.0f, posOff[3] = {};
    VRAutotest::GetMockHmdPose(yawRad, pitchRad, posOff);

    const XrQuaternionf qYaw = QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, yawRad);
    const XrQuaternionf qPitch = QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, pitchRad);
    const XrQuaternionf qHead = NormalizeQuatXR(MulQuatXR(qYaw, qPitch));
    const XrVector3f headPos{ posOff[0], posOff[1], posOff[2] };

    constexpr float kHalfIpd = 0.032f;
    const XrVector3f leftOff = RotateVecXR(qHead, { -kHalfIpd, 0.0f, 0.0f });
    const XrVector3f rightOff = RotateVecXR(qHead, { kHalfIpd, 0.0f, 0.0f });

    XrView v[2] = {};
    v[0].type = XR_TYPE_VIEW;
    v[0].pose.orientation = qHead;
    v[0].pose.position = { headPos.x + leftOff.x, headPos.y + leftOff.y, headPos.z + leftOff.z };
    v[0].fov = { -0.82f, 0.76f, 0.76f, -0.80f };

    v[1].type = XR_TYPE_VIEW;
    v[1].pose.orientation = qHead;
    v[1].pose.position = { headPos.x + rightOff.x, headPos.y + rightOff.y, headPos.z + rightOff.z };
    v[1].fov = { -0.76f, 0.82f, 0.76f, -0.80f };

    std::lock_guard<std::mutex> lock(m_poseMutex);
    m_latchedViews[0] = v[0];
    m_latchedViews[1] = v[1];
    m_views[0] = v[0];
    m_views[1] = v[1];
    m_headPos = headPos;
    m_headQuat = qHead;
    m_hasValidPose = true;
    if (!m_hasRecentered) {
        m_recenterPos = { 0.0f, 0.0f, 0.0f };
        m_recenterYaw = 0.0f;
        m_hasRecentered = true;
    }
}

bool OpenXRManager::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (m_initialized.load()) return true;
    if (!device || !context) return false;

    m_d3d11Device = device;
    m_d3d11Context = context;

    if (VRAutotest::IsMockHmdEnabled()) {
        m_mockHmdMode = true;
        uint32_t mw = 1280, mh = 720;
        VRAutotest::GetOverrideSwapChainSize(mw, mh);
        m_viewConfigs[0].recommendedImageRectWidth = mw;
        m_viewConfigs[0].recommendedImageRectHeight = mh;
        m_viewConfigs[1] = m_viewConfigs[0];
        if (!InitBlitResources()) {
            m_mockHmdMode = false;
            ResetOpenXRResources(false);
            return false;
        }
        if (HWND hwnd = m_gameHwnd.load(std::memory_order_acquire)) {
            VRSettingsUI::Get().AttachWindow(hwnd);
        }
        GetStereoMethodAtomic().store(VR_STEREO_DUAL_EYE, std::memory_order_relaxed);
        m_sessionRunning.store(true, std::memory_order_release);
        m_sessionState = XR_SESSION_STATE_FOCUSED;
        m_frameActive = true;
        m_frameActiveAtomic.store(true, std::memory_order_release);
        m_xrShouldRender.store(true, std::memory_order_release);
        m_frameState.shouldRender = XR_TRUE;
        UpdateMockHmdViews();
        m_initialized.store(true, std::memory_order_release);
        LOG("OpenXRManager initialized in MOCK HMD autotest mode (%ux%u, Dual-Eye Stereo)", mw, mh);
        return true;
    }

    if (!LoadOpenXRRuntime()) return false;
    if (!CreateInstance()) {
        ResetOpenXRResources(false);
        return false;
    }
    if (!CreateSession(device)) {
        ResetOpenXRResources(false);
        return false;
    }
    if (!InitBlitResources()) {
        ResetOpenXRResources(false);
        return false;
    }

    VRSettingsUI::Get().Initialize(m_d3d11Device, m_d3d11Context);
    VRCockpitOverlay::Get().Initialize(m_d3d11Device, m_d3d11Context);
    if (HWND hwnd = m_gameHwnd.load(std::memory_order_acquire)) {
        VRSettingsUI::Get().AttachWindow(hwnd);
    }

    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        m_perfStatsActive.store(GetVRConfig().showPerfStats, std::memory_order_relaxed);
    }

    m_initialized.store(true, std::memory_order_release);
    LOG("OpenXRManager initialized successfully!");
    return true;
}

void OpenXRManager::OnResizeBuffers() {
    ReleaseCopyTexture();
    ReleaseDualLeftTexture();
    ReleaseUpscaleTexture();
    ReleaseDepthResources();
    ReleaseOverlayTextures();
    m_borderlessApplied = false;
    m_borderlessRecheckFrames = 120;
}

void OpenXRManager::ResetOpenXRResources(bool unloadRuntime) {
    m_stereoOverrideActive.store(false);
    if (m_frameActive && m_session != XR_NULL_HANDLE && m_xrEndFrame) {
        EndXRFrameEmpty();
    }

    DestroyActions();
    DestroyAllSwapchains();
    ReleaseBlitResources();

    if (m_viewSpace != XR_NULL_HANDLE && m_xrDestroySpace) {
        m_xrDestroySpace(m_viewSpace);
        m_viewSpace = XR_NULL_HANDLE;
    }
    if (m_localSpace != XR_NULL_HANDLE && m_xrDestroySpace) {
        m_xrDestroySpace(m_localSpace);
        m_localSpace = XR_NULL_HANDLE;
    }
    if (m_session != XR_NULL_HANDLE && m_xrDestroySession) {
        m_xrDestroySession(m_session);
        m_session = XR_NULL_HANDLE;
    }
    if (m_instance != XR_NULL_HANDLE && m_xrDestroyInstance) {
        m_xrDestroyInstance(m_instance);
        m_instance = XR_NULL_HANDLE;
    }
    m_systemId = XR_NULL_SYSTEM_ID;
    m_extCompositionLayerDepth = false;
    m_depthSwapchainFormat = DXGI_FORMAT_UNKNOWN;
    m_depthRuntimeOk = true;
    m_loggedFirstDepthSubmit = false;
    m_extCompositionLayerCylinder = false;
    m_cylinderRuntimeOk = true;
    m_loggedFirstCylinder = false;

    if (unloadRuntime) {
        if (m_runtimeModule) {
            FreeLibrary(m_runtimeModule);
            m_runtimeModule = nullptr;
        }
        m_pfnGetInstanceProcAddr = nullptr;
        m_getSystemFailCount = 0;
    }

    m_initialized.store(false, std::memory_order_release);
    m_sessionRunning.store(false, std::memory_order_release);
    m_mockHmdMode = false;
    m_sessionState = XR_SESSION_STATE_UNKNOWN;
    m_frameActive = false;
    m_frameActiveAtomic.store(false, std::memory_order_release);
    m_xrShouldRender.store(false, std::memory_order_release);
    m_dualLeftWorldRendered.store(false, std::memory_order_release);
    m_dualLeftCaptured.store(false, std::memory_order_release);
    m_loggedFirstDualEye = false;
    m_lastLoggedStereoMethod = -1;
    m_aerCaptured[0] = m_aerCaptured[1] = false;
    m_aerStaleCount = 0;
    m_aerHadUI = false;
    m_worldRenderedThisFrame.store(false, std::memory_order_relaxed);
    m_uiCapturedThisFrame.store(false, std::memory_order_relaxed);
    m_loggedFirstUICapture.store(false, std::memory_order_relaxed);
    m_noWorldFrameCount = 0;
    m_endFrameFailCount = 0;
    m_lastLoggedVrMode = -1;
    m_smHapticsSeqInited = false;
    m_lastLoggedSmUiSuppress = -1;
    m_pulseFreq[0] = m_pulseFreq[1] = 0.0f;
    m_cue2Freq[0] = m_cue2Freq[1] = 0.0f;
    m_quadAnchorInitialized = false;
    m_quadAnchorPose = { {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -2.2f} };
    m_hasLastCursorPt = false;
    m_blockedFullscreen.store(false, std::memory_order_relaxed);
    m_borderlessApplied = false;
    m_borderlessRecheckFrames = 120;
    m_loggedFullscreenExitAttempt = false;
    m_loggedFirstLaserHit = false;
    m_loggedFocusWarning = false;
    m_loggedWindowClientRect = false;
    m_modePollCounter = 0;
    m_prevInRaceForProfile = false;
    m_prevInSmForProfile = false;
    m_smUiQuadAnchored = false;
    m_smUiQuadPose = {};
    m_prevHapticActive[0] = m_prevHapticActive[1] = false;
    m_pulseEndMs[0] = m_pulseEndMs[1] = 0;
    m_pulseAmp[0] = m_pulseAmp[1] = 0.0f;
    m_editorShowUiQuad = true;
    m_editorWasActive = false;
    m_prevEditorKind = EDITOR_NONE;
    m_editorTriggerLatch[0] = m_editorTriggerLatch[1] = false;
    m_laserTriggerLatch[0] = m_laserTriggerLatch[1] = false;
    m_editorBtnLatchA = m_editorBtnLatchB = m_editorBtnLatchX = m_editorBtnLatchY = false;
    m_editorBtnLatchMenu = m_editorBtnLatchL3 = m_editorBtnLatchR3 = false;
    m_prevEditorForceFullUi = false;
    m_editorClickBlockUntilMs = 0;
    m_editorDeskCustomPose = false;
    m_editorDeskDragging = false;
    m_activeEditorPanel = {};
    m_settingsQuadValid = false;
    m_prevSettingsOpen = false;
    m_menuComboDownMs = 0;
    m_menuComboLatched = false;
    m_prevRawBtnA = false;
    m_btnAConsumedByMenu = false;
    m_tapBtnAPulseUntilMs = 0;
    m_prevRawBtnMenu = false;
    m_btnMenuConsumedByMenu = false;
    m_tapBtnMenuPulseUntilMs = 0;
    DestroyPassthroughResources();
    m_settingsTriggerLatch[0] = m_settingsTriggerLatch[1] = false;
    m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
    m_peekHudHeld = false;
    m_prevPhotoBtnA = false;
    m_lastVrDriveMs.store(0, std::memory_order_relaxed);
    m_lastNonVrDriveMs.store(0, std::memory_order_relaxed);
    m_lastJoyPollMs = 0;
    m_joyHasBaseline[0] = m_joyHasBaseline[1] = m_joyHasBaseline[2] = false;
    m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
    m_airWheelPrevNear[0] = m_airWheelPrevNear[1] = false;
    m_airWheelAngleRad = 0.0f;
    m_airWheelPrevGrabCount = 0;
    m_lastWheelUpdateMs = 0;
    m_wheelVisual = {};
    m_lastLoggedRaceUiSuppress = -1;
    m_repositionMode.store(0, std::memory_order_relaxed);
    m_reposDragging = false;
    m_perfLastFrameQpc.QuadPart = 0;
    m_perfAfterSubmitQpc.QuadPart = 0;
    m_perfFrameWorkStartQpc.QuadPart = 0;
    m_perfPreWaitCpuTicks = 0;
    m_smoothedFps = 0.0f;
    m_smoothedFrameMs = 0.0f;
    m_smoothedCpuMs = 0.0f;
    m_smoothedGpuMs = 0.0f;
    m_gpuMsValid = false;
    m_targetFrameMs = 11.11f;
    m_reprojStreak = 0;
    m_isReprojecting = false;
    m_gpuQueriesFailed = false;
    m_vignetteAmount = 0.0f;
    m_fadeAmount = 0.0f;
    m_fadeHoldUntilMs = 0;
    m_fadeLastQpc.QuadPart = 0;
    m_prevFadeMode = -1;
    m_prevFadeInRace = false;
    m_prevFadeHudValid = false;
    m_prevFadeRespawns = 0;
    m_prevFadeRaceState = -1;
    m_prevFadeCamValid = false;
    {
        std::lock_guard<std::mutex> lock(m_smMutex);
        m_smInput = {};
        m_smPendingTurnDeltaYaw = 0.0f;
        m_smRecenterRequested = false;
        m_smSnapTurnLatch = false;
        m_smLastTurnQpc = 0;
        m_smLastFireHapticMs = 0;
    }
    ReleaseAllEditorInputs();

    {
        std::lock_guard<std::mutex> lock(m_vibMutex);
        m_gameVibLeft = 0.0f;
        m_gameVibRight = 0.0f;
        m_lastGameVibMs = 0;
    }

    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_hasValidPose = false;
        m_hasRecentered = false;
        m_targetEye = 0;
        m_appliedEye = 0xFFFFFFFFu;
        m_menuFrustumValid = false;
        m_loggedMenuFrustum = false;
        m_lastLoggedMenuSpanX = 0.0f;
        m_lastLoggedMenuSpanY = 0.0f;
        m_lastLoggedMenuMidX = 0.0f;
        m_lastLoggedMenuMidY = 0.0f;
    }
}

void OpenXRManager::Shutdown() {
    VRSettingsUI::Get().Shutdown();
    VRCockpitOverlay::Get().Shutdown();
    ResetOpenXRResources(true);
    LOG("OpenXRManager shut down.");
}

bool OpenXRManager::GetEyeRenderData(uint32_t& outEyeIdx, XrPosef& outPose, XrFovf& outFov,
                                     XrVector3f& outHeadPos, XrVector3f& outRecenterPos, float& outRecenterYaw) {
    std::lock_guard<std::mutex> lock(m_poseMutex);
    if (!m_hasValidPose) return false;
    outEyeIdx = (m_targetEye <= 1) ? m_targetEye : 0;
    outPose = m_latchedViews[outEyeIdx].pose;
    outFov = m_latchedViews[outEyeIdx].fov;
    outHeadPos = m_headPos;
    outRecenterPos = m_recenterPos;
    outRecenterYaw = m_recenterYaw;
    return true;
}

void OpenXRManager::NotifyEyeRendered(uint32_t eyeIdx) {
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_appliedEye = eyeIdx;
    }
    if (eyeIdx == 0u) {
        m_dualLeftWorldRendered.store(true, std::memory_order_release);
    }
}

bool OpenXRManager::ShouldUseDualEyeThisFrame() const {
    return m_initialized.load(std::memory_order_relaxed) &&
           m_sessionRunning.load(std::memory_order_relaxed) &&
           m_stereoOverrideActive.load(std::memory_order_relaxed) &&
           m_frameActiveAtomic.load(std::memory_order_acquire) &&
           m_xrShouldRender.load(std::memory_order_acquire) &&
           (GetStereoMethodAtomic().load(std::memory_order_relaxed) == VR_STEREO_DUAL_EYE) &&
           GameHooks::IsDualEyeHookReady();
}

uint32_t OpenXRManager::GetCurrentTargetEye() const {
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(m_poseMutex));
    return (m_targetEye <= 1) ? m_targetEye : 0;
}

void OpenXRManager::BeginNonDualEyeTMVSFrame() {
    if (!TMVSBridge::IsEnabled()) return;
    TMVSBridge::BeginVrFrame();
    TMVSBridge::BeginEyePass(static_cast<int>(GetCurrentTargetEye()), false);
}

void OpenXRManager::FinishTMVSEyePass(int eyeIdx) {
    if (!TMVSBridge::IsEnabled() || !m_d3d11Context) return;
    IDXGISwapChain* sc = m_gameSwapChain.load(std::memory_order_acquire);
    if (!sc) return;
    ID3D11Texture2D* bbTex = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bbTex))) || !bbTex) {
        return;
    }
    TMVSBridge::FinishEyePass(eyeIdx, m_d3d11Context, bbTex);
    bbTex->Release();
}

void OpenXRManager::BeginDualEyeFrame() {
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_targetEye = 0;
        m_appliedEye = 0xFFFFFFFFu;
    }
    m_dualLeftWorldRendered.store(false, std::memory_order_release);
    m_dualLeftCaptured.store(false, std::memory_order_release);
    m_dualLeftDepthValid.store(false, std::memory_order_release);
    if (TMVSBridge::IsEnabled()) {
        TMVSBridge::BeginVrFrame();
        TMVSBridge::BeginEyePass(0, true);
    }
}

bool OpenXRManager::WasDualEyeLeftWorldRendered() const {
    return m_dualLeftWorldRendered.load(std::memory_order_acquire);
}

bool OpenXRManager::IsDualEyeLeftCaptured() const {
    return m_dualLeftCaptured.load(std::memory_order_acquire);
}

bool OpenXRManager::CaptureDualEyeLeftFromBackBuffer() {
    if (!m_d3d11Device || !m_d3d11Context) return false;
    IDXGISwapChain* sc = m_gameSwapChain.load(std::memory_order_acquire);
    if (!sc) return false;

    ID3D11Texture2D* bbTex = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bbTex))) || !bbTex) {
        return false;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    bbTex->GetDesc(&bbDesc);
    if (bbDesc.Width == 0 || bbDesc.Height == 0 || !EnsureDualLeftTexture(bbDesc)) {
        bbTex->Release();
        return false;
    }

    bool directWritten = false;
    if (TMVSBridge::IsEnabled() && m_dualLeftRTV) {
        directWritten = TMVSBridge::FinishEyePass(0, m_d3d11Context, bbTex, m_dualLeftRTV);
    }
    if (!directWritten) {
        if (bbDesc.SampleDesc.Count > 1u) {
            m_d3d11Context->ResolveSubresource(m_dualLeftTex, 0, bbTex, 0, bbDesc.Format);
        } else {
            m_d3d11Context->CopyResource(m_dualLeftTex, bbTex);
        }
    }
    bbTex->Release();

    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_dualLeftView = m_latchedViews[0];
    }

    bool wantDepth = false;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        wantDepth = GetVRConfig().enableXrDepthSubmit;
    }
    if (wantDepth && IsDepthLayerSupported() &&
        EnsureDualLeftDepthTexture(bbDesc.Width, bbDesc.Height)) {
        float nZ = 0.03f, fZ = 50000.0f;
        if (ResolveSceneDepthToRTV(m_dualLeftDepthRTV, bbDesc.Width, bbDesc.Height, nZ, fZ)) {
            m_dualLeftDepthNearZ = nZ;
            m_dualLeftDepthFarZ = fZ;
            m_dualLeftDepthValid.store(true, std::memory_order_release);
        } else {
            m_dualLeftDepthValid.store(false, std::memory_order_release);
        }
    } else {
        m_dualLeftDepthValid.store(false, std::memory_order_release);
    }

    m_dualLeftCaptured.store(true, std::memory_order_release);
    return true;
}

bool OpenXRManager::FinishDualEyeLeftPass() {
    if (!m_dualLeftWorldRendered.load(std::memory_order_acquire)) {
        return false;
    }
    if (!m_dualLeftCaptured.load(std::memory_order_acquire)) {
        CaptureDualEyeLeftFromBackBuffer();
    }
    if (!m_dualLeftCaptured.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_targetEye = 1;
        m_appliedEye = 0xFFFFFFFFu;
    }
    if (TMVSBridge::IsEnabled()) {
        TMVSBridge::BeginEyePass(1, true);
    }
    return true;
}

bool OpenXRManager::ShouldRenderRearMirrorThisFrame() {
    if (!m_initialized.load(std::memory_order_acquire) ||
        !m_stereoOverrideActive.load(std::memory_order_acquire) ||
        !m_frameActiveAtomic.load(std::memory_order_acquire) ||
        !m_xrShouldRender.load(std::memory_order_acquire)) {
        return false;
    }
    if (GameHooks::IsInstalled() && GameHooks::IsTabletopDioramaActive()) {
        return false;
    }
    bool enabled = false;
    bool cockpitOnly = false;
    int preset = 0;
    int div = 2;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        enabled = cfg.enableRearviewMirror;
        cockpitOnly = cfg.cockpitOnlyWheelAndHud;
        preset = cfg.presetIndex;
        div = std::clamp(cfg.rearMirrorRefreshDiv, 1, 3);
    }
    const bool reposMirror = (m_repositionMode.load(std::memory_order_relaxed) == REPOS_MODE_MIRROR);
    if (!enabled && !reposMirror) return false;
    if (cockpitOnly && !IsCockpitCameraPreset(preset) && !reposMirror) return false;

    const uint32_t c = m_rearMirrorFrameCounter.fetch_add(1, std::memory_order_relaxed);
    return ((c % static_cast<uint32_t>(div)) == 0u) ||
           !m_rearMirrorHasFrame.load(std::memory_order_acquire);
}

bool OpenXRManager::CaptureRearMirrorFromBackBuffer() {
    if (!m_d3d11Device || !m_d3d11Context) return false;
    IDXGISwapChain* sc = m_gameSwapChain.load(std::memory_order_acquire);
    if (!sc) return false;

    ID3D11Texture2D* bbTex = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bbTex))) || !bbTex) {
        return false;
    }

    D3D11_TEXTURE2D_DESC bbDesc{};
    bbTex->GetDesc(&bbDesc);
    if (bbDesc.Width == 0 || bbDesc.Height == 0 ||
        !EnsureCopyTexture(bbDesc) || !EnsureRearMirrorTexture()) {
        bbTex->Release();
        return false;
    }

    if (bbDesc.SampleDesc.Count > 1u) {
        m_d3d11Context->ResolveSubresource(m_copyTex, 0, bbTex, 0, bbDesc.Format);
    } else {
        m_d3d11Context->CopyResource(m_copyTex, bbTex);
    }
    bbTex->Release();

    BlitSRVToRTV(m_rearMirrorRTV, m_copySRV, kRearMirrorW, kRearMirrorH);
    m_rearMirrorHasFrame.store(true, std::memory_order_release);
    return true;
}

void OpenXRManager::UpdateMenuCameraFrustum(float tanLeft, float tanRight, float tanBottom, float tanTop) {
    if (!std::isfinite(tanLeft) || !std::isfinite(tanRight) ||
        !std::isfinite(tanBottom) || !std::isfinite(tanTop)) {
        return;
    }
    const float spanX = tanRight - tanLeft;
    const float spanY = tanTop - tanBottom;
    if (spanX <= 0.1f || spanY <= 0.1f) return;
    const float aspect = spanX / spanY;
    if (aspect < 0.75f || aspect > 2.4f) return;

    const float midX = 0.5f * (tanLeft + tanRight);
    const float midY = 0.5f * (tanBottom + tanTop);

    std::lock_guard<std::mutex> lock(m_poseMutex);
    m_menuTanLeft = tanLeft;
    m_menuTanRight = tanRight;
    m_menuTanBottom = tanBottom;
    m_menuTanTop = tanTop;
    m_menuFrustumValid = true;

    if (!m_loggedMenuFrustum ||
        std::fabs(spanX - m_lastLoggedMenuSpanX) > 0.08f ||
        std::fabs(spanY - m_lastLoggedMenuSpanY) > 0.08f ||
        std::fabs(midX - m_lastLoggedMenuMidX) > 0.05f ||
        std::fabs(midY - m_lastLoggedMenuMidY) > 0.05f) {
        m_loggedMenuFrustum = true;
        m_lastLoggedMenuSpanX = spanX;
        m_lastLoggedMenuSpanY = spanY;
        m_lastLoggedMenuMidX = midX;
        m_lastLoggedMenuMidY = midY;
        const float vFovDeg = (std::atan(tanTop) - std::atan(tanBottom)) * 57.2957795f;
        LOG("Captured ManiaPlanet Menu frustum: tanL=%.3f tanR=%.3f tanB=%.3f tanT=%.3f (vFOV=%.1f deg, aspect=%.3f)",
            tanLeft, tanRight, tanBottom, tanTop, vFovDeg, aspect);
    }
}

void OpenXRManager::ComputeMenuQuadGeometry(float fallbackW, float fallbackH,
                                            XrPosef& outPose, float& outW, float& outH) {
    bool valid = false;
    bool hasRecentered = false;
    XrVector3f hPos{};
    float rYaw = 0.0f;
    float menuTanL = -0.7f, menuTanR = 0.7f, menuTanB = -0.4f, menuTanT = 0.4f;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        valid = m_menuFrustumValid;
        hasRecentered = m_hasRecentered && m_hasValidPose;
        hPos = m_headPos;
        rYaw = m_recenterYaw;
        menuTanL = m_menuTanLeft;
        menuTanR = m_menuTanRight;
        menuTanB = m_menuTanBottom;
        menuTanT = m_menuTanTop;
    }

    if (!valid || !hasRecentered) {
        outPose = m_quadAnchorPose;
        outW = fallbackW;
        outH = fallbackH;
        return;
    }

    float quadDistance = 2.2f;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        quadDistance = GetVRConfig().quadDistance;
    }
    const float D = (std::max)(std::clamp(quadDistance, 0.8f, 6.0f), 3.6f);

    float tanL = menuTanL;
    float tanR = menuTanR;
    float tanB = menuTanB;
    float tanT = menuTanT;
    float spanX = tanR - tanL;
    float spanY = tanT - tanB;
    if (spanY > 3.0f || spanY < 0.40f) {
        const float targetY = std::clamp(spanY, 0.40f, 3.0f);
        const float scale = targetY / spanY;
        const float midX = 0.5f * (tanL + tanR);
        const float midY = 0.5f * (tanB + tanT);
        tanL = midX - 0.5f * spanX * scale;
        tanR = midX + 0.5f * spanX * scale;
        tanB = midY - 0.5f * spanY * scale;
        tanT = midY + 0.5f * spanY * scale;
        spanX = tanR - tanL;
        spanY = tanT - tanB;
    }

    const float fwdX   = -std::sin(rYaw);
    const float fwdZ   = -std::cos(rYaw);
    const float rightX =  std::cos(rYaw);
    const float rightZ = -std::sin(rYaw);
    // GameBox frustum +X = Left, OpenXR rightX/rightZ = +X Right
    const float offX   = -D * 0.5f * (tanL + tanR);
    const float offY   = D * 0.5f * (tanB + tanT);

    // Anchor UI quad position to current head position hPos along fixed world yaw rYaw,
    // matching layers[0] (whose menu camera center is pinned to origLoc.t) with zero parallax drift.
    outPose.orientation = { 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
    outPose.position = {
        hPos.x + rightX * offX + fwdX * D,
        hPos.y + offY,
        hPos.z + rightZ * offX + fwdZ * D
    };
    outW = D * spanX;
    outH = D * spanY;
}

void OpenXRManager::RecenterQuadUnlocked(const XrVector3f& hp, const XrQuaternionf& q) {
    float dist, heightOff;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        dist = std::clamp(cfg.quadDistance, 0.8f, 6.0f);
        heightOff = std::clamp(cfg.quadHeightOffset, -1.5f, 1.5f);
    }

    float fwdX = -2.0f * (q.x * q.z + q.w * q.y);
    float fwdZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    float len = std::sqrt(fwdX * fwdX + fwdZ * fwdZ);
    if (len < 1e-4f) {
        fwdX = 0.0f;
        fwdZ = -1.0f;
    } else {
        fwdX /= len;
        fwdZ /= len;
    }

    float yaw = std::atan2(-fwdX, -fwdZ);
    m_quadAnchorPose.orientation.x = 0.0f;
    m_quadAnchorPose.orientation.y = std::sin(yaw * 0.5f);
    m_quadAnchorPose.orientation.z = 0.0f;
    m_quadAnchorPose.orientation.w = std::cos(yaw * 0.5f);

    m_quadAnchorPose.position.x = hp.x + fwdX * dist;
    m_quadAnchorPose.position.y = hp.y + heightOff;
    m_quadAnchorPose.position.z = hp.z + fwdZ * dist;
    m_quadAnchorInitialized = true;
}

void OpenXRManager::RecenterAll() {
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        if (!m_hasValidPose) return;
        m_recenterPos = m_headPos;
        m_recenterYaw = ExtractOpenXRYaw(m_headQuat);
        m_hasRecentered = true;
        RecenterQuadUnlocked(m_headPos, m_headQuat);
    }
    if (VRSettingsUI::Get().IsOpen()) {
        AnchorSettingsQuadToHead();
    }
    m_reposDragging = false;
    m_editorDeskCustomPose = false;
    m_editorDeskDragging = false;
    m_smUiQuadAnchored = false;
    {
        std::lock_guard<std::mutex> lock(m_smMutex);
        m_smRecenterRequested = true;
        m_smPendingTurnDeltaYaw = 0.0f;
    }
    {
        std::lock_guard<std::mutex> lock(m_editorMutex);
        m_pendingEditorCamDelta.resetPan = true;
        m_pendingEditorCamDelta.hasInput = true;
    }
}

void OpenXRManager::AnchorSettingsQuadToHead() {
    XrVector3f hp{};
    XrQuaternionf q{ 0.0f, 0.0f, 0.0f, 1.0f };
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        if (!m_hasValidPose) return;
        hp = m_headPos;
        q = m_headQuat;
    }

    float fwdX = -2.0f * (q.x * q.z + q.w * q.y);
    float fwdZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    float len = std::sqrt(fwdX * fwdX + fwdZ * fwdZ);
    if (len < 1e-4f) {
        fwdX = 0.0f;
        fwdZ = -1.0f;
    } else {
        fwdX /= len;
        fwdZ /= len;
    }

    const float yaw = std::atan2(-fwdX, -fwdZ);
    m_settingsQuadPose.orientation = { 0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw) };
    m_settingsQuadPose.position = { hp.x + fwdX * 1.25f, hp.y - 0.03f, hp.z + fwdZ * 1.25f };
    m_settingsQuadValid = true;
}

void OpenXRManager::UpdateSettingsMenuVRPointer(float trigL, float trigR, float scrollStickY) {
    m_laserHitValid = false;
    if (!m_actionsInitialized || m_sessionState != XR_SESSION_STATE_FOCUSED || !m_settingsQuadValid) {
        for (int h = 0; h < 2; ++h) {
            m_ctrlVisuals[h].isActivePointer = false;
            m_ctrlVisuals[h].laserHit = false;
            m_ctrlVisuals[h].laserDist = 0.0f;
        }
        VRSettingsUI::Get().ClearVRPointer();
        FlushHaptics(false, false);
        return;
    }

    constexpr float kPanelW = 1.22f;
    constexpr float kPanelH = kPanelW * (static_cast<float>(VRSettingsUI::kHeight) / static_cast<float>(VRSettingsUI::kWidth));
    const XrVector3f qCenter = m_settingsQuadPose.position;
    const XrVector3f qRight  = RotateVecXR(m_settingsQuadPose.orientation, { 1.0f, 0.0f, 0.0f });
    const XrVector3f qUp     = RotateVecXR(m_settingsQuadPose.orientation, { 0.0f, 1.0f, 0.0f });
    const XrVector3f qNormal = RotateVecXR(m_settingsQuadPose.orientation, { 0.0f, 0.0f, 1.0f });

    const float trigs[2] = { trigL, trigR };
    bool hitValid[2] = { false, false };
    float hitU[2] = { 0.5f, 0.5f };
    float hitV[2] = { 0.5f, 0.5f };
    float hitDist[2] = { 0.0f, 0.0f };
    const ULONGLONG now = GetTickCount64();

    for (int h = 0; h < 2; ++h) {
        if (trigs[h] < 0.35f) {
            m_settingsTriggerLatch[h] = false;
        }
        if (!m_ctrlVisuals[h].aimValid) {
            m_handHadHit[h] = false;
            continue;
        }
        const XrVector3f orig = m_ctrlVisuals[h].aimPose.position;
        const XrVector3f dir  = RotateVecXR(m_ctrlVisuals[h].aimPose.orientation, { 0.0f, 0.0f, -1.0f });
        const float denom = dir.x * qNormal.x + dir.y * qNormal.y + dir.z * qNormal.z;
        if (denom >= -1e-4f) {
            m_handHadHit[h] = false;
            continue;
        }
        const XrVector3f oc{ qCenter.x - orig.x, qCenter.y - orig.y, qCenter.z - orig.z };
        const float t = (oc.x * qNormal.x + oc.y * qNormal.y + oc.z * qNormal.z) / denom;
        if (t <= 0.03f || t >= 15.0f) {
            m_handHadHit[h] = false;
            continue;
        }
        const XrVector3f hit{ orig.x + dir.x * t, orig.y + dir.y * t, orig.z + dir.z * t };
        const XrVector3f rel{ hit.x - qCenter.x, hit.y - qCenter.y, hit.z - qCenter.z };
        const float localX = rel.x * qRight.x + rel.y * qRight.y + rel.z * qRight.z;
        const float localY = rel.x * qUp.x    + rel.y * qUp.y    + rel.z * qUp.z;
        const float u = 0.5f + localX / kPanelW;
        const float v = 0.5f - localY / kPanelH;
        if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
            hitValid[h] = true;
            hitU[h] = u;
            hitV[h] = v;
            hitDist[h] = t;
            if (!m_handHadHit[h] ||
                std::fabs(u - m_handLastU[h]) > 0.004f ||
                std::fabs(v - m_handLastV[h]) > 0.004f ||
                trigs[h] > 0.35f) {
                m_handLastU[h] = u;
                m_handLastV[h] = v;
                m_handLastMoveMs[h] = now;
            }
            m_handHadHit[h] = true;
        } else {
            m_handHadHit[h] = false;
        }
    }

    int cur = m_activePointerHand;
    int other = 1 - cur;
    if (!m_ctrlVisuals[cur].aimValid && m_ctrlVisuals[other].aimValid) {
        m_activePointerHand = other;
    } else if (hitValid[other]) {
        const bool otherPull = !m_settingsTriggerLatch[other] && trigs[other] > 0.45f && trigs[cur] < 0.30f;
        const bool otherMove = !hitValid[cur] && ((now - m_handLastMoveMs[other]) < 250) && ((now - m_handLastMoveMs[cur]) > 350);
        if (otherPull || otherMove) {
            m_activePointerHand = other;
        }
    }

    const int curHand = m_activePointerHand;
    for (int h = 0; h < 2; ++h) {
        m_ctrlVisuals[h].isActivePointer = (h == curHand);
        m_ctrlVisuals[h].laserMode = 0;
        m_ctrlVisuals[h].laserHit = (h == curHand) && hitValid[curHand];
        m_ctrlVisuals[h].laserDist = (h == curHand && hitValid[curHand]) ? hitDist[curHand] : 0.0f;
    }

    const bool trigEff = hitValid[curHand] && !m_settingsTriggerLatch[curHand] && (trigs[curHand] > 0.65f);
    bool hapticClick = false;
    bool hapticHover = false;
    const bool stillOpen = VRSettingsUI::Get().UpdateVRPointer(
        hitValid[curHand], hitU[curHand], hitV[curHand], trigEff, hapticClick, hapticHover, scrollStickY);
    if (!stillOpen) {
        ReleaseAllEditorInputs();
        ReleaseLaserMouseIfHeld();
        m_editorTriggerLatch[0] = true;
        m_editorTriggerLatch[1] = true;
        m_laserTriggerLatch[0] = true;
        m_laserTriggerLatch[1] = true;
        m_editorClickBlockUntilMs = (std::max)(m_editorClickBlockUntilMs, GetTickCount64() + 250);
    }
    if (hapticClick) {
        TriggerHapticPulse(curHand, 0.35f, 18);
    } else if (hapticHover) {
        TriggerHapticPulse(curHand, 0.14f, 10);
    }
    FlushHaptics(false, false);
}

void OpenXRManager::ReleaseLaserMouseIfHeld() {
    if (m_laserMouseDown) {
        SendMouseClickButton(false);
        m_laserMouseDown = false;
    }
}

bool OpenXRManager::IsEditorWorldPickActive() const {
    return m_editorWorldPickActive.load(std::memory_order_acquire);
}

bool OpenXRManager::IsEditorUiHoverActive() const {
    return m_editorUiHoverActive.load(std::memory_order_acquire);
}

bool OpenXRManager::GetEditorWorldPickRay(XrPosef& outAimPose) const {
    std::lock_guard<std::mutex> lock(m_editorMutex);
    if (!m_editorWorldAimValid) return false;
    outAimPose = m_editorWorldAimPose;
    return true;
}

void OpenXRManager::ReportEditorWorldPickHit(bool hasHit, float distXR) {
    std::lock_guard<std::mutex> lock(m_editorMutex);
    if (hasHit && std::isfinite(distXR) && distXR > 0.05f && distXR < 300.0f) {
        m_editorWorldHitValid = true;
        m_editorWorldHitDist = distXR;
    } else {
        m_editorWorldHitValid = false;
        m_editorWorldHitDist = 0.0f;
    }
    m_editorWorldHitMs = GetTickCount64();
}

bool OpenXRManager::ConsumeEditorCameraDelta(EditorCameraDelta& outDelta) {
    std::lock_guard<std::mutex> lock(m_editorMutex);
    if (!m_pendingEditorCamDelta.hasInput) {
        outDelta = {};
        return false;
    }
    outDelta = m_pendingEditorCamDelta;
    m_pendingEditorCamDelta = {};
    return true;
}

bool OpenXRManager::ConsumePainterCommand(PainterCommand& outCmd) {
    std::lock_guard<std::mutex> lock(m_editorMutex);
    if (!m_pendingPainterCmd.hasCommand) {
        outCmd = {};
        return false;
    }
    outCmd = m_pendingPainterCmd;
    m_pendingPainterCmd = {};
    return true;
}

void OpenXRManager::ComputeEditorQuadGeometry(float fallbackW, float fallbackH, XrPosef& outPose, float& outW, float& outH) {
    float edDist = 1.70f;
    float edWidth = 2.20f;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        edDist = std::clamp(cfg.editorUiDistance, 0.8f, 4.5f);
        edWidth = std::clamp(cfg.editorUiWidth, 0.8f, 5.0f);
    }

    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRecentered = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRecentered = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }

    if (!hasRecentered) {
        outPose = m_quadAnchorPose;
        outW = fallbackW;
        outH = fallbackH;
        return;
    }

    const float aspect = (fallbackH > 0.05f) ? std::clamp(fallbackW / fallbackH, 0.5f, 4.0f) : (16.0f / 9.0f);
    outW = edWidth;
    outH = edWidth / aspect;

    const float fwdX = -std::sin(rYaw);
    const float fwdZ = -std::cos(rYaw);
    outPose.orientation = { 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
    outPose.position = {
        rPos.x + fwdX * edDist,
        rPos.y - 0.06f,
        rPos.z + fwdZ * edDist
    };
}

bool OpenXRManager::SampleEditorUIAlphaAt(float u, float v, uint8_t& outAlpha) {
    outAlpha = 0;
    if (!m_d3d11Context || !m_uiCleanTex || m_ovW == 0 || m_ovH == 0) {
        return false;
    }
    const int wIdx = m_uiPickWriteIdx & 1;
    const int rIdx = 1 - wIdx;
    if (!m_uiPickStaging[wIdx]) {
        return false;
    }

    const int boxW = (m_ovW >= 5u) ? 5 : 1;
    const int boxH = (m_ovH >= 5u) ? 5 : 1;
    const int maxW = static_cast<int>(m_ovW);
    const int maxH = static_cast<int>(m_ovH);
    const int cx = std::clamp(static_cast<int>(std::lround(std::clamp(u, 0.0f, 1.0f) * static_cast<float>(maxW - 1))), 0, maxW - 1);
    const int cy = std::clamp(static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * static_cast<float>(maxH - 1))), 0, maxH - 1);
    const int left = (boxW == 5) ? std::clamp(cx - 2, 0, maxW - 5) : cx;
    const int top  = (boxH == 5) ? std::clamp(cy - 2, 0, maxH - 5) : cy;

    D3D11_BOX srcBox{};
    srcBox.left   = static_cast<UINT>(left);
    srcBox.top    = static_cast<UINT>(top);
    srcBox.front  = 0;
    srcBox.right  = static_cast<UINT>(left + boxW);
    srcBox.bottom = static_cast<UINT>(top + boxH);
    srcBox.back   = 1;

    m_d3d11Context->CopySubresourceRegion(m_uiPickStaging[wIdx], 0, 0, 0, 0, m_uiCleanTex, 0, &srcBox);
    m_uiPickValid[wIdx] = true;

    bool mappedCompleted = true;
    if (m_uiPickStaging[rIdx] && m_uiPickValid[rIdx]) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = m_d3d11Context->Map(m_uiPickStaging[rIdx], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (SUCCEEDED(hr)) {
            uint8_t best = 0;
            for (int y = 0; y < boxH; ++y) {
                const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
                for (int x = 0; x < boxW; ++x) {
                    const uint8_t* p = row + x * 4;
                    const uint8_t transAlpha = static_cast<uint8_t>(255u - p[3]);
                    const uint8_t lumMax = (std::max)(p[0], (std::max)(p[1], p[2]));
                    const uint8_t eff = (std::max)(transAlpha, lumMax);
                    if (eff > best) best = eff;
                }
            }
            m_d3d11Context->Unmap(m_uiPickStaging[rIdx], 0);
            m_lastUiProbeAlpha = best;
        } else {
            mappedCompleted = false;
        }
    }

    if (mappedCompleted) {
        m_uiPickWriteIdx = rIdx;
    }

    outAlpha = m_lastUiProbeAlpha;
    return true;
}

void OpenXRManager::UpdateEditorCenterDialogProbe() {
    if (!m_d3d11Context || !m_uiCleanTex || m_ovW < 16 || m_ovH < 16 ||
        !m_uiDialogStaging[0] || !m_uiDialogStaging[1]) {
        m_editorCenterDialogActive = false;
        return;
    }

    static const float kProbeUVs[5][2] = {
        { 0.50f, 0.36f },
        { 0.40f, 0.36f },
        { 0.60f, 0.36f },
        { 0.50f, 0.24f },
        { 0.50f, 0.45f }
    };

    const int wIdx = m_uiDialogWriteIdx & 1;
    const int rIdx = 1 - wIdx;
    const int maxW = static_cast<int>(m_ovW);
    const int maxH = static_cast<int>(m_ovH);

    for (int i = 0; i < 5; ++i) {
        const int px = std::clamp(static_cast<int>(std::lround(kProbeUVs[i][0] * static_cast<float>(maxW - 1))), 0, maxW - 1);
        const int py = std::clamp(static_cast<int>(std::lround(kProbeUVs[i][1] * static_cast<float>(maxH - 1))), 0, maxH - 1);
        D3D11_BOX srcBox{
            static_cast<UINT>(px), static_cast<UINT>(py), 0u,
            static_cast<UINT>(px + 1), static_cast<UINT>(py + 1), 1u
        };
        m_d3d11Context->CopySubresourceRegion(m_uiDialogStaging[wIdx], 0, static_cast<UINT>(i), 0, 0, m_uiCleanTex, 0, &srcBox);
    }
    m_uiDialogValid[wIdx] = true;

    bool mappedCompleted = true;
    const ULONGLONG now = GetTickCount64();
    if (m_uiDialogStaging[rIdx] && m_uiDialogValid[rIdx]) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = m_d3d11Context->Map(m_uiDialogStaging[rIdx], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (SUCCEEDED(hr)) {
            int hits = 0;
            const uint8_t* row = static_cast<const uint8_t*>(mapped.pData);
            for (int i = 0; i < 5; ++i) {
                const uint8_t* p = row + i * 4;
                const uint8_t transAlpha = static_cast<uint8_t>(255u - p[3]);
                const uint8_t lumMax = (std::max)(p[0], (std::max)(p[1], p[2]));
                const uint8_t eff = (std::max)(transAlpha, lumMax);
                if (eff >= 20) ++hits;
            }
            m_d3d11Context->Unmap(m_uiDialogStaging[rIdx], 0);

            if (hits >= 2) {
                m_editorCenterDialogActive = true;
                m_editorCenterDialogLastSeenMs = now;
            } else if (hits == 0 && m_editorCenterDialogActive && (now - m_editorCenterDialogLastSeenMs) > 250) {
                m_editorCenterDialogActive = false;
            }
        } else {
            mappedCompleted = false;
        }
    }

    if (mappedCompleted) {
        m_uiDialogWriteIdx = rIdx;
    }
}

EditorPanelLayout OpenXRManager::ComputeEditorPanelLayout(EditorKind kind, bool hasModalMenus,
                                                          float fallbackW, float fallbackH) {
    EditorPanelLayout layout{};

    int uiMode = EDITOR_UI_WRIST;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        if (kind == EDITOR_MAP)          uiMode = std::clamp(cfg.editorUiMode, 0, 3);
        else if (kind == EDITOR_PAINTER) uiMode = std::clamp(cfg.painterUiMode, 0, 3);
        else                             uiMode = std::clamp(cfg.meshUiMode, 0, 3);
    }

    const bool forceFull = hasModalMenus || m_editorCenterDialogActive;
    int effMode = forceFull ? EDITOR_UI_FULL : uiMode;
    if (effMode == EDITOR_UI_WRIST && !m_ctrlVisuals[0].aimValid && !m_ctrlVisuals[0].valid) {
        effMode = EDITOR_UI_DESK;
    }
    if (effMode == EDITOR_UI_HIDDEN) {
        layout.visible = false;
        return layout;
    }

    layout.visible = true;
    const bool isPainter = (kind == EDITOR_PAINTER);
    const bool cropBottom = (kind == EDITOR_MAP || isPainter) &&
                            (effMode == EDITOR_UI_WRIST || effMode == EDITOR_UI_DESK);
    if (cropBottom) {
        layout.uMin = 0.0f;
        layout.vMin = isPainter ? 0.60f : 0.48f;
        layout.uSize = 1.0f;
        layout.vSize = isPainter ? 0.40f : 0.52f;
    } else {
        layout.uMin = 0.0f;
        layout.vMin = 0.0f;
        layout.uSize = 1.0f;
        layout.vSize = 1.0f;
    }

    const float baseAspect = (fallbackH > 0.05f) ? std::clamp(fallbackW / fallbackH, 0.5f, 4.0f) : (16.0f / 9.0f);
    const float cropAspect = baseAspect * (layout.uSize / layout.vSize);

    if (effMode == EDITOR_UI_WRIST) {
        const XrPosef& leftPose = m_ctrlVisuals[0].aimValid ? m_ctrlVisuals[0].aimPose : m_ctrlVisuals[0].gripPose;
        const XrQuaternionf localQ = NormalizeQuatXR(MulQuatXR(
            QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, 0.26f),
            QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, -0.44f)));
        const XrVector3f off = RotateVecXR(leftPose.orientation, { 0.08f, 0.13f, -0.05f });
        layout.pose.orientation = NormalizeQuatXR(MulQuatXR(leftPose.orientation, localQ));
        layout.pose.position = {
            leftPose.position.x + off.x,
            leftPose.position.y + off.y,
            leftPose.position.z + off.z
        };
        layout.width = cropBottom ? (isPainter ? 0.72f : 0.62f) : 0.58f;
        layout.height = layout.width / cropAspect;
        layout.useSlateBacking = true;
        layout.isWristMode = true;
        return layout;
    }

    if (effMode == EDITOR_UI_DESK) {
        if (m_editorDeskCustomPose) {
            layout.pose = m_editorDeskPose;
        } else {
            XrVector3f rPos{};
            float rYaw = 0.0f;
            bool hasRecentered = false;
            {
                std::lock_guard<std::mutex> lock(m_poseMutex);
                hasRecentered = m_hasRecentered;
                rPos = m_recenterPos;
                rYaw = m_recenterYaw;
            }
            if (hasRecentered) {
                const float fwdX = -std::sin(rYaw);
                const float fwdZ = -std::cos(rYaw);
                const XrQuaternionf yawQ{ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
                const XrQuaternionf tiltQ = QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, -0.5585f);
                layout.pose.orientation = NormalizeQuatXR(MulQuatXR(yawQ, tiltQ));
                layout.pose.position = { rPos.x + fwdX * 1.25f, rPos.y - 0.36f, rPos.z + fwdZ * 1.25f };
            } else {
                layout.pose = m_quadAnchorPose;
            }
            m_editorDeskPose = layout.pose;
        }
        layout.width = cropBottom ? (isPainter ? 1.64f : 1.55f) : 1.45f;
        layout.height = layout.width / cropAspect;
        layout.useSlateBacking = true;
        layout.isDeskMode = true;
        layout.isDragging = m_editorDeskDragging;
        return layout;
    }

    ComputeEditorQuadGeometry(fallbackW, fallbackH, layout.pose, layout.width, layout.height);
    layout.useSlateBacking = false;
    return layout;
}

void OpenXRManager::ReleaseAllEditorInputs() {
    ReleaseLaserMouseIfHeld();
    if (m_editorRmbDown) {
        SendMouseRightButton(false);
        m_editorRmbDown = false;
    }
    if (m_editorDeleteKeyDown) {
        SendKeyVK('X', false);
        m_editorDeleteKeyDown = false;
    }
    if (m_editorShiftKeyDown) {
        SendKeyVK(VK_SHIFT, false);
        m_editorShiftKeyDown = false;
    }

    m_editorWorldPickActive.store(false, std::memory_order_release);
    m_editorUiHoverActive.store(false, std::memory_order_release);
    m_hasPrevWorldAim = false;
    m_editorWorldWakeFrames = 0;
    m_editorDeskDragging = false;
    m_editorCenterDialogActive = false;
    m_prevEditorForceFullUi = false;
    m_prevEditorBtnA = false;
    m_prevEditorBtnB = false;
    m_prevEditorBtnX = false;
    m_prevEditorBtnY = false;
    m_prevEditorBtnMenu = false;
    m_prevEditorBtnL3 = false;
    m_prevEditorBtnR3 = false;
    m_prevEditorWorldDown = false;
    m_prevEditorOffTrigDown = false;
    m_prevEditorGripHeld[0] = m_prevEditorGripHeld[1] = false;
    m_prevEditorPinchActive = false;
    m_prevEditorPinchDist = 0.0f;
    m_editorWheelAccum = 0.0f;
    m_editorLastTickMs = 0;

    std::lock_guard<std::mutex> lock(m_editorMutex);
    m_editorWorldAimValid = false;
    m_editorWorldHitValid = false;
    m_editorWorldHitDist = 0.0f;
    m_pendingEditorCamDelta = {};
    m_pendingPainterCmd = {};
}

void OpenXRManager::UpdateEditorControls(EditorKind kind, bool hasModalMenus, bool quadInteractive,
                                         const XrPosef& quadPose, float quadW, float quadH,
                                         bool gripL, bool gripR, float trigL, float trigR,
                                         float stickLX, float stickLY, float stickRX, float stickRY,
                                         bool btnA, bool btnB, bool btnX, bool btnY,
                                         bool btnMenu, bool btnL3, bool btnR3,
                                         bool deferBtnAToRelease, bool btnAConsumedByMenu,
                                         bool deferBtnMenuToRelease, bool btnMenuConsumedByMenu) {
    const ULONGLONG now = GetTickCount64();
    float dt = 0.011f;
    if (m_editorLastTickMs != 0 && now >= m_editorLastTickMs) {
        dt = std::clamp(static_cast<float>(now - m_editorLastTickMs) / 1000.0f, 0.001f, 0.05f);
    }
    m_editorLastTickMs = now;

    HWND hwnd = m_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) {
        ReleaseAllEditorInputs();
        return;
    }

    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId() && (trigL > 0.65f || trigR > 0.65f)) {
        SetForegroundWindow(hwnd);
        fg = GetForegroundWindow();
        fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
    }
    if (fgPid != GetCurrentProcessId()) {
        ReleaseAllEditorInputs();
        return;
    }

    if (kind == EDITOR_MAP || kind == EDITOR_PAINTER || kind == EDITOR_MESH || kind == EDITOR_ITEM_VEHICLE) {
        UpdateEditorCenterDialogProbe();
    } else {
        m_editorCenterDialogActive = false;
    }

    EditorPanelLayout panel = ComputeEditorPanelLayout(kind, hasModalMenus, quadW, quadH);
    const bool forceFullUi = hasModalMenus || m_editorCenterDialogActive;
    const float trigs[2] = { trigL, trigR };
    const bool grips[2] = { gripL, gripR };
    PainterCommand pCmd{};

    if (m_prevEditorForceFullUi && !forceFullUi) {
        ReleaseLaserMouseIfHeld();
        m_editorTriggerLatch[0] = true;
        m_editorTriggerLatch[1] = true;
        m_editorClickBlockUntilMs = (std::max)(m_editorClickBlockUntilMs, now + 250);
    }
    m_prevEditorForceFullUi = forceFullUi;

    for (int h = 0; h < 2; ++h) {
        if (trigs[h] < 0.25f) {
            m_editorTriggerLatch[h] = false;
        }
    }
    if (!btnA)    m_editorBtnLatchA = false;
    if (!btnB)    m_editorBtnLatchB = false;
    if (!btnX)    m_editorBtnLatchX = false;
    if (!btnY)    m_editorBtnLatchY = false;
    if (!btnMenu) m_editorBtnLatchMenu = false;
    if (!btnL3)   m_editorBtnLatchL3 = false;
    if (!btnR3)   m_editorBtnLatchR3 = false;

    // Update ongoing Desk Console grab-and-drag before raycasting
    if (panel.isDeskMode && m_editorDeskDragging) {
        const int dh = m_editorDeskDragHand;
        if (dh >= 0 && dh <= 1 && grips[dh] && !grips[1 - dh] &&
            (m_ctrlVisuals[dh].aimValid || m_ctrlVisuals[dh].valid)) {
            const XrPosef& hPose = m_ctrlVisuals[dh].aimValid ? m_ctrlVisuals[dh].aimPose : m_ctrlVisuals[dh].gripPose;
            const XrQuaternionf curQ = NormalizeQuatXR(hPose.orientation);
            const XrVector3f off = RotateVecXR(curQ, m_editorDeskDragRelPos);
            m_editorDeskPose.position = {
                hPose.position.x + off.x,
                hPose.position.y + off.y,
                hPose.position.z + off.z
            };
            m_editorDeskPose.orientation = NormalizeQuatXR(MulQuatXR(curQ, m_editorDeskDragRelOri));
            m_editorDeskCustomPose = true;
            panel.pose = m_editorDeskPose;
            panel.isDragging = true;
        } else {
            m_editorDeskDragging = false;
            panel.isDragging = false;
        }
    } else {
        m_editorDeskDragging = false;
    }

    // 1) Ray-panel intersection against the active VR UI panel (Wrist / Desk / Full)
    bool hitQuad[2] = { false, false };
    float hitU[2] = { 0.5f, 0.5f };
    float hitV[2] = { 0.5f, 0.5f };
    float hitDist[2] = { 0.0f, 0.0f };
    const bool uiQuadVisible = panel.visible && quadInteractive && (panel.width > 0.05f) && (panel.height > 0.05f);
    const bool blockWristRayWhileGrabbing = panel.isWristMode && gripL;

    if (uiQuadVisible && !blockWristRayWhileGrabbing) {
        const XrVector3f qCenter = panel.pose.position;
        const XrVector3f qRight  = RotateVecXR(panel.pose.orientation, { 1.0f, 0.0f, 0.0f });
        const XrVector3f qUp     = RotateVecXR(panel.pose.orientation, { 0.0f, 1.0f, 0.0f });
        const XrVector3f qNormal = RotateVecXR(panel.pose.orientation, { 0.0f, 0.0f, 1.0f });

        for (int h = 0; h < 2; ++h) {
            if (panel.isWristMode && h == 0) continue; // Left hand carries the wrist palette
            if (!m_ctrlVisuals[h].aimValid) continue;
            const XrVector3f orig = m_ctrlVisuals[h].aimPose.position;
            const XrVector3f dir  = RotateVecXR(m_ctrlVisuals[h].aimPose.orientation, { 0.0f, 0.0f, -1.0f });
            const float denom = dir.x * qNormal.x + dir.y * qNormal.y + dir.z * qNormal.z;
            if (denom >= -1e-4f) continue;

            const XrVector3f oc{ qCenter.x - orig.x, qCenter.y - orig.y, qCenter.z - orig.z };
            const float t = (oc.x * qNormal.x + oc.y * qNormal.y + oc.z * qNormal.z) / denom;
            if (t <= 0.04f || t >= 25.0f) continue;

            const XrVector3f hit{ orig.x + dir.x * t, orig.y + dir.y * t, orig.z + dir.z * t };
            const XrVector3f rel{ hit.x - qCenter.x, hit.y - qCenter.y, hit.z - qCenter.z };
            const float localX = rel.x * qRight.x + rel.y * qRight.y + rel.z * qRight.z;
            const float localY = rel.x * qUp.x    + rel.y * qUp.y    + rel.z * qUp.z;
            const float lu = 0.5f + localX / panel.width;
            const float lv = 0.5f - localY / panel.height;
            if (lu >= 0.0f && lu <= 1.0f && lv >= 0.0f && lv <= 1.0f) {
                hitQuad[h] = true;
                hitU[h] = panel.uMin + lu * panel.uSize;
                hitV[h] = panel.vMin + lv * panel.vSize;
                hitDist[h] = t;
            }
        }
    }

    for (int h = 0; h < 2; ++h) {
        if (hitQuad[h]) {
            if (!m_handHadHit[h] ||
                std::fabs(hitU[h] - m_handLastU[h]) > 0.004f ||
                std::fabs(hitV[h] - m_handLastV[h]) > 0.004f ||
                trigs[h] > 0.35f) {
                m_handLastU[h] = hitU[h];
                m_handLastV[h] = hitV[h];
                m_handLastMoveMs[h] = now;
            }
            m_handHadHit[h] = true;
        } else {
            m_handHadHit[h] = false;
        }
    }

    // Lock pointer to Right hand while Left hand wears the wrist palette; otherwise switch dynamically on UI hover
    if (panel.isWristMode) {
        if (m_activePointerHand != 1 && m_ctrlVisuals[1].aimValid) {
            m_activePointerHand = 1;
            m_hasPrevLaserUV = false;
        }
    } else {
        const int cur = m_activePointerHand;
        const int other = 1 - cur;
        if (!m_ctrlVisuals[cur].aimValid && m_ctrlVisuals[other].aimValid) {
            m_activePointerHand = other;
            m_hasPrevLaserUV = false;
        } else if (hitQuad[other] && !m_laserMouseDown && !m_prevEditorWorldDown && !m_editorDeskDragging) {
            const bool otherTriggerGrab = (trigs[other] > 0.45f && trigs[cur] < 0.30f);
            const bool otherMovingActiveIdle =
                !hitQuad[cur] &&
                ((now - m_handLastMoveMs[other]) < 250) &&
                ((now - m_handLastMoveMs[cur]) > 350);
            if (otherTriggerGrab || otherMovingActiveIdle) {
                m_activePointerHand = other;
                m_hasPrevLaserUV = false;
            }
        }
    }

    const int curHand = m_activePointerHand;
    const int offHand = 1 - curHand;
    const float tr = trigs[curHand];
    const float trOff = trigs[offHand];
    const bool clickGuardActive = (now < m_editorClickBlockUntilMs);
    const bool curTrigAllowed = !clickGuardActive && !m_editorTriggerLatch[curHand];
    const bool offTrigAllowed = !clickGuardActive && !m_editorTriggerLatch[offHand];

    // Grab-to-move Desk Console when squeezing Grip on fresh edge while pointing at Desk panel
    if (panel.isDeskMode && !m_editorDeskDragging && uiQuadVisible && hitQuad[curHand] &&
        grips[curHand] && !grips[1 - curHand] && !m_prevEditorGripHeld[curHand]) {
        const XrPosef& hPose = m_ctrlVisuals[curHand].aimValid ? m_ctrlVisuals[curHand].aimPose : m_ctrlVisuals[curHand].gripPose;
        const XrQuaternionf invQ = ConjQuatXR(NormalizeQuatXR(hPose.orientation));
        const XrVector3f dPos{
            panel.pose.position.x - hPose.position.x,
            panel.pose.position.y - hPose.position.y,
            panel.pose.position.z - hPose.position.z
        };
        m_editorDeskDragRelPos = RotateVecXR(invQ, dPos);
        m_editorDeskDragRelOri = NormalizeQuatXR(MulQuatXR(invQ, panel.pose.orientation));
        m_editorDeskPose = panel.pose;
        m_editorDeskCustomPose = true;
        m_editorDeskDragging = true;
        m_editorDeskDragHand = curHand;
        panel.isDragging = true;
        TriggerHapticPulse(curHand, 0.28f, 16);
    }

    m_activeEditorPanel = panel;

    auto moveCursorToUV = [&](float u, float v) -> bool {
        RECT rc{};
        if (!GetClientRect(hwnd, &rc)) return false;
        const int cw = rc.right - rc.left;
        const int ch = rc.bottom - rc.top;
        if (cw <= 1 || ch <= 1) return false;
        POINT pt{
            static_cast<LONG>(std::lround(std::clamp(u, 0.0f, 1.0f) * static_cast<float>(cw - 1))),
            static_cast<LONG>(std::lround(std::clamp(v, 0.0f, 1.0f) * static_cast<float>(ch - 1)))
        };
        if (!ClientToScreen(hwnd, &pt)) return false;
        SetCursorPos(pt.x, pt.y);
        return true;
    };

    // 2) Dual-mode laser arbitration: UI panel vs 3D world
    uint8_t uiAlpha = 0;
    bool hittingOpaqueUi = false;
    if (forceFullUi) {
        hittingOpaqueUi = hitQuad[curHand];
    } else if (uiQuadVisible && hitQuad[curHand]) {
        if (panel.useSlateBacking) {
            hittingOpaqueUi = true;
        } else if (SampleEditorUIAlphaAt(hitU[curHand], hitV[curHand], uiAlpha)) {
            hittingOpaqueUi = (uiAlpha >= 20);
        }
    }

    const bool wasWorldMode = m_editorWorldPickActive.load(std::memory_order_relaxed);
    bool wantWorldMode = !forceFullUi && !m_editorDeskDragging && !hittingOpaqueUi;
    if (forceFullUi || m_editorDeskDragging) {
        wantWorldMode = false;
    } else if (m_laserMouseDown) {
        // Trigger-latched drag on UI continues until release
        wantWorldMode = m_prevEditorWorldDown;
    }

    m_editorUiHoverActive.store(!wantWorldMode && !forceFullUi && hittingOpaqueUi, std::memory_order_release);

    if (!wantWorldMode) {
        // UI Mode
        m_editorWorldPickActive.store(false, std::memory_order_release);
        m_prevEditorWorldDown = false;
        m_prevEditorOffTrigDown = false;
        m_hasPrevWorldAim = false;
        m_editorWorldWakeFrames = 0;
        {
            std::lock_guard<std::mutex> lock(m_editorMutex);
            m_editorWorldAimValid = false;
        }
        if (m_editorDeleteKeyDown) {
            SendKeyVK('X', false);
            m_editorDeleteKeyDown = false;
        }
        if (m_editorShiftKeyDown) {
            SendKeyVK(VK_SHIFT, false);
            m_editorShiftKeyDown = false;
        }

        for (int h = 0; h < 2; ++h) {
            m_ctrlVisuals[h].isActivePointer = (h == curHand);
            m_ctrlVisuals[h].laserMode = 0;
            m_ctrlVisuals[h].laserHit = (h == curHand) && hitQuad[curHand];
            m_ctrlVisuals[h].laserDist = (h == curHand && hitQuad[curHand]) ? hitDist[curHand] : 0.0f;
        }

        if (hitQuad[curHand] && !m_editorDeskDragging) {
            m_laserHitValid = true;
            m_laserU = hitU[curHand];
            m_laserV = hitV[curHand];

            const bool clickEdge = curTrigAllowed && (!m_laserMouseDown && tr > 0.65f);
            const bool movedEnough = !m_hasPrevLaserUV ||
                                     std::fabs(m_laserU - m_prevLaserU) > 0.0008f ||
                                     std::fabs(m_laserV - m_prevLaserV) > 0.0008f;
            if (movedEnough || clickEdge) {
                if (moveCursorToUV(m_laserU, m_laserV)) {
                    m_prevLaserU = m_laserU;
                    m_prevLaserV = m_laserV;
                    m_hasPrevLaserUV = true;
                }
            }
            if (clickEdge) {
                SendMouseClickButton(true);
                m_laserMouseDown = true;
                TriggerHapticPulse(curHand, 0.35f, 18);
            } else if (m_laserMouseDown && tr < 0.45f) {
                SendMouseClickButton(false);
                m_laserMouseDown = false;
            }
        } else {
            m_laserHitValid = false;
            m_hasPrevLaserUV = false;
            ReleaseLaserMouseIfHeld();
        }
    } else {
        // 3D World Mode: hide 2D UI laser cursor dot & feed controller pose into Hooked_SetupPickRay / Hooked_PainterProject
        m_laserHitValid = false;
        m_hasPrevLaserUV = false;

        if (m_ctrlVisuals[curHand].aimValid) {
            {
                std::lock_guard<std::mutex> lock(m_editorMutex);
                m_editorWorldAimPose = m_ctrlVisuals[curHand].aimPose;
                m_editorWorldAimValid = true;
            }
            m_editorWorldPickActive.store(true, std::memory_order_release);
        } else {
            {
                std::lock_guard<std::mutex> lock(m_editorMutex);
                m_editorWorldAimValid = false;
            }
            m_editorWorldPickActive.store(false, std::memory_order_release);
        }

        // Off-hand trigger action ('X' Delete in Map Editor, +90deg / Reset Roll in Car Painter, Shift elsewhere)
        if (kind == EDITOR_PAINTER) {
            if (m_editorDeleteKeyDown) {
                SendKeyVK('X', false);
                m_editorDeleteKeyDown = false;
            }
            if (m_editorShiftKeyDown) {
                SendKeyVK(VK_SHIFT, false);
                m_editorShiftKeyDown = false;
            }
            if (offTrigAllowed && trOff > 0.60f && !m_prevEditorOffTrigDown) {
                if (gripL) {
                    pCmd.resetRoll = true;
                    pCmd.hasCommand = true;
                    TriggerHapticPulse(offHand, 0.35f, 20);
                } else {
                    pCmd.rollDelta += 1.5707963268f;
                    pCmd.hasCommand = true;
                    TriggerHapticPulse(offHand, 0.28f, 16);
                }
            }
            if (offTrigAllowed && trOff > 0.60f) m_prevEditorOffTrigDown = true;
            else if (trOff < 0.35f || !offTrigAllowed) m_prevEditorOffTrigDown = false;
        } else {
            m_prevEditorOffTrigDown = false;
            if (offTrigAllowed && trOff > 0.55f) {
                if (kind == EDITOR_MAP) {
                    if (m_editorShiftKeyDown) {
                        SendKeyVK(VK_SHIFT, false);
                        m_editorShiftKeyDown = false;
                    }
                    if (!m_editorDeleteKeyDown) {
                        SendKeyVK('X', true);
                        m_editorDeleteKeyDown = true;
                        TriggerHapticPulse(offHand, 0.30f, 15);
                    }
                } else {
                    if (m_editorDeleteKeyDown) {
                        SendKeyVK('X', false);
                        m_editorDeleteKeyDown = false;
                    }
                    if (!m_editorShiftKeyDown) {
                        SendKeyVK(VK_SHIFT, true);
                        m_editorShiftKeyDown = true;
                        TriggerHapticPulse(offHand, 0.30f, 15);
                    }
                }
            } else if (trOff < 0.35f || !offTrigAllowed) {
                if (m_editorDeleteKeyDown) {
                    SendKeyVK('X', false);
                    m_editorDeleteKeyDown = false;
                }
                if (m_editorShiftKeyDown) {
                    SendKeyVK(VK_SHIFT, false);
                    m_editorShiftKeyDown = false;
                }
            }
        }

        const bool worldClickEdge = curTrigAllowed && (!m_prevEditorWorldDown && tr > 0.65f);
        const bool rmbClickEdge = !clickGuardActive && !m_editorBtnLatchB && (btnB && !m_prevEditorBtnB);
        bool aimMoved = !m_hasPrevWorldAim;
        XrVector3f curAimPos{};
        XrVector3f curAimFwd{};
        if (m_ctrlVisuals[curHand].aimValid) {
            curAimPos = m_ctrlVisuals[curHand].aimPose.position;
            curAimFwd = RotateVecXR(m_ctrlVisuals[curHand].aimPose.orientation, { 0.0f, 0.0f, -1.0f });
            if (m_hasPrevWorldAim) {
                const float dp2 = (curAimPos.x - m_prevWorldAimPos.x) * (curAimPos.x - m_prevWorldAimPos.x) +
                                  (curAimPos.y - m_prevWorldAimPos.y) * (curAimPos.y - m_prevWorldAimPos.y) +
                                  (curAimPos.z - m_prevWorldAimPos.z) * (curAimPos.z - m_prevWorldAimPos.z);
                const float df2 = (curAimFwd.x - m_prevWorldAimDir.x) * (curAimFwd.x - m_prevWorldAimDir.x) +
                                  (curAimFwd.y - m_prevWorldAimDir.y) * (curAimFwd.y - m_prevWorldAimDir.y) +
                                  (curAimFwd.z - m_prevWorldAimDir.z) * (curAimFwd.z - m_prevWorldAimDir.z);
                if (dp2 > (0.0005f * 0.0005f) || df2 > (0.0003f * 0.0003f)) {
                    aimMoved = true;
                }
            }
        }

        if (kind == EDITOR_MAP && (!wasWorldMode || worldClickEdge || rmbClickEdge)) {
            m_editorWorldWakeFrames = 4;
        }

        if (!wasWorldMode || worldClickEdge || rmbClickEdge || aimMoved || m_editorWorldWakeFrames > 0) {
            if (m_editorWorldWakeFrames > 0) {
                --m_editorWorldWakeFrames;
            }
            // Wake ManiaPlanet's cursor-delta check cleanly on VR hand motion using a 1px toggle in open viewport
            RECT rc{};
            if (GetClientRect(hwnd, &rc)) {
                const int cw = rc.right - rc.left;
                const int ch = rc.bottom - rc.top;
                if (cw > 4 && ch > 4) {
                    const int parkY = (kind == EDITOR_MAP) ? ((ch * 35) / 100) : (ch / 2);
                    POINT pt{ cw / 2 + m_worldCursorJitterParity, parkY };
                    m_worldCursorJitterParity ^= 1;
                    if (ClientToScreen(hwnd, &pt)) {
                        SetCursorPos(pt.x, pt.y);
                    }
                }
            }
            if (m_ctrlVisuals[curHand].aimValid) {
                m_prevWorldAimPos = curAimPos;
                m_prevWorldAimDir = curAimFwd;
                m_hasPrevWorldAim = true;
            }
        }

        if (worldClickEdge) {
            SendMouseClickButton(true);
            m_laserMouseDown = true;
            m_prevEditorWorldDown = true;
            TriggerHapticPulse(curHand, 0.40f, 20);
        } else if (m_prevEditorWorldDown && tr < 0.45f) {
            SendMouseClickButton(false);
            m_laserMouseDown = false;
            m_prevEditorWorldDown = false;
        }

        bool worldHit = false;
        float worldHitDist = 0.0f;
        {
            std::lock_guard<std::mutex> lock(m_editorMutex);
            if (m_editorWorldHitValid && (now - m_editorWorldHitMs) < 250 &&
                m_editorWorldHitDist > 0.05f && m_editorWorldHitDist < 250.0f) {
                worldHit = true;
                worldHitDist = m_editorWorldHitDist;
            }
        }

        if (!worldClickEdge && kind == EDITOR_PAINTER && m_prevEditorWorldDown && worldHit &&
            now >= m_pulseEndMs[curHand]) {
            TriggerHapticPulse(curHand, 0.12f, 25);
        }

        uint8_t worldLaserMode = 1;
        if (kind == EDITOR_MAP && m_editorDeleteKeyDown) {
            worldLaserMode = 2;
        } else if (kind == EDITOR_PAINTER) {
            PainterLiveState ps{};
            if (GameHooks::GetPainterLiveState(ps)) {
                if (ps.eyedropperOn) worldLaserMode = 3;
                else if (ps.symmetryOn) worldLaserMode = 4;
            }
        }
        for (int h = 0; h < 2; ++h) {
            m_ctrlVisuals[h].isActivePointer = (h == curHand);
            m_ctrlVisuals[h].laserMode = (h == curHand) ? worldLaserMode : 0;
            m_ctrlVisuals[h].laserHit = (h == curHand) && worldHit;
            m_ctrlVisuals[h].laserDist = (h == curHand && worldHit) ? worldHitDist : 0.0f;
        }
    }

    // 3) 3D Camera Navigation & Painter Live Controls (skipped while a modal dialog or Desk Console drag is active)
    if (!forceFullUi && !m_editorDeskDragging) {
        EditorCameraDelta camDelta{};
        XrVector3f handPos[2] = {};
        bool posOk[2] = {};
        for (int h = 0; h < 2; ++h) {
            if (m_ctrlVisuals[h].valid) {
                handPos[h] = m_ctrlVisuals[h].gripPose.position;
                posOk[h] = true;
            } else if (m_ctrlVisuals[h].aimValid) {
                handPos[h] = m_ctrlVisuals[h].aimPose.position;
                posOk[h] = true;
            }
        }
        const bool gHeld[2] = { gripL && posOk[0], gripR && posOk[1] };

        float rYaw = 0.0f;
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            rYaw = m_recenterYaw;
        }
        const XrQuaternionf unyawQ{ 0.0f, std::sin(-0.5f * rYaw), 0.0f, std::cos(-0.5f * rYaw) };

        const bool rStickConsumedForWheel = (kind != EDITOR_PAINTER) && gHeld[1] && (std::fabs(stickRY) > 0.15f);
        if (rStickConsumedForWheel) {
            m_editorWheelAccum += stickRY * dt * 9.0f;
            const int ticks = static_cast<int>(m_editorWheelAccum);
            if (ticks != 0) {
                m_editorWheelAccum -= static_cast<float>(ticks);
                SendMouseWheelTicks(ticks);
                TriggerHapticPulse(1, 0.20f, 10);
            }
        } else if (!gHeld[1] || kind == EDITOR_PAINTER) {
            m_editorWheelAccum = 0.0f;
        }

        const bool lStickConsumedForZoom = (kind == EDITOR_MAP) && gHeld[1] && (std::fabs(stickLY) > 0.15f);
        if (lStickConsumedForZoom) {
            camDelta.zoomScale *= std::exp(-stickLY * 1.60f * dt);
            camDelta.hasInput = true;
        }

        if (gHeld[0] && gHeld[1]) {
            const float dx = handPos[0].x - handPos[1].x;
            const float dy = handPos[0].y - handPos[1].y;
            const float dz = handPos[0].z - handPos[1].z;
            const float curDist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (m_prevEditorPinchActive && m_prevEditorPinchDist > 0.04f && curDist > 0.04f) {
                const float ratio = std::clamp(m_prevEditorPinchDist / curDist, 0.85f, 1.18f);
                if (std::fabs(ratio - 1.0f) > 1e-4f) {
                    camDelta.zoomScale *= ratio;
                    camDelta.hasInput = true;
                }
            }
            m_prevEditorPinchActive = true;
            m_prevEditorPinchDist = curDist;
            m_prevEditorGripHeld[0] = true;
            m_prevEditorGripHeld[1] = true;
            m_prevEditorGripPos[0] = handPos[0];
            m_prevEditorGripPos[1] = handPos[1];
        } else {
            const bool wasPinch = m_prevEditorPinchActive;
            m_prevEditorPinchActive = false;
            m_prevEditorPinchDist = 0.0f;

            if (gHeld[0] != gHeld[1]) {
                const int gh = gHeld[0] ? 0 : 1;
                const bool rGripAdjustingTool =
                    (gh == 1) &&
                    ((kind == EDITOR_PAINTER && (std::fabs(stickRX) >= 0.10f || std::fabs(stickRY) >= 0.10f)) ||
                     rStickConsumedForWheel);
                if (!wasPinch && m_prevEditorGripHeld[gh] && !rGripAdjustingTool) {
                    const XrVector3f dRaw{
                        handPos[gh].x - m_prevEditorGripPos[gh].x,
                        handPos[gh].y - m_prevEditorGripPos[gh].y,
                        handPos[gh].z - m_prevEditorGripPos[gh].z
                    };
                    const XrVector3f dRel = RotateVecXR(unyawQ, dRaw);
                    if (std::fabs(dRel.x) < 0.35f && std::fabs(dRel.y) < 0.35f && std::fabs(dRel.z) < 0.35f) {
                        if (kind == EDITOR_MAP) {
                            camDelta.panRight -= dRel.x * 1.35f;
                            camDelta.panUp    -= dRel.y * 1.35f;
                            camDelta.panFwd   -= (-dRel.z) * 1.35f;
                        } else if (kind == EDITOR_PAINTER) {
                            camDelta.orbitYaw   -= dRel.x * 3.50f;
                            camDelta.orbitPitch += dRel.y * 2.40f;
                        } else {
                            camDelta.orbitYaw   -= dRel.x * 3.50f;
                            camDelta.orbitPitch += dRel.y * 3.00f;
                        }
                        camDelta.hasInput = true;
                    }
                }
            }
            for (int h = 0; h < 2; ++h) {
                m_prevEditorGripHeld[h] = gHeld[h];
                if (gHeld[h]) m_prevEditorGripPos[h] = handPos[h];
            }
        }

        if (kind == EDITOR_PAINTER) {
            if (gHeld[1]) {
                if (std::fabs(stickRY) > 1e-4f) {
                    pCmd.opacityDelta += stickRY * dt * 0.85f;
                    pCmd.hasCommand = true;
                }
                if (std::fabs(stickRX) > 1e-4f) {
                    pCmd.shininessDelta += stickRX * dt * 0.85f;
                    pCmd.hasCommand = true;
                }
            } else {
                if (std::fabs(stickRY) > 1e-4f) {
                    pCmd.scaleDelta += stickRY * dt * 1.15f;
                    pCmd.hasCommand = true;
                }
                if (std::fabs(stickRX) > 1e-4f) {
                    pCmd.rollDelta -= stickRX * dt * 2.20f;
                    pCmd.hasCommand = true;
                }
            }

            if (gHeld[0]) {
                if (std::fabs(stickLX) > 1e-4f || std::fabs(stickLY) > 1e-4f) {
                    camDelta.panRight += stickLX * 1.10f * dt;
                    camDelta.panUp    += stickLY * 1.10f * dt;
                    camDelta.hasInput = true;
                }
            } else if (std::fabs(stickLX) > 1e-4f || std::fabs(stickLY) > 1e-4f) {
                camDelta.orbitYaw  -= stickLX * 1.55f * dt;
                camDelta.zoomScale *= std::exp(-stickLY * 1.50f * dt);
                camDelta.hasInput = true;
            }
        } else {
            if (std::fabs(stickRX) > 1e-4f) {
                camDelta.orbitYaw -= stickRX * 1.80f * dt;
                camDelta.hasInput = true;
            }
            if (!rStickConsumedForWheel && std::fabs(stickRY) > 1e-4f) {
                camDelta.orbitPitch += stickRY * 1.40f * dt;
                camDelta.hasInput = true;
            }
            if (!lStickConsumedForZoom && (std::fabs(stickLX) > 1e-4f || std::fabs(stickLY) > 1e-4f)) {
                if (kind == EDITOR_MAP) {
                    camDelta.panRight += stickLX * 0.90f * dt;
                    camDelta.panFwd   += stickLY * 0.90f * dt;
                } else if (gHeld[0]) {
                    camDelta.panRight += stickLX * 1.10f * dt;
                    camDelta.panUp    += stickLY * 1.10f * dt;
                } else {
                    camDelta.orbitYaw  -= stickLX * 1.20f * dt;
                    camDelta.zoomScale *= std::exp(-stickLY * 1.50f * dt);
                }
                camDelta.hasInput = true;
            }
        }

        if (camDelta.hasInput) {
            std::lock_guard<std::mutex> lock(m_editorMutex);
            m_pendingEditorCamDelta.panRight   = std::clamp(m_pendingEditorCamDelta.panRight   + camDelta.panRight,   -4.0f, 4.0f);
            m_pendingEditorCamDelta.panFwd     = std::clamp(m_pendingEditorCamDelta.panFwd     + camDelta.panFwd,     -4.0f, 4.0f);
            m_pendingEditorCamDelta.panUp      = std::clamp(m_pendingEditorCamDelta.panUp      + camDelta.panUp,      -4.0f, 4.0f);
            m_pendingEditorCamDelta.orbitYaw   = std::clamp(m_pendingEditorCamDelta.orbitYaw   + camDelta.orbitYaw,   -1.5f, 1.5f);
            m_pendingEditorCamDelta.orbitPitch = std::clamp(m_pendingEditorCamDelta.orbitPitch + camDelta.orbitPitch, -1.2f, 1.2f);
            m_pendingEditorCamDelta.zoomScale  = std::clamp(m_pendingEditorCamDelta.zoomScale  * camDelta.zoomScale,   0.5f, 2.0f);
            m_pendingEditorCamDelta.hasInput = true;
        }
    } else {
        m_prevEditorGripHeld[0] = m_prevEditorGripHeld[1] = false;
        m_prevEditorPinchActive = false;
        m_editorWheelAccum = 0.0f;
    }

    // 4) Editor Controller Buttons
    const bool allowBtnA    = !clickGuardActive && !m_editorBtnLatchA;
    const bool allowBtnB    = !clickGuardActive && !m_editorBtnLatchB;
    const bool allowBtnX    = !clickGuardActive && !m_editorBtnLatchX;
    const bool allowBtnY    = !clickGuardActive && !m_editorBtnLatchY;
    const bool allowBtnMenu = !clickGuardActive && !m_editorBtnLatchMenu;
    const bool allowBtnL3   = !clickGuardActive && !m_editorBtnLatchL3;
    const bool allowBtnR3   = !clickGuardActive && !m_editorBtnLatchR3;

    const bool triggerBtnA = allowBtnA && (deferBtnAToRelease
        ? (!btnA && m_prevEditorBtnA && !btnAConsumedByMenu)
        : (btnA && !m_prevEditorBtnA));
    if (kind == EDITOR_PAINTER) {
        if (!forceFullUi && triggerBtnA) {
            pCmd.toggleSymmetry = true;
            pCmd.hasCommand = true;
            TriggerHapticPulse(1, 0.35f, 20);
        }
        if (!forceFullUi) {
            if (m_editorRmbDown) {
                SendMouseRightButton(false);
                m_editorRmbDown = false;
            }
            if (allowBtnB && btnB && !m_prevEditorBtnB) {
                pCmd.toggleEyedropper = true;
                pCmd.hasCommand = true;
                TriggerHapticPulse(1, 0.30f, 18);
            }
        } else {
            if (allowBtnB && btnB && !m_editorRmbDown) {
                SendMouseRightButton(true);
                m_editorRmbDown = true;
                TriggerHapticPulse(1, 0.25f, 15);
            } else if (!btnB && m_editorRmbDown) {
                SendMouseRightButton(false);
                m_editorRmbDown = false;
            }
        }
        if (allowBtnX && btnX && !m_prevEditorBtnX) {
            pCmd.undo = true;
            pCmd.hasCommand = true;
            TriggerHapticPulse(0, 0.35f, 20);
        }
        if (allowBtnY && btnY && !m_prevEditorBtnY) {
            pCmd.redo = true;
            pCmd.hasCommand = true;
            TriggerHapticPulse(0, 0.35f, 20);
        }
    } else {
        if (triggerBtnA) {
            SendKeyTapVK(VK_SPACE); // Rotate block 90 deg (Map) / Test / Action
            TriggerHapticPulse(1, 0.35f, 20);
        }
        if (allowBtnB && btnB && !m_prevEditorBtnB && !m_editorRmbDown) {
            SendMouseRightButton(true);
            m_editorRmbDown = true;
            TriggerHapticPulse(1, 0.25f, 15);
        } else if (!btnB && m_editorRmbDown) {
            SendMouseRightButton(false);
            m_editorRmbDown = false;
        }
        if (allowBtnX && btnX && !m_prevEditorBtnX) {
            SendCtrlKeyTap('Z'); // Undo
            TriggerHapticPulse(0, 0.35f, 20);
        }
        if (allowBtnY && btnY && !m_prevEditorBtnY) {
            SendCtrlKeyTap('Y'); // Redo
            TriggerHapticPulse(0, 0.35f, 20);
        }
    }
    const bool triggerBtnMenu = allowBtnMenu && (deferBtnMenuToRelease
        ? (!btnMenu && m_prevEditorBtnMenu && !btnMenuConsumedByMenu)
        : (btnMenu && !m_prevEditorBtnMenu));
    if (triggerBtnMenu) {
        SendKeyTapVK(VK_ESCAPE);
        TriggerHapticPulse(0, 0.35f, 20);
    }
    if (allowBtnL3 && btnL3 && !m_prevEditorBtnL3) {
        RecenterAll();
        TriggerHapticPulse(0, 0.45f, 35);
        LOG("Editor VR Controller L3: Recentered VR pose & Editor UI");
    }
    if (allowBtnR3 && btnR3 && !m_prevEditorBtnR3) {
        int newMode = EDITOR_UI_WRIST;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            VRConfig& cfg = GetVRConfig();
            if (kind == EDITOR_MAP) {
                cfg.editorUiMode = (cfg.editorUiMode + 1) % 4;
                newMode = cfg.editorUiMode;
            } else if (kind == EDITOR_PAINTER) {
                cfg.painterUiMode = (cfg.painterUiMode + 1) % 4;
                newMode = cfg.painterUiMode;
            } else {
                cfg.meshUiMode = (cfg.meshUiMode + 1) % 4;
                newMode = cfg.meshUiMode;
            }
            SaveVRConfigUnlocked(cfg);
        }
        TriggerHapticPulse(1, 0.45f, 35);
        if (kind == EDITOR_PAINTER) {
            static const char* kPainterModeNames[4] = {
                "Left-Hand Painter Palette",
                "Tilted Studio Console",
                "Full Transparent Overlay",
                "Hidden Showroom View"
            };
            LOG("Car Painter VR Controller R3: UI mode -> %s", kPainterModeNames[std::clamp(newMode, 0, 3)]);
        } else {
            static const char* kModeNames[4] = {
                "Left-Hand Wrist Palette",
                "Tilted Desk Console",
                "Full Overlay Quad",
                "Hidden UI"
            };
            LOG("Editor VR Controller R3: UI mode -> %s", kModeNames[std::clamp(newMode, 0, 3)]);
        }
    }

    if (pCmd.hasCommand) {
        std::lock_guard<std::mutex> lock(m_editorMutex);
        m_pendingPainterCmd.scaleDelta       += pCmd.scaleDelta;
        m_pendingPainterCmd.rollDelta        += pCmd.rollDelta;
        m_pendingPainterCmd.opacityDelta     += pCmd.opacityDelta;
        m_pendingPainterCmd.shininessDelta   += pCmd.shininessDelta;
        m_pendingPainterCmd.toggleSymmetry   |= pCmd.toggleSymmetry;
        m_pendingPainterCmd.toggleEyedropper |= pCmd.toggleEyedropper;
        m_pendingPainterCmd.undo             |= pCmd.undo;
        m_pendingPainterCmd.redo             |= pCmd.redo;
        m_pendingPainterCmd.resetRoll        |= pCmd.resetRoll;
        m_pendingPainterCmd.hasCommand = true;
    }

    m_prevEditorBtnA    = allowBtnA && btnA;
    m_prevEditorBtnB    = allowBtnB && btnB;
    m_prevEditorBtnX    = allowBtnX && btnX;
    m_prevEditorBtnY    = allowBtnY && btnY;
    m_prevEditorBtnMenu = allowBtnMenu && btnMenu;
    m_prevEditorBtnL3   = allowBtnL3 && btnL3;
    m_prevEditorBtnR3   = allowBtnR3 && btnR3;
}

void OpenXRManager::TriggerHapticPulse(int hand, float amplitude, int durationMs, float freqHz) {
    if (hand < 0 || hand > 1) return;
    ULONGLONG now = GetTickCount64();
    m_pulseAmp[hand] = std::clamp(amplitude, 0.0f, 1.0f);
    m_pulseFreq[hand] = (freqHz > 1.0f) ? freqHz : 0.0f;
    m_pulseEndMs[hand] = now + static_cast<ULONGLONG>((std::max)(durationMs, 10));
}

void OpenXRManager::TriggerDelayedHapticCue(int hand, ULONGLONG delayMs, float amplitude, int durationMs, float freqHz) {
    if (hand < 0 || hand > 1) return;
    const ULONGLONG now = GetTickCount64();
    m_cue2StartMs[hand] = now + delayMs;
    m_cue2EndMs[hand]   = m_cue2StartMs[hand] + static_cast<ULONGLONG>((std::max)(durationMs, 10));
    m_cue2Amp[hand]     = std::clamp(amplitude, 0.0f, 1.0f);
    m_cue2Freq[hand]    = (freqHz > 1.0f) ? freqHz : 0.0f;
}

bool OpenXRManager::IsVrDrivingActive(ULONGLONG now) const {
    const uint64_t lastVr = m_lastVrDriveMs.load(std::memory_order_relaxed);
    const uint64_t lastNonVr = m_lastNonVrDriveMs.load(std::memory_order_relaxed);
    if (lastVr == 0 || lastVr < lastNonVr) return false;
    return (now >= lastVr) && ((now - lastVr) < 12000ULL);
}

void OpenXRManager::PollNonVrDriveInputs(bool inRace, bool settingsOpen) {
    if (!inRace || settingsOpen) return;

    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId()) {
        static const int kDriveKeys[] = {
            VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, 'W', 'A', 'S', 'D', VK_SPACE
        };
        for (int vk : kDriveKeys) {
            if ((GetAsyncKeyState(vk) & 0x8000) != 0) {
                NotifyNonVrDriveInput();
                return;
            }
        }
    }

    const ULONGLONG now = GetTickCount64();
    if (now - m_lastJoyPollMs < 65) return;
    m_lastJoyPollMs = now;

    for (UINT j = 0; j < 3; ++j) {
        JOYINFOEX ji{};
        ji.dwSize = sizeof(ji);
        ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(j, &ji) == JOYERR_NOERROR) {
            if (ji.dwButtons != 0) {
                NotifyNonVrDriveInput();
                m_joyPrevAxes[j][0] = ji.dwXpos;
                m_joyPrevAxes[j][1] = ji.dwYpos;
                m_joyPrevAxes[j][2] = ji.dwZpos;
                m_joyPrevAxes[j][3] = ji.dwRpos;
                m_joyHasBaseline[j] = true;
            } else if (!m_joyHasBaseline[j]) {
                m_joyPrevAxes[j][0] = ji.dwXpos;
                m_joyPrevAxes[j][1] = ji.dwYpos;
                m_joyPrevAxes[j][2] = ji.dwZpos;
                m_joyPrevAxes[j][3] = ji.dwRpos;
                m_joyHasBaseline[j] = true;
            } else {
                auto absDiff = [](DWORD a, DWORD b) -> DWORD { return (a > b) ? (a - b) : (b - a); };
                if (absDiff(ji.dwXpos, m_joyPrevAxes[j][0]) > 4500u ||
                    absDiff(ji.dwYpos, m_joyPrevAxes[j][1]) > 4500u ||
                    absDiff(ji.dwZpos, m_joyPrevAxes[j][2]) > 4500u ||
                    absDiff(ji.dwRpos, m_joyPrevAxes[j][3]) > 4500u) {
                    NotifyNonVrDriveInput();
                    m_joyPrevAxes[j][0] = ji.dwXpos;
                    m_joyPrevAxes[j][1] = ji.dwYpos;
                    m_joyPrevAxes[j][2] = ji.dwZpos;
                    m_joyPrevAxes[j][3] = ji.dwRpos;
                }
            }
        } else {
            m_joyHasBaseline[j] = false;
        }
    }
}

static XrPosef ComputeLocalAnchoredPanelPose(const HudPanelPose& p, bool hasRec,
                                             const XrVector3f& rPos, float rYaw) {
    constexpr float kDeg2Rad = 0.0174532925f;
    const XrVector3f effPos = hasRec ? rPos : XrVector3f{ 0.0f, 0.0f, 0.0f };
    const float effYaw = hasRec ? rYaw : 0.0f;
    const XrQuaternionf rYawQ{ 0.0f, std::sin(0.5f * effYaw), 0.0f, std::cos(0.5f * effYaw) };
    const XrVector3f rotated = RotateVecXR(rYawQ, { p.offX, p.offY, p.offZ });
    const XrQuaternionf localQ = NormalizeQuatXR(MulQuatXR(
        QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, p.yawDeg * kDeg2Rad),
        QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, p.pitchDeg * kDeg2Rad)));
    XrPosef out{};
    out.position = { effPos.x + rotated.x, effPos.y + rotated.y, effPos.z + rotated.z };
    out.orientation = NormalizeQuatXR(MulQuatXR(rYawQ, localQ));
    return out;
}

XrPosef OpenXRManager::ComputeHudPanelPose(const VRConfig& cfg, int panelIdx) const {
    const int idx = std::clamp(panelIdx, 0, HUD_PANEL_COUNT - 1);
    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRec = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRec = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }
    return ComputeLocalAnchoredPanelPose(cfg.hudPanels[idx], hasRec, rPos, rYaw);
}

XrPosef OpenXRManager::ComputeMirrorPose(const VRConfig& cfg) const {
    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRec = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRec = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }
    return ComputeLocalAnchoredPanelPose(cfg.mirrorPose, hasRec, rPos, rYaw);
}

XrPosef OpenXRManager::ComputeChatPose(const VRConfig& cfg) const {
    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRec = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRec = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }
    return ComputeLocalAnchoredPanelPose(cfg.chatPose, hasRec, rPos, rYaw);
}

XrPosef OpenXRManager::ComputePassthroughPose(const VRConfig& cfg) const {
    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRec = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRec = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }
    return ComputeLocalAnchoredPanelPose(cfg.mrPassthroughPose, hasRec, rPos, rYaw);
}

void OpenXRManager::GetPassthroughCapabilities(bool& outFb, bool& outAlphaBlend, bool& outRuntimeOk) const {
    outFb = m_supportsFbPassthrough;
    outAlphaBlend = m_supportsAlphaBlend;
    outRuntimeOk = m_passthroughRuntimeOk;
}

bool OpenXRManager::EnsurePassthroughState(bool wantActive) {
    if (!wantActive) {
        if (m_fbPassthroughActive && m_fbPassthroughLayer != XR_NULL_HANDLE && m_xrPassthroughLayerPauseFB) {
            m_xrPassthroughLayerPauseFB(m_fbPassthroughLayer);
        }
        if (m_fbPassthroughActive && m_fbPassthrough != XR_NULL_HANDLE && m_xrPassthroughPauseFB) {
            m_xrPassthroughPauseFB(m_fbPassthrough);
        }
        m_fbPassthroughActive = false;
        return false;
    }
    if (!m_supportsFbPassthrough || !m_passthroughRuntimeOk || m_session == XR_NULL_HANDLE ||
        !m_xrCreatePassthroughFB || !m_xrCreatePassthroughLayerFB ||
        !m_xrPassthroughStartFB || !m_xrPassthroughLayerResumeFB) {
        return false;
    }
    if (m_fbPassthrough == XR_NULL_HANDLE) {
        XrPassthroughCreateInfoFB ptci{ XR_TYPE_PASSTHROUGH_CREATE_INFO_FB };
        ptci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
        XrResult r = m_xrCreatePassthroughFB(m_session, &ptci, &m_fbPassthrough);
        if (XR_FAILED(r)) {
            LOG("WARNING: xrCreatePassthroughFB failed (res=%d); disabling FB passthrough", r);
            m_passthroughRuntimeOk = false;
            return false;
        }
    }
    if (m_fbPassthroughLayer == XR_NULL_HANDLE) {
        XrPassthroughLayerCreateInfoFB lci{ XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB };
        lci.passthrough = m_fbPassthrough;
        lci.flags = XR_PASSTHROUGH_IS_RUNNING_AT_CREATION_BIT_FB;
        lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
        XrResult r = m_xrCreatePassthroughLayerFB(m_session, &lci, &m_fbPassthroughLayer);
        if (XR_FAILED(r)) {
            LOG("WARNING: xrCreatePassthroughLayerFB failed (res=%d); disabling FB passthrough", r);
            m_passthroughRuntimeOk = false;
            return false;
        }
    }
    if (!m_fbPassthroughActive) {
        if (XR_FAILED(m_xrPassthroughStartFB(m_fbPassthrough)) ||
            XR_FAILED(m_xrPassthroughLayerResumeFB(m_fbPassthroughLayer))) {
            m_passthroughRuntimeOk = false;
            return false;
        }
        m_fbPassthroughActive = true;
        LOG("MR Passthrough active (XR_FB_passthrough)");
    }
    return true;
}

void OpenXRManager::DestroyPassthroughResources() {
    if (m_fbPassthroughLayer != XR_NULL_HANDLE && m_xrDestroyPassthroughLayerFB) {
        m_xrDestroyPassthroughLayerFB(m_fbPassthroughLayer);
    }
    m_fbPassthroughLayer = XR_NULL_HANDLE;
    if (m_fbPassthrough != XR_NULL_HANDLE && m_xrDestroyPassthroughFB) {
        m_xrDestroyPassthroughFB(m_fbPassthrough);
    }
    m_fbPassthrough = XR_NULL_HANDLE;
    m_fbPassthroughActive = false;
}

void OpenXRManager::RequestCleanPhotoCapture() {
    m_photoCapturePending.store(true, std::memory_order_release);
}

bool OpenXRManager::GetLastPhotoToast(wchar_t* outBuf, size_t cap) const {
    if (!outBuf || cap == 0) return false;
    std::lock_guard<std::mutex> lock(m_photoToastMutex);
    if (m_lastPhotoToast[0] == L'\0') return false;
    if (m_lastPhotoToastMs == 0 || (GetTickCount64() - m_lastPhotoToastMs) > 6000ULL) return false;
    wcsncpy_s(outBuf, cap, m_lastPhotoToast, _TRUNCATE);
    return true;
}

void OpenXRManager::SendReplayPauseToggle() {
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_SPACE;
    inputs[0].ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_SPACE, MAPVK_VK_TO_VSC));
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

bool OpenXRManager::CaptureCleanPhotoPng(ID3D11ShaderResourceView* srcSrv, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    (void)fmt;
    if (!srcSrv || !m_d3d11Device || !m_d3d11Context || !m_vs || !m_ps || !m_cbParams || w == 0 || h == 0) {
        return false;
    }
    wchar_t picsDir[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_MYPICTURES, nullptr, 0, picsDir))) {
        return false;
    }
    wchar_t outDir[MAX_PATH] = {};
    swprintf_s(outDir, L"%s\\Trackmania2_VR_Photos", picsDir);
    CreateDirectoryW(outDir, nullptr);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fileName[64] = {};
    swprintf_s(fileName, L"TM2VR_%04u%02u%02u_%02u%02u%02u.png",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    wchar_t fullPathW[MAX_PATH] = {};
    swprintf_s(fullPathW, L"%s\\%s", outDir, fileName);
    char fullPathA[MAX_PATH * 2] = {};
    WideCharToMultiByte(CP_ACP, 0, fullPathW, -1, fullPathA, sizeof(fullPathA), nullptr, nullptr);

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = w;
    rtDesc.Height = h;
    rtDesc.MipLevels = 1;
    rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ID3D11Texture2D* rtTex = nullptr;
    ID3D11RenderTargetView* rtView = nullptr;
    ID3D11Texture2D* stgTex = nullptr;
    if (FAILED(m_d3d11Device->CreateTexture2D(&rtDesc, nullptr, &rtTex)) ||
        FAILED(m_d3d11Device->CreateRenderTargetView(rtTex, nullptr, &rtView))) {
        if (rtView) rtView->Release();
        if (rtTex) rtTex->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC stgDesc = rtDesc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(m_d3d11Device->CreateTexture2D(&stgDesc, nullptr, &stgTex))) {
        rtView->Release();
        rtTex->Release();
        return false;
    }

    {
        D3D11StateBackup guard(m_d3d11Context);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(m_d3d11Context->Map(m_cbParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* p = static_cast<BlitParams*>(mapped.pData);
            p->uMin = 0.0f; p->vMin = 0.0f; p->uSize = 1.0f; p->vSize = 1.0f;
            p->vigStrength = 0.0f; p->vigInner = 1.0f; p->vigOuter = 2.0f; p->fadeBlack = 0.0f;
            p->invSrcW = 1.0f / static_cast<float>(w); p->invSrcH = 1.0f / static_cast<float>(h);
            p->casStrength = 0.0f; p->pad1 = 0.0f;
            p->srcW = static_cast<float>(w); p->srcH = static_cast<float>(h);
            p->dstW = static_cast<float>(w); p->dstH = static_cast<float>(h);
            m_d3d11Context->Unmap(m_cbParams, 0);
        }
        if (m_cbPassthroughParams) {
            D3D11_MAPPED_SUBRESOURCE ptMap{};
            if (SUCCEEDED(m_d3d11Context->Map(m_cbPassthroughParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &ptMap))) {
                memset(ptMap.pData, 0, sizeof(PassthroughMaskParams));
                m_d3d11Context->Unmap(m_cbPassthroughParams, 0);
            }
            m_d3d11Context->PSSetConstantBuffers(1, 1, &m_cbPassthroughParams);
        }
        m_d3d11Context->OMSetRenderTargets(1, &rtView, nullptr);
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(w);
        vp.Height = static_cast<float>(h);
        vp.MaxDepth = 1.0f;
        m_d3d11Context->RSSetViewports(1, &vp);
        m_d3d11Context->RSSetState(m_rsState);
        const float bf[4] = { 0, 0, 0, 0 };
        D3D11Hook::CallOriginalOMSetBlendState(m_d3d11Context, m_blendState, bf, 0xFFFFFFFFu);
        m_d3d11Context->OMSetDepthStencilState(m_dsState, 0);
        m_d3d11Context->IASetInputLayout(nullptr);
        m_d3d11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_d3d11Context->VSSetShader(m_vs, nullptr, 0);
        m_d3d11Context->PSSetShader(m_ps, nullptr, 0);
        m_d3d11Context->GSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->HSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->DSSetShader(nullptr, nullptr, 0);
        m_d3d11Context->PSSetShaderResources(0, 1, &srcSrv);
        m_d3d11Context->PSSetSamplers(0, 1, &m_sampler);
        m_d3d11Context->PSSetConstantBuffers(0, 1, &m_cbParams);
        m_d3d11Context->Draw(3, 0);
    }

    m_d3d11Context->CopyResource(stgTex, rtTex);
    bool saved = false;
    D3D11_MAPPED_SUBRESOURCE readMap{};
    if (SUCCEEDED(m_d3d11Context->Map(stgTex, 0, D3D11_MAP_READ, 0, &readMap))) {
        std::vector<unsigned char> rgb(static_cast<size_t>(w) * h * 3u);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* srcRow = static_cast<const uint8_t*>(readMap.pData) + static_cast<size_t>(y) * readMap.RowPitch;
            unsigned char* dstRow = rgb.data() + static_cast<size_t>(y) * w * 3u;
            for (uint32_t x = 0; x < w; ++x) {
                dstRow[x * 3u + 0u] = srcRow[x * 4u + 0u];
                dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
                dstRow[x * 3u + 2u] = srcRow[x * 4u + 2u];
            }
        }
        m_d3d11Context->Unmap(stgTex, 0);
        saved = TMVSBridge::WriteRgbPng(fullPathW, rgb.data(), static_cast<int>(w), static_cast<int>(h));
    }
    stgTex->Release();
    rtView->Release();
    rtTex->Release();

    if (saved) {
        std::lock_guard<std::mutex> lock(m_photoToastMutex);
        swprintf_s(m_lastPhotoToast, L"%s", fileName);
        m_lastPhotoToastMs = GetTickCount64();
        LOG("VR Photo Mode saved clean PNG: %s (%ux%u)", fullPathA, w, h);
    } else {
        LOG("WARNING: VR Photo Mode failed to write PNG: %s", fullPathA);
    }
    return saved;
}

bool OpenXRManager::GetSmHudAnchorFrame(int anchorMode, XrPosef& outFrame, bool& outIsViewSpace) const {
    outIsViewSpace = false;
    outFrame = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
    if (anchorMode == SM_HUD_ANCHOR_LEFT_WRIST || anchorMode == SM_HUD_ANCHOR_RIGHT_HAND) {
        const int hand = (anchorMode == SM_HUD_ANCHOR_LEFT_WRIST) ? 0 : 1;
        if (m_ctrlVisuals[hand].aimValid || m_ctrlVisuals[hand].valid) {
            outFrame = m_ctrlVisuals[hand].aimValid ? m_ctrlVisuals[hand].aimPose : m_ctrlVisuals[hand].gripPose;
            outFrame.orientation = NormalizeQuatXR(outFrame.orientation);
            return true;
        }
        return false;
    }
    std::lock_guard<std::mutex> lock(m_poseMutex);
    if (m_hasValidPose) {
        outFrame.orientation = NormalizeQuatXR(m_headQuat);
        outFrame.position = m_headPos;
        return true;
    }
    return false;
}

XrPosef OpenXRManager::ComputeSmHudPanelPose(const VRConfig& cfg, int panelIdx, bool forceLocalSpace, bool& outUseViewSpace) const {
    constexpr float kDeg2Rad = 0.0174532925f;
    const int idx = std::clamp(panelIdx, 0, SM_HUD_PANEL_COUNT - 1);
    const int anchor = std::clamp(cfg.smHudPanelAnchor[idx], 0, SM_HUD_ANCHOR_COUNT - 1);
    const HudPanelPose hp = ClampSmHudPanelPose(cfg.smHudPanels[idx], anchor);
    const XrQuaternionf localQ = NormalizeQuatXR(MulQuatXR(
        QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, hp.yawDeg * kDeg2Rad),
        QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, hp.pitchDeg * kDeg2Rad)));

    if (anchor == SM_HUD_ANCHOR_LEFT_WRIST || anchor == SM_HUD_ANCHOR_RIGHT_HAND) {
        XrPosef handFrame{};
        bool dummy = false;
        if (GetSmHudAnchorFrame(anchor, handFrame, dummy)) {
            outUseViewSpace = false;
            const XrVector3f off = RotateVecXR(handFrame.orientation, { hp.offX, hp.offY, hp.offZ });
            XrPosef out{};
            out.position = { handFrame.position.x + off.x, handFrame.position.y + off.y, handFrame.position.z + off.z };
            out.orientation = NormalizeQuatXR(MulQuatXR(handFrame.orientation, localQ));
            return out;
        }
        // Fallback when controller is not tracked (e.g. keyboard+mouse player)
        const HudPanelPose fb = GetDefaultSmHudPanelPose(idx, SM_HUD_ANCHOR_HEAD);
        const XrQuaternionf fbQ = NormalizeQuatXR(MulQuatXR(
            QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, fb.yawDeg * kDeg2Rad),
            QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, fb.pitchDeg * kDeg2Rad)));
        if (!forceLocalSpace && m_viewSpace != XR_NULL_HANDLE) {
            outUseViewSpace = true;
            return { fbQ, { fb.offX, fb.offY, fb.offZ } };
        }
        XrPosef headFrame{};
        GetSmHudAnchorFrame(SM_HUD_ANCHOR_HEAD, headFrame, dummy);
        outUseViewSpace = false;
        const XrVector3f off = RotateVecXR(headFrame.orientation, { fb.offX, fb.offY, fb.offZ });
        return { NormalizeQuatXR(MulQuatXR(headFrame.orientation, fbQ)),
                 { headFrame.position.x + off.x, headFrame.position.y + off.y, headFrame.position.z + off.z } };
    }

    if (!forceLocalSpace && m_viewSpace != XR_NULL_HANDLE) {
        outUseViewSpace = true;
        return { localQ, { hp.offX, hp.offY, hp.offZ } };
    }

    XrPosef headFrame{};
    bool dummy = false;
    GetSmHudAnchorFrame(SM_HUD_ANCHOR_HEAD, headFrame, dummy);
    outUseViewSpace = false;
    const XrVector3f off = RotateVecXR(headFrame.orientation, { hp.offX, hp.offY, hp.offZ });
    return { NormalizeQuatXR(MulQuatXR(headFrame.orientation, localQ)),
             { headFrame.position.x + off.x, headFrame.position.y + off.y, headFrame.position.z + off.z } };
}

XrPosef OpenXRManager::ComputeAirWheelPose(const VRConfig& cfg) const {
    constexpr float kDeg2Rad = 0.0174532925f;
    XrVector3f rPos{};
    float rYaw = 0.0f;
    bool hasRec = false;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        hasRec = m_hasRecentered;
        rPos = m_recenterPos;
        rYaw = m_recenterYaw;
    }
    if (!hasRec) {
        rPos = { 0.0f, 0.0f, 0.0f };
        rYaw = 0.0f;
    }
    const XrQuaternionf rYawQ{ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
    const XrVector3f off{ cfg.wheelOffX, cfg.wheelOffY, cfg.wheelOffZ };
    const XrVector3f rotated = RotateVecXR(rYawQ, off);
    const XrQuaternionf localQ = QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, -cfg.wheelPitchDeg * kDeg2Rad);
    XrPosef out{};
    out.position = { rPos.x + rotated.x, rPos.y + rotated.y, rPos.z + rotated.z };
    out.orientation = NormalizeQuatXR(MulQuatXR(rYawQ, localQ));
    return out;
}

void OpenXRManager::UpdateAirSteeringWheel(float dt, bool gripL, bool gripR, float stickLX, float stickDeadzone,
                                           const VRConfig& cfg, const VehicleTelemetry& tel, float& outSteerX) {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kDeg2Rad = 0.0174532925f;
    auto wrapPi = [&](float d) -> float {
        while (d > kPi)  d -= 2.0f * kPi;
        while (d < -kPi) d += 2.0f * kPi;
        return d;
    };

    const XrPosef basePose = ComputeAirWheelPose(cfg);
    const XrVector3f wRight = RotateVecXR(basePose.orientation, { 1.0f, 0.0f, 0.0f });
    const XrVector3f wUp    = RotateVecXR(basePose.orientation, { 0.0f, 1.0f, 0.0f });
    const XrVector3f wNorm  = RotateVecXR(basePose.orientation, { 0.0f, 0.0f, 1.0f });
    const float R = std::clamp(cfg.wheelRadius, 0.10f, 0.28f);

    bool nearRim[2] = { false, false };
    float handClockAngle[2] = { 0.0f, 0.0f };
    float lx[2] = { 0.0f, 0.0f };
    float ly[2] = { 0.0f, 0.0f };
    const bool gripHeld[2] = { gripL, gripR };

    for (int h = 0; h < 2; ++h) {
        if (!m_ctrlVisuals[h].valid && !m_ctrlVisuals[h].aimValid) {
            m_airWheelGrabbed[h] = false;
            m_airWheelPrevNear[h] = false;
            m_airWheelPrevGripBtn[h] = false;
            continue;
        }
        const XrVector3f hPos = m_ctrlVisuals[h].valid ? m_ctrlVisuals[h].gripPose.position : m_ctrlVisuals[h].aimPose.position;
        const XrVector3f d{
            hPos.x - basePose.position.x,
            hPos.y - basePose.position.y,
            hPos.z - basePose.position.z
        };
        lx[h] = d.x * wRight.x + d.y * wRight.y + d.z * wRight.z;
        ly[h] = d.x * wUp.x    + d.y * wUp.y    + d.z * wUp.z;
        const float lz = d.x * wNorm.x  + d.y * wNorm.y  + d.z * wNorm.z;
        const float radial = std::sqrt(lx[h] * lx[h] + ly[h] * ly[h]);
        const float dist3D = std::sqrt(lx[h] * lx[h] + ly[h] * ly[h] + lz * lz);
        nearRim[h] = (std::fabs(radial - R) <= 0.12f) && (std::fabs(lz) <= 0.14f);

        if (radial > 0.02f) {
            handClockAngle[h] = std::atan2(lx[h], ly[h]);
        }

        const bool gripPressEdge = gripHeld[h] && !m_airWheelPrevGripBtn[h];
        m_airWheelPrevGripBtn[h] = gripHeld[h];

        if (cfg.airWheelStickyGrip) {
            if (m_airWheelGrabbed[h]) {
                if (gripPressEdge || dist3D > 0.48f) {
                    m_airWheelGrabbed[h] = false;
                    TriggerHapticPulse(h, 0.18f, 12);
                }
            } else {
                if (gripPressEdge && nearRim[h]) {
                    m_airWheelGrabbed[h] = true;
                    if (radial > 0.02f) {
                        m_airWheelHandRimAngle[h] = std::atan2(ly[h], lx[h]) + m_airWheelAngleRad;
                    }
                    TriggerHapticPulse(h, 0.28f, 15);
                } else if (nearRim[h] && !m_airWheelPrevNear[h]) {
                    TriggerHapticPulse(h, 0.15f, 10);
                }
            }
        } else {
            if (m_airWheelGrabbed[h]) {
                if (!gripHeld[h]) {
                    m_airWheelGrabbed[h] = false;
                }
            } else {
                if (gripHeld[h] && nearRim[h]) {
                    m_airWheelGrabbed[h] = true;
                    if (radial > 0.02f) {
                        m_airWheelHandRimAngle[h] = std::atan2(ly[h], lx[h]) + m_airWheelAngleRad;
                    }
                    TriggerHapticPulse(h, 0.28f, 15);
                } else if (nearRim[h] && !m_airWheelPrevNear[h]) {
                    TriggerHapticPulse(h, 0.15f, 10);
                }
            }
        }
        m_airWheelPrevNear[h] = nearRim[h];
    }

    const int grabCount = (m_airWheelGrabbed[0] ? 1 : 0) + (m_airWheelGrabbed[1] ? 1 : 0);
    const float halfRangeRad = std::clamp(cfg.airWheelRangeDeg * 0.5f, 45.0f, 135.0f) * kDeg2Rad;
    const float prevAngle = m_airWheelAngleRad;

    const float dxPair = lx[1] - lx[0];
    const float dyPair = ly[1] - ly[0];
    const float pairLenSq = dxPair * dxPair + dyPair * dyPair;
    const float curPairAngle = (pairLenSq > 0.0016f) ? std::atan2(-dyPair, dxPair) : m_airWheelPrevPairAngle;

    if (grabCount != m_airWheelPrevGrabCount) {
        m_airWheelPrevPairAngle = curPairAngle;
        m_airWheelPrevHandAngle[0] = handClockAngle[0];
        m_airWheelPrevHandAngle[1] = handClockAngle[1];
        m_airWheelPrevGrabCount = grabCount;
    } else if (grabCount == 2) {
        if (pairLenSq > 0.0016f) {
            const float delta = wrapPi(curPairAngle - m_airWheelPrevPairAngle);
            m_airWheelAngleRad = std::clamp(m_airWheelAngleRad + delta, -halfRangeRad, halfRangeRad);
        }
        m_airWheelPrevPairAngle = curPairAngle;
        m_airWheelPrevHandAngle[0] = handClockAngle[0];
        m_airWheelPrevHandAngle[1] = handClockAngle[1];
    } else if (grabCount == 1) {
        const int h = m_airWheelGrabbed[0] ? 0 : 1;
        const float delta = wrapPi(handClockAngle[h] - m_airWheelPrevHandAngle[h]);
        m_airWheelAngleRad = std::clamp(m_airWheelAngleRad + delta, -halfRangeRad, halfRangeRad);
        m_airWheelPrevHandAngle[h] = handClockAngle[h];
    } else {
        if (tel.valid) {
            const float targetRad = std::clamp(tel.inputSteer, -1.0f, 1.0f) * halfRangeRad;
            const float alpha = 1.0f - std::exp(-16.0f * dt);
            m_airWheelAngleRad += (targetRad - m_airWheelAngleRad) * alpha;
            if (std::fabs(targetRad) < 0.002f && std::fabs(m_airWheelAngleRad) < 0.004f) {
                m_airWheelAngleRad = 0.0f;
            }
        } else {
            m_airWheelAngleRad *= std::exp(-12.0f * dt);
            if (std::fabs(m_airWheelAngleRad) < 0.004f) {
                m_airWheelAngleRad = 0.0f;
            }
        }
    }

    if (grabCount > 0) {
        const bool crossedZero = (prevAngle > 0.003f && m_airWheelAngleRad <= 0.0f) ||
                                 (prevAngle < -0.003f && m_airWheelAngleRad >= 0.0f);
        const bool hitStop = (std::fabs(m_airWheelAngleRad) >= halfRangeRad - 0.002f) &&
                             (std::fabs(prevAngle) < halfRangeRad - 0.002f);
        if (crossedZero) {
            for (int h = 0; h < 2; ++h) {
                if (m_airWheelGrabbed[h]) TriggerHapticPulse(h, 0.25f, 12);
            }
        }
        if (hitStop) {
            for (int h = 0; h < 2; ++h) {
                if (m_airWheelGrabbed[h]) TriggerHapticPulse(h, 0.45f, 18);
            }
        }
    }

    const float norm = std::clamp(m_airWheelAngleRad / (std::max)(halfRangeRad, 0.1f), -1.0f, 1.0f);
    const float linExp = std::clamp(cfg.airWheelLinearity, 0.70f, 1.80f);
    const float shaped = ((norm >= 0.0f) ? 1.0f : -1.0f) * std::pow(std::fabs(norm), linExp);

    if (grabCount > 0) {
        outSteerX = shaped;
    } else {
        outSteerX = ApplyDeadzone(stickLX, stickDeadzone);
    }

    m_wheelVisual.visible = true;
    m_wheelVisual.pose = basePose;
    m_wheelVisual.radius = R;
    m_wheelVisual.steerAngleRad = m_airWheelAngleRad;
    m_wheelVisual.leftGrabbed = m_airWheelGrabbed[0];
    m_wheelVisual.rightGrabbed = m_airWheelGrabbed[1];
    m_wheelVisual.leftNearRim = nearRim[0];
    m_wheelVisual.rightNearRim = nearRim[1];
    m_wheelVisual.repositioning = false;
    m_wheelVisual.rpmRatio = tel.valid ? std::clamp((tel.engineRpm - 900.0f) / 8100.0f, 0.0f, 1.0f) : 0.0f;
    m_wheelVisual.showLedStrip = cfg.airWheelLedStrip;
    m_wheelVisual.isTurbo = tel.valid && tel.isTurbo;
    m_wheelVisual.showHands = cfg.airWheelShowHands;
    m_wheelVisual.handRimAngle[0] = m_airWheelHandRimAngle[0];
    m_wheelVisual.handRimAngle[1] = m_airWheelHandRimAngle[1];
    m_wheelVisual.handPitchDeg = cfg.airWheelHandPitchDeg;
    m_wheelVisual.handYawDeg = cfg.airWheelHandYawDeg;
    m_wheelVisual.handRollDeg = cfg.airWheelHandRollDeg;
}

void OpenXRManager::UpdateRepositionControls(bool inRace, bool inShootMania, bool gripL, bool gripR, float trigL, float trigR,
                                             float stickRY, bool btnX, bool btnB, bool btnMenu) {
    constexpr float kDeg2Rad = 0.0174532925f;
    constexpr float kRad2Deg = 57.2957795f;
    const int mode = m_repositionMode.load(std::memory_order_acquire);
    const bool isSmHud = (mode >= REPOS_MODE_SM_HUD_BASE && mode <= REPOS_MODE_SM_HUD_END);
    const bool isChat  = (mode == REPOS_MODE_CHAT);
    const bool isPt    = (mode == REPOS_MODE_PASSTHROUGH);
    const bool validModeCtx = isPt ? true : (isChat ? (inRace || inShootMania) : (isSmHud ? inShootMania : inRace));
    if (mode < 1 || mode > REPOS_MODE_PASSTHROUGH || !validModeCtx) {
        m_repositionMode.store(0, std::memory_order_release);
        m_reposDragging = false;
        if (m_reposDirty) {
            SaveVRConfig();
            m_reposDirty = false;
            LOG("Flushed Grab-to-Place pose on mode exit");
        }
        return;
    }

    const bool isWheel = (mode == REPOS_MODE_WHEEL);
    const bool isMirror = (mode == REPOS_MODE_MIRROR);
    const int panelIdx = std::clamp(mode - 1, 0, HUD_PANEL_COUNT - 1);
    const int smPanelIdx = std::clamp(mode - REPOS_MODE_SM_HUD_BASE, 0, SM_HUD_PANEL_COUNT - 1);

    const ULONGLONG now = GetTickCount64();
    float dt = 0.011f;
    if (m_lastReposUpdateMs != 0 && now >= m_lastReposUpdateMs) {
        dt = std::clamp(static_cast<float>(now - m_lastReposUpdateMs) / 1000.0f, 0.001f, 0.05f);
    }
    m_lastReposUpdateMs = now;

    if (m_reposExitLatch && trigL < 0.35f && trigR < 0.35f && !btnB && !btnMenu) {
        m_reposExitLatch = false;
    }

    const bool exitRequested = !m_reposExitLatch && !m_reposDragging &&
                               (trigL > 0.70f || trigR > 0.70f ||
                                (btnB && !m_prevReposBtnB) ||
                                (btnMenu && !m_prevReposBtnMenu));
    m_prevReposBtnB = btnB;
    m_prevReposBtnMenu = btnMenu;

    const bool grips[2] = { gripL, gripR };
    auto savePoseToConfig = [&](const XrPosef& pose, float sizeDelta) {
        if (isSmHud) {
            int anchor = SM_HUD_ANCHOR_HEAD;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                anchor = std::clamp(GetVRConfig().smHudPanelAnchor[smPanelIdx], 0, SM_HUD_ANCHOR_COUNT - 1);
            }
            XrPosef parentPose{};
            bool dummyView = false;
            if (!GetSmHudAnchorFrame(anchor, parentPose, dummyView)) {
                parentPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
            }
            const XrQuaternionf invParentQ = ConjQuatXR(NormalizeQuatXR(parentPose.orientation));
            const XrVector3f relPos = RotateVecXR(invParentQ, {
                pose.position.x - parentPose.position.x,
                pose.position.y - parentPose.position.y,
                pose.position.z - parentPose.position.z
            });
            const XrQuaternionf relQ = NormalizeQuatXR(MulQuatXR(invParentQ, NormalizeQuatXR(pose.orientation)));
            const XrVector3f fwd = RotateVecXR(relQ, { 0.0f, 0.0f, -1.0f });
            const float pitchDeg = std::asin(std::clamp(fwd.y, -0.98f, 0.98f)) * kRad2Deg;
            const float yawDeg = std::atan2(-fwd.x, -fwd.z) * kRad2Deg;

            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            VRConfig& cfg = GetVRConfig();
            HudPanelPose& hp = cfg.smHudPanels[smPanelIdx];
            hp.offX = relPos.x;
            hp.offY = relPos.y;
            hp.offZ = relPos.z;
            hp.pitchDeg = pitchDeg;
            hp.yawDeg = yawDeg;
            if (std::fabs(sizeDelta) > 1e-4f) {
                hp.width += sizeDelta;
            }
            hp = ClampSmHudPanelPose(hp, anchor);
            m_reposDirty = true;
            return;
        }

        XrVector3f rPos{};
        float rYaw = 0.0f;
        bool hasRec = false;
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            hasRec = m_hasRecentered;
            rPos = m_recenterPos;
            rYaw = m_recenterYaw;
        }
        if (!hasRec) { rPos = { 0.0f, 0.0f, 0.0f }; rYaw = 0.0f; }
        const XrQuaternionf rYawQ{ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
        const XrQuaternionf invYawQ = ConjQuatXR(rYawQ);
        const XrVector3f relPos = RotateVecXR(invYawQ, {
            pose.position.x - rPos.x,
            pose.position.y - rPos.y,
            pose.position.z - rPos.z
        });
        const XrQuaternionf relQ = NormalizeQuatXR(MulQuatXR(invYawQ, NormalizeQuatXR(pose.orientation)));
        const XrVector3f fwd = RotateVecXR(relQ, { 0.0f, 0.0f, -1.0f });
        const float pitchDeg = std::asin(std::clamp(fwd.y, -0.96f, 0.96f)) * kRad2Deg;
        const float yawDeg = std::clamp(std::atan2(-fwd.x, -fwd.z) * kRad2Deg, -75.0f, 75.0f);

        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        if (isChat) {
            HudPanelPose& cp = cfg.chatPose;
            cp.offX = relPos.x;
            cp.offY = relPos.y;
            cp.offZ = relPos.z;
            cp.pitchDeg = pitchDeg;
            cp.yawDeg = yawDeg;
            if (std::fabs(sizeDelta) > 1e-4f) {
                cp.width += sizeDelta;
            }
            cp = ClampHudPanelPose(cp);
        } else if (isPt) {
            HudPanelPose& pp = cfg.mrPassthroughPose;
            pp.offX = relPos.x;
            pp.offY = relPos.y;
            pp.offZ = relPos.z;
            pp.pitchDeg = pitchDeg;
            pp.yawDeg = yawDeg;
            if (std::fabs(sizeDelta) > 1e-4f) {
                const float oldW = (std::max)(pp.width, 0.16f);
                pp.width = std::clamp(pp.width + sizeDelta, 0.16f, 1.50f);
                cfg.mrPassthroughHeight = std::clamp(cfg.mrPassthroughHeight * (pp.width / oldW), 0.12f, 0.85f);
            }
            pp = ClampHudPanelPose(pp);
        } else if (!isWheel && !isMirror) {
            HudPanelPose& hp = cfg.hudPanels[panelIdx];
            hp.offX = relPos.x;
            hp.offY = relPos.y;
            hp.offZ = relPos.z;
            hp.pitchDeg = pitchDeg;
            hp.yawDeg = yawDeg;
            if (std::fabs(sizeDelta) > 1e-4f) {
                hp.width += sizeDelta;
            }
            hp = ClampHudPanelPose(hp);
        } else if (isMirror) {
            HudPanelPose& mp = cfg.mirrorPose;
            mp.offX = relPos.x;
            mp.offY = relPos.y;
            mp.offZ = relPos.z;
            mp.pitchDeg = pitchDeg;
            mp.yawDeg = yawDeg;
            if (std::fabs(sizeDelta) > 1e-4f) {
                mp.width += sizeDelta;
            }
            mp = ClampMirrorPose(mp);
        } else {
            cfg.wheelOffX = std::clamp(relPos.x, -0.8f, 0.8f);
            cfg.wheelOffY = std::clamp(relPos.y, -0.8f, 0.4f);
            cfg.wheelOffZ = std::clamp(relPos.z, -0.95f, -0.18f);
            cfg.wheelPitchDeg = std::clamp(-pitchDeg, -20.0f, 70.0f);
            if (std::fabs(sizeDelta) > 1e-4f) {
                cfg.wheelRadius = std::clamp(cfg.wheelRadius + sizeDelta, 0.10f, 0.28f);
            }
        }
        SyncActiveProfileFromConfigUnlocked(cfg);
        m_reposDirty = true;
    };

    float reposSizeScale = 0.25f;
    int smAnchorNow = SM_HUD_ANCHOR_HEAD;
    if (isWheel) {
        reposSizeScale = 0.08f;
    } else if (isSmHud) {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        smAnchorNow = std::clamp(GetVRConfig().smHudPanelAnchor[smPanelIdx], 0, SM_HUD_ANCHOR_COUNT - 1);
        reposSizeScale = (smAnchorNow == SM_HUD_ANCHOR_HEAD) ? 0.25f : 0.14f;
    }

    if (m_reposDragging) {
        const int dh = m_reposDragHand;
        if (dh >= 0 && dh <= 1 && grips[dh] && (m_ctrlVisuals[dh].valid || m_ctrlVisuals[dh].aimValid)) {
            const XrPosef& hPose = m_ctrlVisuals[dh].valid ? m_ctrlVisuals[dh].gripPose : m_ctrlVisuals[dh].aimPose;
            const XrQuaternionf curQ = NormalizeQuatXR(hPose.orientation);
            const XrVector3f off = RotateVecXR(curQ, m_reposDragRelPos);
            m_reposLivePose.position = { hPose.position.x + off.x, hPose.position.y + off.y, hPose.position.z + off.z };
            m_reposLivePose.orientation = NormalizeQuatXR(MulQuatXR(curQ, m_reposDragRelOri));

            if (btnX && !m_prevReposBtnX) {
                if (isSmHud) {
                    XrPosef parentPose{};
                    bool dummyView = false;
                    if (!GetSmHudAnchorFrame(smAnchorNow, parentPose, dummyView)) {
                        parentPose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f } };
                    }
                    const HudPanelPose defPose = GetDefaultSmHudPanelPose(smPanelIdx, smAnchorNow);
                    const XrQuaternionf localQ = NormalizeQuatXR(MulQuatXR(
                        QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, defPose.yawDeg * kDeg2Rad),
                        QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, defPose.pitchDeg * kDeg2Rad)));
                    m_reposLivePose.orientation = NormalizeQuatXR(MulQuatXR(NormalizeQuatXR(parentPose.orientation), localQ));
                } else {
                    float rYaw = 0.0f;
                    {
                        std::lock_guard<std::mutex> lock(m_poseMutex);
                        rYaw = m_hasRecentered ? m_recenterYaw : 0.0f;
                    }
                    const XrQuaternionf rYawQ{ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
                    const HudPanelPose defPose = isChat ? GetDefaultChatPose()
                                                        : (isPt ? GetDefaultPassthroughPose()
                                                                : (isMirror ? GetDefaultMirrorPose() : GetDefaultHudPanelPose(panelIdx)));
                    const float uprightPitchDeg = isWheel ? -22.0f : defPose.pitchDeg;
                    const float uprightYawDeg = isWheel ? 0.0f : defPose.yawDeg;
                    const XrQuaternionf localQ = NormalizeQuatXR(MulQuatXR(
                        QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, uprightYawDeg * kDeg2Rad),
                        QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, uprightPitchDeg * kDeg2Rad)));
                    m_reposLivePose.orientation = NormalizeQuatXR(MulQuatXR(rYawQ, localQ));
                }
                const XrQuaternionf invH = ConjQuatXR(curQ);
                m_reposDragRelOri = NormalizeQuatXR(MulQuatXR(invH, m_reposLivePose.orientation));
                TriggerHapticPulse(dh, 0.30f, 15);
            }

            float sizeDelta = 0.0f;
            if (std::fabs(stickRY) > 0.15f) {
                sizeDelta = stickRY * dt * reposSizeScale;
            }
            savePoseToConfig(m_reposLivePose, sizeDelta);
        } else {
            m_reposDragging = false;
            savePoseToConfig(m_reposLivePose, 0.0f);
            SaveVRConfig();
            m_reposDirty = false;
            TriggerHapticPulse((dh >= 0 && dh <= 1) ? dh : 1, 0.35f, 18);
            LOG("Saved Grab-to-Place pose (%s)",
                isSmHud ? "ShootMania HUD Panel"
                        : (isChat ? "VR Chat HUD"
                                  : (isPt ? "MR Passthrough Window"
                                          : (isWheel ? "Air Wheel" : (isMirror ? "Rearview Mirror" : "Race HUD Panel")))));
        }
    } else {
        if (isSmHud) {
            VRConfig cfgTmp;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                cfgTmp = GetVRConfig();
            }
            bool dummyView = false;
            m_reposLivePose = ComputeSmHudPanelPose(cfgTmp, smPanelIdx, true, dummyView);
        }
        for (int h = 0; h < 2; ++h) {
            if (grips[h] && !m_prevReposGrip[h] && (m_ctrlVisuals[h].valid || m_ctrlVisuals[h].aimValid)) {
                const XrPosef& hPose = m_ctrlVisuals[h].valid ? m_ctrlVisuals[h].gripPose : m_ctrlVisuals[h].aimPose;
                const XrQuaternionf invQ = ConjQuatXR(NormalizeQuatXR(hPose.orientation));
                m_reposDragRelPos = RotateVecXR(invQ, {
                    m_reposLivePose.position.x - hPose.position.x,
                    m_reposLivePose.position.y - hPose.position.y,
                    m_reposLivePose.position.z - hPose.position.z
                });
                m_reposDragRelOri = NormalizeQuatXR(MulQuatXR(invQ, NormalizeQuatXR(m_reposLivePose.orientation)));
                m_reposDragHand = h;
                m_reposDragging = true;
                TriggerHapticPulse(h, 0.30f, 16);
                break;
            }
        }
        if (std::fabs(stickRY) > 0.15f) {
            savePoseToConfig(m_reposLivePose, stickRY * dt * reposSizeScale);
        }
    }

    m_prevReposGrip[0] = grips[0];
    m_prevReposGrip[1] = grips[1];
    m_prevReposBtnX = btnX;

    if (isWheel) {
        VRConfig cfg;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            cfg = GetVRConfig();
        }
        m_wheelVisual.visible = true;
        m_wheelVisual.pose = m_reposLivePose;
        m_wheelVisual.radius = cfg.wheelRadius;
        m_wheelVisual.steerAngleRad = 0.0f;
        m_wheelVisual.leftGrabbed = m_reposDragging && (m_reposDragHand == 0);
        m_wheelVisual.rightGrabbed = m_reposDragging && (m_reposDragHand == 1);
        m_wheelVisual.leftNearRim = false;
        m_wheelVisual.rightNearRim = false;
        m_wheelVisual.repositioning = true;
        m_wheelVisual.rpmRatio = 0.0f;
        m_wheelVisual.showLedStrip = cfg.airWheelLedStrip;
        m_wheelVisual.isTurbo = false;
        m_wheelVisual.showHands = false;
    } else {
        m_wheelVisual.visible = false;
    }

    if (exitRequested) {
        SaveVRConfig();
        m_reposDirty = false;
        m_repositionMode.store(0, std::memory_order_release);
        m_reposDragging = false;
        m_wheelVisual.visible = false;
        TriggerHapticPulse(0, 0.35f, 22);
        TriggerHapticPulse(1, 0.35f, 22);
        LOG("Exited VR Grab-to-Place mode");
    }
}

void OpenXRManager::UpdateTabletopReplayControls(bool gripL, bool gripR, float stickLX, float stickLY,
                                                 float stickRX, float stickRY, bool btnX, bool btnB, float deadzone) {
    constexpr float kPi = 3.14159265358979323846f;
    auto wrapPi = [&](float d) -> float {
        while (d > kPi)  d -= 2.0f * kPi;
        while (d < -kPi) d += 2.0f * kPi;
        return d;
    };

    const ULONGLONG now = GetTickCount64();
    float dt = 0.011f;
    if (m_lastTabletopMs != 0 && now >= m_lastTabletopMs) {
        dt = std::clamp(static_cast<float>(now - m_lastTabletopMs) / 1000.0f, 0.001f, 0.05f);
    }
    m_lastTabletopMs = now;

    float rYaw = 0.0f;
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        rYaw = m_hasRecentered ? m_recenterYaw : 0.0f;
    }
    const XrQuaternionf invYawQ = ConjQuatXR({ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) });

    TabletopCameraDelta delta{};
    if (btnB && !m_prevTabletopBtnB) {
        delta.toggleCockpitView = true;
        delta.hasInput = true;
        TriggerHapticPulse(1, 0.28f, 16);
    }
    if (btnX && !m_prevTabletopBtnX) {
        delta.resetPose = true;
        delta.hasInput = true;
        TriggerHapticPulse(0, 0.25f, 16);
        TriggerHapticPulse(1, 0.25f, 16);
    }
    m_prevTabletopBtnX = btnX;
    m_prevTabletopBtnB = btnB;

    const bool valid0 = m_ctrlVisuals[0].valid || m_ctrlVisuals[0].aimValid;
    const bool valid1 = m_ctrlVisuals[1].valid || m_ctrlVisuals[1].aimValid;
    const XrVector3f p0 = valid0
        ? (m_ctrlVisuals[0].valid ? m_ctrlVisuals[0].gripPose.position : m_ctrlVisuals[0].aimPose.position)
        : XrVector3f{ 0.0f, 0.0f, 0.0f };
    const XrVector3f p1 = valid1
        ? (m_ctrlVisuals[1].valid ? m_ctrlVisuals[1].gripPose.position : m_ctrlVisuals[1].aimPose.position)
        : XrVector3f{ 0.0f, 0.0f, 0.0f };

    if (gripL && gripR && valid0 && valid1) {
        const XrVector3f rel0 = RotateVecXR(invYawQ, p0);
        const XrVector3f rel1 = RotateVecXR(invYawQ, p1);
        const float dx = rel1.x - rel0.x;
        const float dy = rel1.y - rel0.y;
        const float dz = rel1.z - rel0.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float hLenSq = dx * dx + dz * dz;
        const float yaw = (hLenSq > 0.0009f) ? std::atan2(-dz, dx) : m_prevTabletopPinchYaw;

        if (m_prevTabletopPinch && m_prevTabletopPinchDist > 0.04f && dist > 0.04f) {
            delta.scaleMul *= std::clamp(m_prevTabletopPinchDist / dist, 0.78f, 1.28f);
            if (hLenSq > 0.0009f) {
                delta.yawDelta += std::clamp(wrapPi(yaw - m_prevTabletopPinchYaw), -0.35f, 0.35f);
            }
            delta.hasInput = true;
        }
        m_prevTabletopPinch = true;
        m_prevTabletopPinchDist = dist;
        m_prevTabletopPinchYaw = yaw;
        m_prevTabletopGrip[0] = false;
        m_prevTabletopGrip[1] = false;
    } else {
        m_prevTabletopPinch = false;
        const bool grips[2] = { gripL && valid0, gripR && valid1 };
        const XrVector3f pts[2] = { p0, p1 };
        for (int h = 0; h < 2; ++h) {
            if (grips[h]) {
                if (m_prevTabletopGrip[h]) {
                    const XrVector3f dLocal{
                        pts[h].x - m_prevTabletopGripPos[h].x,
                        pts[h].y - m_prevTabletopGripPos[h].y,
                        pts[h].z - m_prevTabletopGripPos[h].z
                    };
                    const XrVector3f dViewer = RotateVecXR(invYawQ, dLocal);
                    delta.panX -= dViewer.x;
                    delta.panY -= dViewer.y;
                    delta.panZ -= dViewer.z;
                    delta.hasInput = true;
                }
                m_prevTabletopGrip[h] = true;
                m_prevTabletopGripPos[h] = pts[h];
            } else {
                m_prevTabletopGrip[h] = false;
            }
        }
    }

    const float lx = ApplyDeadzone(stickLX, deadzone);
    const float ly = ApplyDeadzone(stickLY, deadzone);
    const float rx = ApplyDeadzone(stickRX, deadzone);
    const float ry = ApplyDeadzone(stickRY, deadzone);
    if (std::fabs(lx) > 0.001f || std::fabs(ly) > 0.001f) {
        delta.panX += lx * dt * 0.90f;
        delta.panZ -= ly * dt * 0.90f;
        delta.hasInput = true;
    }
    if (std::fabs(rx) > 0.001f) {
        delta.yawDelta += rx * dt * 1.85f;
        delta.hasInput = true;
    }
    if (std::fabs(ry) > 0.001f) {
        delta.pitchDelta += ry * dt * 1.45f;
        delta.hasInput = true;
    }

    if (delta.hasInput && GameHooks::IsInstalled()) {
        GameHooks::ApplyTabletopCameraDelta(delta);
    }
}

void OpenXRManager::FlushHaptics(bool inRace, bool inShootMania) {
    if (!m_actionsInitialized || !m_xrApplyHapticFeedback || m_actHaptic == XR_NULL_HANDLE) return;

    ULONGLONG now = GetTickCount64();
    float vib[2] = { 0.0f, 0.0f };
    float vibFreq[2] = { 0.0f, 0.0f };

    bool enableDrivingHaptics = true;
    float drivingHapticsStrength = 0.75f;
    float ffbSurfaceGain = 1.0f;
    float ffbDriftGain = 1.0f;
    float ffbImpactGain = 1.0f;
    float ffbShiftTurboGain = 1.0f;
    bool airWheelFfb = true;
    int driveSteerMode = VR_STEER_THUMBSTICK;

    bool smEnableCombatHaptics = true;
    float smCombatHapticsStrength = 0.85f;
    bool smEnableJetpackHitHaptics = true;
    int smBindShoot = SM_BTN_RT;
    int smBindAction = SM_BTN_LT;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        enableDrivingHaptics = cfg.enableDrivingHaptics;
        drivingHapticsStrength = std::clamp(cfg.drivingHapticsStrength, 0.0f, 1.50f);
        ffbSurfaceGain = std::clamp(cfg.ffbSurfaceGain, 0.0f, 2.0f);
        ffbDriftGain = std::clamp(cfg.ffbDriftGain, 0.0f, 2.0f);
        ffbImpactGain = std::clamp(cfg.ffbImpactGain, 0.0f, 2.0f);
        ffbShiftTurboGain = std::clamp(cfg.ffbShiftTurboGain, 0.0f, 2.0f);
        airWheelFfb = cfg.airWheelFfb;
        driveSteerMode = cfg.driveSteerMode;
        smEnableCombatHaptics = cfg.smEnableCombatHaptics;
        smCombatHapticsStrength = std::clamp(cfg.smCombatHapticsStrength, 0.0f, 1.50f);
        smEnableJetpackHitHaptics = cfg.smEnableJetpackHitHaptics;
        smBindShoot = cfg.smBindShoot;
        smBindAction = cfg.smBindAction;
    }

    auto bindHandSide = [](int bind, int fallback) -> int {
        switch (bind) {
            case SM_BTN_LT:
            case SM_BTN_LGRIP:
            case SM_BTN_X:
            case SM_BTN_Y:
            case SM_BTN_L3:
                return 0;
            case SM_BTN_RT:
            case SM_BTN_RGRIP:
            case SM_BTN_A:
            case SM_BTN_B:
            case SM_BTN_R3:
                return 1;
            default:
                return fallback;
        }
    };

    if (!inShootMania) {
        m_smHapticsSeqInited = false;
    } else if (GameHooks::IsInstalled()) {
        ShootManiaHudData smHud{};
        if (GameHooks::GetShootManiaHudData(smHud) && smHud.valid) {
            if (!m_smHapticsSeqInited) {
                m_smPrevShotSeq = smHud.shotEventSeq;
                m_smPrevHitTakenSeq = smHud.hitTakenEventSeq;
                m_smPrevHitInflictedSeq = smHud.hitInflictedEventSeq;
                m_smPrevElimSeq = smHud.elimEventSeq;
                m_smHapticsSeqInited = true;
            } else if (smEnableCombatHaptics && smCombatHapticsStrength > 0.01f) {
                const float str = smCombatHapticsStrength;
                const int fireHand = bindHandSide(smBindShoot, 1);
                const int offFireHand = 1 - fireHand;
                const int actHand = bindHandSide(smBindAction, 0);

                if (smHud.shotEventSeq != m_smPrevShotSeq) {
                    m_smPrevShotSeq = smHud.shotEventSeq;
                    switch (smHud.lastShotWeapon) {
                        case SM_WPN_LASER:
                            TriggerHapticPulse(fireHand, std::clamp(0.92f * str, 0.0f, 1.0f), 70, 240.0f);
                            TriggerDelayedHapticCue(fireHand, 75, std::clamp(0.35f * str, 0.0f, 1.0f), 30, 300.0f);
                            TriggerHapticPulse(offFireHand, std::clamp(0.22f * str, 0.0f, 1.0f), 40, 180.0f);
                            break;
                        case SM_WPN_ROCKET:
                            TriggerHapticPulse(fireHand, std::clamp(0.78f * str, 0.0f, 1.0f), 55, 110.0f);
                            break;
                        case SM_WPN_NUCLEUS:
                            TriggerHapticPulse(fireHand, std::clamp(0.95f * str, 0.0f, 1.0f), 110, 75.0f);
                            TriggerHapticPulse(offFireHand, std::clamp(0.28f * str, 0.0f, 1.0f), 75, 70.0f);
                            break;
                        case SM_WPN_ARROW:
                            TriggerHapticPulse(fireHand, std::clamp(0.52f * str, 0.0f, 1.0f), 32, 280.0f);
                            break;
                        default:
                            TriggerHapticPulse(fireHand, std::clamp(0.74f * str, 0.0f, 1.0f), 60, 140.0f);
                            break;
                    }
                }

                if (smEnableJetpackHitHaptics) {
                    if (smHud.hitTakenEventSeq != m_smPrevHitTakenSeq) {
                        m_smPrevHitTakenSeq = smHud.hitTakenEventSeq;
                        const float hitAmp = std::clamp((0.75f + 0.0025f * static_cast<float>(smHud.lastDamageTakenDelta)) * str, 0.35f, 1.0f);
                        float leftMul = 1.0f;
                        float rightMul = 1.0f;
                        if (smHud.lastHitHasDir) {
                            const float sideDot =
                                smHud.lastHitWorldDir[0] * smHud.camLeftW[0] +
                                smHud.lastHitWorldDir[1] * smHud.camLeftW[1] +
                                smHud.lastHitWorldDir[2] * smHud.camLeftW[2];
                            leftMul  = std::clamp(0.55f + 0.45f * sideDot, 0.20f, 1.0f);
                            rightMul = std::clamp(0.55f - 0.45f * sideDot, 0.20f, 1.0f);
                        }
                        TriggerHapticPulse(0, std::clamp(hitAmp * leftMul, 0.15f, 1.0f), 115, 65.0f);
                        TriggerHapticPulse(1, std::clamp(hitAmp * rightMul, 0.15f, 1.0f), 115, 65.0f);
                    }
                    if (smHud.elimEventSeq != m_smPrevElimSeq) {
                        m_smPrevElimSeq = smHud.elimEventSeq;
                        TriggerHapticPulse(fireHand, std::clamp(0.58f * str, 0.0f, 1.0f), 40, 260.0f);
                        TriggerDelayedHapticCue(fireHand, 65, std::clamp(0.45f * str, 0.0f, 1.0f), 38, 290.0f);
                    } else if (smHud.hitInflictedEventSeq != m_smPrevHitInflictedSeq) {
                        m_smPrevHitInflictedSeq = smHud.hitInflictedEventSeq;
                        TriggerHapticPulse(fireHand, std::clamp(0.38f * str, 0.0f, 1.0f), 24, 300.0f);
                    }
                    if (smHud.isUsingStamina) {
                        const float jetAmp = std::clamp((0.16f + 0.07f * std::sin(static_cast<float>(now) * 0.07f)) * str, 0.0f, 1.0f);
                        vib[actHand] = (std::max)(vib[actHand], jetAmp);
                        vibFreq[actHand] = 85.0f;
                        vib[1 - actHand] = (std::max)(vib[1 - actHand], jetAmp * 0.45f);
                        vibFreq[1 - actHand] = 85.0f;
                    }
                } else {
                    m_smPrevHitTakenSeq = smHud.hitTakenEventSeq;
                    m_smPrevHitInflictedSeq = smHud.hitInflictedEventSeq;
                    m_smPrevElimSeq = smHud.elimEventSeq;
                }
            } else {
                m_smPrevShotSeq = smHud.shotEventSeq;
                m_smPrevHitTakenSeq = smHud.hitTakenEventSeq;
                m_smPrevHitInflictedSeq = smHud.hitInflictedEventSeq;
                m_smPrevElimSeq = smHud.elimEventSeq;
            }
        }
    }

    const bool vrDriveActive = inRace && (m_repositionMode.load(std::memory_order_relaxed) == 0) && IsVrDrivingActive(now);
    const bool wheelGrabbed = (driveSteerMode == VR_STEER_AIR_WHEEL) && (m_airWheelGrabbed[0] || m_airWheelGrabbed[1]);
    if (vrDriveActive || (inRace && wheelGrabbed && airWheelFfb)) {
        if (vrDriveActive) {
            std::lock_guard<std::mutex> lock(m_vibMutex);
            if ((now - m_lastGameVibMs) <= 150) {
                vib[0] = m_gameVibLeft;
                vib[1] = m_gameVibRight;
            }
        }
        VehicleTelemetry tel{};
        const bool haveTel = ((enableDrivingHaptics && drivingHapticsStrength > 0.01f && vrDriveActive) ||
                              (inRace && wheelGrabbed && airWheelFfb))
                             && GameHooks::GetVehicleTelemetry(tel) && tel.valid;

        if (vrDriveActive && enableDrivingHaptics && drivingHapticsStrength > 0.01f) {
            if (haveTel) {
                float procL = 0.0f;
                float procR = 0.0f;

                if (tel.offRoadSurface && tel.wheelsContact > 0 && tel.displaySpeedKmh > 15) {
                    float spdRatio = std::clamp(static_cast<float>(tel.displaySpeedKmh) / 160.0f, 0.15f, 1.0f);
                    float texOsc = 0.72f + 0.28f * std::sin(static_cast<float>(now) * 0.055f);
                    float offAmp = (0.09f + 0.17f * spdRatio) * texOsc * ffbSurfaceGain;
                    procL = (std::max)(procL, offAmp);
                    procR = (std::max)(procR, offAmp);
                }

                if ((tel.wheelsSkidding >= 2 || tel.isSliding) && tel.wheelsContact > 0 && tel.displaySpeedKmh > 15) {
                    float slipAmp = std::clamp(0.12f + tel.maxWheelSlip * 0.30f, 0.12f, 0.42f) * ffbDriftGain;
                    float sb = std::clamp(tel.inputSteer, -1.0f, 1.0f);
                    procL = (std::max)(procL, slipAmp * (1.0f - 0.18f * sb));
                    procR = (std::max)(procR, slipAmp * (1.0f + 0.18f * sb));
                }

                if (tel.lastShiftMs != 0 && (now >= tel.lastShiftMs) && ((now - tel.lastShiftMs) < 42ULL) &&
                    tel.displaySpeedKmh > 25) {
                    const float shiftAmp = 0.28f * ffbShiftTurboGain;
                    procL = (std::max)(procL, shiftAmp);
                    procR = (std::max)(procR, shiftAmp);
                }
                if (tel.isTurbo && tel.wheelsContact > 0 && tel.displaySpeedKmh > 30) {
                    const float turboAmp = (0.14f + 0.06f * std::sin(static_cast<float>(now) * 0.08f)) * ffbShiftTurboGain;
                    procL = (std::max)(procL, turboAmp);
                    procR = (std::max)(procR, turboAmp);
                }

                float thud = 0.0f;
                if (tel.lastLandMs != 0 && (now >= tel.lastLandMs) && ((now - tel.lastLandMs) < 60ULL)) {
                    thud = (std::max)(thud, 0.38f);
                }
                if (tel.lastImpactMs != 0 && (now >= tel.lastImpactMs) && ((now - tel.lastImpactMs) < 65ULL)) {
                    thud = (std::max)(thud, std::clamp(0.32f + tel.lastImpactStrength * 0.50f, 0.32f, 0.85f));
                }
                if (thud > 0.0f) {
                    const float gThud = thud * ffbImpactGain;
                    procL = (std::max)(procL, gThud);
                    procR = (std::max)(procR, gThud);
                }

                vib[0] = std::clamp((std::max)(vib[0] * drivingHapticsStrength, procL * drivingHapticsStrength), 0.0f, 1.0f);
                vib[1] = std::clamp((std::max)(vib[1] * drivingHapticsStrength, procR * drivingHapticsStrength), 0.0f, 1.0f);
            } else {
                vib[0] = std::clamp(vib[0] * drivingHapticsStrength, 0.0f, 1.0f);
                vib[1] = std::clamp(vib[1] * drivingHapticsStrength, 0.0f, 1.0f);
            }
        }

        // Independent Air Steering Wheel Pseudo-FFB (cornering load + slip scrub + offroad + shift/turbo + impacts)
        if (inRace && airWheelFfb && wheelGrabbed && haveTel && tel.wheelsContact > 0 && tel.displaySpeedKmh > 8) {
            const float spdFactor = std::clamp(static_cast<float>(tel.displaySpeedKmh) / 140.0f, 0.0f, 1.0f);
            const float load = std::fabs(tel.inputSteer) * spdFactor * 0.22f * ffbSurfaceGain;
            const float scrub = std::clamp(tel.maxWheelSlip, 0.0f, 1.0f) * 0.35f * ffbDriftGain;
            const float chatter = tel.offRoadSurface
                ? (0.12f + 0.06f * std::sin(static_cast<float>(now) * 0.06f)) * ffbSurfaceGain : 0.0f;
            const float turboHum = tel.isTurbo ? (0.10f * ffbShiftTurboGain) : 0.0f;
            float impactSpike = 0.0f;
            if ((tel.lastLandMs != 0 && (now >= tel.lastLandMs) && ((now - tel.lastLandMs) < 60ULL)) ||
                (tel.lastImpactMs != 0 && (now >= tel.lastImpactMs) && ((now - tel.lastImpactMs) < 65ULL))) {
                impactSpike = 0.35f * ffbImpactGain;
            }
            const float ffbGain = (std::max)(drivingHapticsStrength, 0.45f);
            const float ffb = std::clamp((load + scrub + chatter + turboHum + impactSpike) * ffbGain, 0.0f, 0.85f);
            for (int h = 0; h < 2; ++h) {
                if (m_airWheelGrabbed[h]) {
                    vib[h] = (std::max)(vib[h], ffb);
                }
            }
        }
    }

    for (int h = 0; h < 2; ++h) {
        float amp = vib[h];
        float freqHz = vibFreq[h];
        if (now < m_pulseEndMs[h] && m_pulseAmp[h] >= amp) {
            amp = m_pulseAmp[h];
            freqHz = m_pulseFreq[h];
        }
        if (now >= m_cue2StartMs[h] && now < m_cue2EndMs[h] && m_cue2Amp[h] >= amp) {
            amp = m_cue2Amp[h];
            freqHz = m_cue2Freq[h];
        }
        if (amp > 0.02f) {
            XrHapticActionInfo hInfo{ XR_TYPE_HAPTIC_ACTION_INFO };
            hInfo.action = m_actHaptic;
            hInfo.subactionPath = m_handPaths[h];
            XrHapticVibration hVib{ XR_TYPE_HAPTIC_VIBRATION };
            hVib.duration = 40 * 1000000LL; // 40ms
            hVib.frequency = (freqHz > 1.0f) ? freqHz : XR_FREQUENCY_UNSPECIFIED;
            hVib.amplitude = std::clamp(amp, 0.0f, 1.0f);
            m_xrApplyHapticFeedback(m_session, &hInfo, reinterpret_cast<const XrHapticBaseHeader*>(&hVib));
            m_prevHapticActive[h] = true;
        } else {
            m_prevHapticActive[h] = false;
        }
    }
}

void OpenXRManager::UpdateControllers(bool inRace, bool inShootMania, bool quadInteractive, const XrPosef& quadPose, float quadW, float quadH) {
    VRConfig cfgCopy;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        cfgCopy = GetVRConfig();
    }
    m_perfStatsActive.store(cfgCopy.showPerfStats, std::memory_order_relaxed);
    const bool enableCtrl = cfgCopy.enableControllers;
    const bool enableEdVR = cfgCopy.enableEditorVR;
    const float deadzone = std::clamp(cfgCopy.stickDeadzone, 0.0f, 0.35f);
    const int menuCombo = cfgCopy.menuCtrlCombo;
    const int ctrlBindRecenter = cfgCopy.ctrlBindRecenter;
    const int ctrlBindPreset = cfgCopy.ctrlBindPreset;
    const int ctrlBindHandedness = cfgCopy.ctrlBindHandedness;
    const int ctrlBindPeekHud = cfgCopy.ctrlBindPeekHud;
    const int ctrlBindPassthrough = cfgCopy.ctrlBindPassthrough;
    const bool cockpitRestrictedOut = cfgCopy.cockpitOnlyWheelAndHud && !IsCockpitCameraPreset(cfgCopy.presetIndex);
    const bool inSpectatorReplay = inRace && !quadInteractive && GameHooks::IsInstalled() && GameHooks::IsSpectatorOrReplay();
    const bool inTabletop = inSpectatorReplay && GameHooks::IsTabletopDioramaActive();

    bool settingsOpen = VRSettingsUI::Get().IsOpen();
    const EditorKind edKind = (!inRace && !inShootMania && enableEdVR && GameHooks::IsInstalled() &&
                               m_stereoOverrideActive.load(std::memory_order_relaxed))
        ? GameHooks::GetEditorKind() : EDITOR_NONE;
    const bool inEditor = (edKind != EDITOR_NONE);
    const bool hasModalMenus = inEditor && GameHooks::HasActiveMenus();

    auto updateHmdOnlySmInput = [&]() {
        ShootManiaVRInput smIn{};
        if (inShootMania && !quadInteractive && !settingsOpen && !inEditor &&
            m_sessionState == XR_SESSION_STATE_FOCUSED) {
            XrVector3f hPos{ 0.0f, 0.0f, 0.0f };
            XrQuaternionf hq{ 0.0f, 0.0f, 0.0f, 1.0f };
            XrVector3f rPos{ 0.0f, 0.0f, 0.0f };
            float rYaw = 0.0f;
            bool validPose = false;
            {
                std::lock_guard<std::mutex> lock(m_poseMutex);
                validPose = m_hasValidPose;
                hPos = m_headPos;
                hq = m_headQuat;
                rPos = m_recenterPos;
                rYaw = m_recenterYaw;
            }
            if (validPose) {
                smIn.allowHmdPose = true;
                smIn.hmdPoseLocal = { hq, hPos };
                smIn.recenterPosLocal = rPos;
                smIn.recenterYawRad = rYaw;
                ComputeRecenteredYawPitchXR(hq, rYaw, smIn.hmdYawRad, smIn.hmdPitchRad);
            }
        }
        std::lock_guard<std::mutex> lock(m_smMutex);
        m_smInput = smIn;
        m_smSnapTurnLatch = false;
        m_smLastTurnQpc = 0;
    };

    const bool enteringEditor = (!m_editorWasActive && inEditor) || (inEditor && edKind != m_prevEditorKind);
    const bool leavingEditor  = (m_editorWasActive && !inEditor);
    if (enteringEditor || leavingEditor) {
        ReleaseAllEditorInputs();
        m_editorShowUiQuad = true;
        if (enteringEditor) {
            m_editorTriggerLatch[0] = true;
            m_editorTriggerLatch[1] = true;
            m_editorBtnLatchA    = true;
            m_editorBtnLatchB    = true;
            m_editorBtnLatchX    = true;
            m_editorBtnLatchY    = true;
            m_editorBtnLatchMenu = true;
            m_editorBtnLatchL3   = true;
            m_editorBtnLatchR3   = true;
            m_editorClickBlockUntilMs = GetTickCount64() + 350;
            m_tapBtnAPulseUntilMs = 0;
            m_tapBtnMenuPulseUntilMs = 0;
            LOG("Editor VR entry: latched triggers/buttons & 350ms click guard (kind=%d)", static_cast<int>(edKind));
        }
        if (leavingEditor) {
            m_laserTriggerLatch[0] = true;
            m_laserTriggerLatch[1] = true;
        }
    }
    m_editorWasActive = inEditor;
    m_prevEditorKind = edKind;

    if (!m_actionsInitialized || !enableCtrl ||
        !m_sessionRunning.load(std::memory_order_acquire) ||
        m_sessionState != XR_SESSION_STATE_FOCUSED) {
        updateHmdOnlySmInput();
        PollNonVrDriveInputs(inRace && !quadInteractive, settingsOpen);
        if (m_repositionMode.load(std::memory_order_relaxed) != 0) {
            StartRepositionMode(0);
        }
        m_ctrlVisuals[0] = {};
        m_ctrlVisuals[1] = {};
        m_prevTabletopGrip[0] = m_prevTabletopGrip[1] = false;
        m_prevTabletopPinch = false;
        m_prevTabletopBtnX = m_prevTabletopBtnB = false;
        if (inRace && !quadInteractive && !inTabletop && !settingsOpen &&
            cfgCopy.driveSteerMode == VR_STEER_AIR_WHEEL && !cockpitRestrictedOut &&
            m_sessionRunning.load(std::memory_order_acquire) &&
            m_sessionState == XR_SESSION_STATE_FOCUSED) {
            const ULONGLONG nowWheel = GetTickCount64();
            float wheelDt = 0.011f;
            if (m_lastWheelUpdateMs != 0 && nowWheel >= m_lastWheelUpdateMs) {
                wheelDt = std::clamp(static_cast<float>(nowWheel - m_lastWheelUpdateMs) / 1000.0f, 0.001f, 0.05f);
            }
            m_lastWheelUpdateMs = nowWheel;
            VehicleTelemetry tel{};
            if (GameHooks::IsInstalled()) {
                GameHooks::GetVehicleTelemetry(tel);
            }
            float dummySteer = 0.0f;
            UpdateAirSteeringWheel(wheelDt, false, false, 0.0f, deadzone, cfgCopy, tel, dummySteer);
        } else {
            m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
            m_airWheelPrevNear[0] = m_airWheelPrevNear[1] = false;
            m_airWheelAngleRad = 0.0f;
            m_airWheelPrevGrabCount = 0;
            m_wheelVisual = {};
        }
        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            m_ctrlInput = {};
            m_ctrlInput.suppressXInput = (settingsOpen || (inEditor && m_actionsInitialized && enableCtrl) ||
                                          (inShootMania && quadInteractive));
        }
        m_lastTrigL = 0.0f;
        m_lastTrigR = 0.0f;
        m_laserHitValid = false;
        m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
        m_peekHudHeld = false;
        m_menuComboDownMs = 0;
        m_menuComboLatched = false;
        m_prevRawBtnA = false;
        m_btnAConsumedByMenu = false;
        m_tapBtnAPulseUntilMs = 0;
        m_prevRawBtnMenu = false;
        m_btnMenuConsumedByMenu = false;
        m_tapBtnMenuPulseUntilMs = 0;
        m_settingsTriggerLatch[0] = m_settingsTriggerLatch[1] = false;
        m_handHadHit[0] = m_handHadHit[1] = false;
        m_handHitDist[0] = m_handHitDist[1] = 0.0f;
        m_activeOffQuadSinceMs = 0;
        if (inEditor) {
            ReleaseAllEditorInputs();
        } else {
            ReleaseLaserMouseIfHeld();
        }
        return;
    }

    XrActiveActionSet activeSet{};
    activeSet.actionSet = m_actionSet;
    activeSet.subactionPath = XR_NULL_PATH;
    XrActionsSyncInfo syncInfo{ XR_TYPE_ACTIONS_SYNC_INFO };
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeSet;
    if (XR_FAILED(m_xrSyncActions(m_session, &syncInfo))) {
        return;
    }

    auto readFloat = [&](XrAction act, XrPath sub) -> float {
        XrActionStateGetInfo gi{ XR_TYPE_ACTION_STATE_GET_INFO };
        gi.action = act;
        gi.subactionPath = sub;
        XrActionStateFloat st{ XR_TYPE_ACTION_STATE_FLOAT };
        if (XR_SUCCEEDED(m_xrGetActionStateFloat(m_session, &gi, &st)) && st.isActive) {
            return std::clamp(st.currentState, 0.0f, 1.0f);
        }
        return 0.0f;
    };

    auto readVec2 = [&](XrAction act, XrPath sub) -> XrVector2f {
        XrActionStateGetInfo gi{ XR_TYPE_ACTION_STATE_GET_INFO };
        gi.action = act;
        gi.subactionPath = sub;
        XrActionStateVector2f st{ XR_TYPE_ACTION_STATE_VECTOR2F };
        if (XR_SUCCEEDED(m_xrGetActionStateVector2f(m_session, &gi, &st)) && st.isActive) {
            return st.currentState;
        }
        return { 0.0f, 0.0f };
    };

    auto readBool = [&](XrAction act, XrPath sub) -> bool {
        XrActionStateGetInfo gi{ XR_TYPE_ACTION_STATE_GET_INFO };
        gi.action = act;
        gi.subactionPath = sub;
        XrActionStateBoolean st{ XR_TYPE_ACTION_STATE_BOOLEAN };
        if (XR_SUCCEEDED(m_xrGetActionStateBoolean(m_session, &gi, &st)) && st.isActive) {
            return (st.currentState == XR_TRUE);
        }
        return false;
    };

    float trigL = readFloat(m_actTrigger, m_handPaths[0]);
    float trigR = readFloat(m_actTrigger, m_handPaths[1]);
    float gripL = readFloat(m_actGrip,    m_handPaths[0]);
    float gripR = readFloat(m_actGrip,    m_handPaths[1]);
    XrVector2f stickL = readVec2(m_actThumbstick, m_handPaths[0]);
    XrVector2f stickR = readVec2(m_actThumbstick, m_handPaths[1]);
    bool clickL = readBool(m_actThumbstickClick, m_handPaths[0]);
    bool clickR = readBool(m_actThumbstickClick, m_handPaths[1]);
    bool btnA   = readBool(m_actBtnA, XR_NULL_PATH);
    bool btnB   = readBool(m_actBtnB, XR_NULL_PATH);
    bool btnX   = readBool(m_actBtnX, XR_NULL_PATH);
    bool btnY   = readBool(m_actBtnY, XR_NULL_PATH);
    bool btnMenu= readBool(m_actBtnMenu, XR_NULL_PATH);

    auto smBindUsesButton = [](const VRConfig& c, int smBtn) -> bool {
        if (smBtn <= SM_BTN_OFF || smBtn >= SM_BTN_COUNT) return false;
        return c.smBindShoot == smBtn || c.smBindAction == smBtn || c.smBindJump == smBtn ||
               c.smBindSlot1 == smBtn || c.smBindSlot2 == smBtn ||
               c.smBindSlot3 == smBtn || c.smBindSlot4 == smBtn;
    };

    const ULONGLONG nowCtrl = GetTickCount64();
    const bool deferA = (menuCombo == VR_MENU_CTRL_BTN_A || menuCombo == VR_MENU_CTRL_HOLD_A);
    const bool deferMenu = (menuCombo == VR_MENU_CTRL_MENU_HOLD);
    if (btnA && !m_prevRawBtnA) m_tapBtnAPulseUntilMs = 0;
    if (btnMenu && !m_prevRawBtnMenu) m_tapBtnMenuPulseUntilMs = 0;

    // Check configured VR controller combo to open/close In-Game Settings Menu
    if (m_repositionMode.load(std::memory_order_relaxed) == 0) {
        bool comboHeld = false;
        ULONGLONG requiredHoldMs = 200;
        const bool smHoldLongerA = inShootMania && !quadInteractive && !settingsOpen &&
                                   smBindUsesButton(cfgCopy, SM_BTN_A);
        switch (menuCombo) {
            case VR_MENU_CTRL_BOTH_TRIGS:
                comboHeld = (trigL > 0.78f && trigR > 0.78f);
                requiredHoldMs = (inRace && !settingsOpen) ? 650 : 200;
                break;
            case VR_MENU_CTRL_Y_PLUS_B:
                comboHeld = (btnY && btnB);
                requiredHoldMs = 80;
                break;
            case VR_MENU_CTRL_X_PLUS_A:
                comboHeld = (btnX && btnA);
                requiredHoldMs = 80;
                break;
            case VR_MENU_CTRL_MENU_HOLD:
                comboHeld = btnMenu;
                requiredHoldMs = settingsOpen ? 0 : 550;
                break;
            case VR_MENU_CTRL_BOTH_GRIPS:
                comboHeld = (gripL > 0.75f && gripR > 0.75f);
                requiredHoldMs = 250;
                break;
            case VR_MENU_CTRL_BTN_A:
                comboHeld = btnA;
                requiredHoldMs = settingsOpen ? 0 : (smHoldLongerA ? 650 : 350);
                break;
            case VR_MENU_CTRL_HOLD_A:
                comboHeld = btnA;
                requiredHoldMs = settingsOpen ? 0 : (smHoldLongerA ? 650 : 600);
                break;
            default:
                comboHeld = false;
                break;
        }
        if (comboHeld) {
            if (m_menuComboDownMs == 0) {
                m_menuComboDownMs = nowCtrl;
            }
            if (!m_menuComboLatched && (nowCtrl - m_menuComboDownMs) >= requiredHoldMs) {
                m_menuComboLatched = true;
                if (deferA) {
                    m_btnAConsumedByMenu = true;
                    m_tapBtnAPulseUntilMs = 0;
                }
                if (deferMenu) {
                    m_btnMenuConsumedByMenu = true;
                    m_tapBtnMenuPulseUntilMs = 0;
                }
                const bool opened = VRSettingsUI::Get().ToggleOpen();
                settingsOpen = opened;
                if (opened) {
                    AnchorSettingsQuadToHead();
                    ReleaseAllEditorInputs();
                    ReleaseLaserMouseIfHeld();
                } else {
                    VRSettingsUI::Get().ClearVRPointer();
                    m_editorTriggerLatch[0] = true;
                    m_editorTriggerLatch[1] = true;
                    m_laserTriggerLatch[0] = true;
                    m_laserTriggerLatch[1] = true;
                    m_editorClickBlockUntilMs = (std::max)(m_editorClickBlockUntilMs, nowCtrl + 250);
                }
                m_settingsTriggerLatch[0] = (trigL > 0.40f);
                m_settingsTriggerLatch[1] = (trigR > 0.40f);
                TriggerHapticPulse(0, 0.45f, 30);
                TriggerHapticPulse(1, 0.45f, 30);
                LOG("VR Controller Combo (%d): Settings Menu -> %s", menuCombo, opened ? "OPEN" : "CLOSED");
            }
        } else {
            m_menuComboDownMs = 0;
            m_menuComboLatched = false;
        }
    } else {
        m_menuComboDownMs = 0;
        m_menuComboLatched = false;
    }

    if (settingsOpen && m_repositionMode.load(std::memory_order_relaxed) != 0) {
        StartRepositionMode(0);
    }

    // Locate 3D controller poses FIRST so Air Wheel & Grab-to-Place use fresh poses
    const float trigs[2]      = { trigL, trigR };
    const float grips[2]      = { gripL, gripR };
    const XrVector2f sticks[2]= { stickL, stickR };
    const bool primBtns[2]    = { btnX, btnA };
    const bool secBtns[2]     = { btnY, btnB };
    const XrSpaceLocationFlags needPoseFlags =
        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;

    const int effCtrlProf = (cfgCopy.controllerProfile != VR_CTRL_PROF_AUTO)
        ? std::clamp(cfgCopy.controllerProfile, 1, VR_CTRL_PROF_COUNT - 1)
        : m_detectedCtrlProfile;
    float profR = 0.94f, profG = 0.95f, profB = 0.97f;
    switch (effCtrlProf) {
        case VR_CTRL_PROF_PICO:        profR = 1.00f; profG = 1.00f; profB = 1.00f; break;
        case VR_CTRL_PROF_VALVE_INDEX: profR = 0.26f; profG = 0.28f; profB = 0.32f; break;
        case VR_CTRL_PROF_HTC_VIVE:    profR = 0.22f; profG = 0.23f; profB = 0.25f; break;
        case VR_CTRL_PROF_WMR_REVERB:  profR = 0.42f; profG = 0.46f; profB = 0.52f; break;
        default:                       profR = 0.94f; profG = 0.95f; profB = 0.97f; break;
    }

    for (int h = 0; h < 2; ++h) {
        VRControllerHandVisual& vis = m_ctrlVisuals[h];
        vis = {};
        vis.trigger = trigs[h];
        vis.grip = grips[h];
        vis.stickX = sticks[h].x;
        vis.stickY = sticks[h].y;
        vis.btnPrimary = primBtns[h];
        vis.btnSecondary = secBtns[h];
        vis.btnMenu = (h == 0) ? btnMenu : false;
        vis.shellTintR = profR;
        vis.shellTintG = profG;
        vis.shellTintB = profB;

        if (m_frameState.predictedDisplayTime != 0 && m_localSpace != XR_NULL_HANDLE) {
            if (m_aimSpace[h] != XR_NULL_HANDLE) {
                XrSpaceLocation aimLoc{ XR_TYPE_SPACE_LOCATION };
                if (XR_SUCCEEDED(m_xrLocateSpace(m_aimSpace[h], m_localSpace, m_frameState.predictedDisplayTime, &aimLoc)) &&
                    (aimLoc.locationFlags & needPoseFlags) == needPoseFlags) {
                    vis.aimValid = true;
                    vis.aimPose = aimLoc.pose;
                }
            }
            if (m_gripSpace[h] != XR_NULL_HANDLE) {
                XrSpaceLocation gripLoc{ XR_TYPE_SPACE_LOCATION };
                if (XR_SUCCEEDED(m_xrLocateSpace(m_gripSpace[h], m_localSpace, m_frameState.predictedDisplayTime, &gripLoc)) &&
                    (gripLoc.locationFlags & needPoseFlags) == needPoseFlags) {
                    vis.valid = true;
                    vis.gripPose = gripLoc.pose;
                }
            }
            if (!vis.valid && vis.aimValid) {
                vis.valid = true;
                vis.gripPose = vis.aimPose;
            }
        }
    }

    {
        XrVector3f hPos{ 0.0f, 0.0f, 0.0f };
        XrQuaternionf hQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
        XrVector3f rPos{ 0.0f, 0.0f, 0.0f };
        float rYaw = 0.0f;
        bool validHmd = false;
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            validHmd = m_hasValidPose;
            hPos = m_headPos;
            hQuat = m_headQuat;
            rPos = m_recenterPos;
            rYaw = m_recenterYaw;
        }
        if (validHmd) {
            ShootManiaBodyPoses bp{};
            bp.valid = true;
            bp.hasHmd = true;
            bp.hmdPoseLocal = { hQuat, hPos };
            bp.recenterPosLocal = rPos;
            bp.recenterYawRad = rYaw;
            if (m_ctrlVisuals[0].aimValid || m_ctrlVisuals[0].valid) {
                bp.hasLeftHand = true;
                bp.leftAimPoseLocal = m_ctrlVisuals[0].aimValid ? m_ctrlVisuals[0].aimPose : m_ctrlVisuals[0].gripPose;
            }
            if (m_ctrlVisuals[1].aimValid || m_ctrlVisuals[1].valid) {
                bp.hasRightHand = true;
                bp.rightAimPoseLocal = m_ctrlVisuals[1].aimValid ? m_ctrlVisuals[1].aimPose : m_ctrlVisuals[1].gripPose;
            }
            std::lock_guard<std::mutex> smLock(m_smMutex);
            m_smBodyPoses = bp;
        }
    }

    PollNonVrDriveInputs(inRace && !quadInteractive, settingsOpen);

    auto evalCtrlBtn = [&](int bind) -> bool {
        switch (bind) {
            case VR_CTRL_BTN_L3:    return clickL;
            case VR_CTRL_BTN_R3:    return clickR;
            case VR_CTRL_BTN_Y:     return btnY;
            case VR_CTRL_BTN_X:     return btnX;
            case VR_CTRL_BTN_A:     return btnA;
            case VR_CTRL_BTN_B:     return btnB;
            case VR_CTRL_BTN_LGRIP: return gripL > 0.70f;
            case VR_CTRL_BTN_RGRIP: return gripR > 0.70f;
            default:                return false;
        }
    };
    auto hapticHandForBind = [](int bind, int fallback) -> int {
        switch (bind) {
            case VR_CTRL_BTN_L3:
            case VR_CTRL_BTN_X:
            case VR_CTRL_BTN_Y:
            case VR_CTRL_BTN_LGRIP:
                return 0;
            case VR_CTRL_BTN_R3:
            case VR_CTRL_BTN_A:
            case VR_CTRL_BTN_B:
            case VR_CTRL_BTN_RGRIP:
                return 1;
            default:
                return fallback;
        }
    };

    VRControllerInput nextIn{};
    if (settingsOpen) {
        {
            std::lock_guard<std::mutex> lock(m_smMutex);
            m_smInput = {};
            m_smSnapTurnLatch = false;
            m_smLastTurnQpc = 0;
        }
        m_wheelVisual.visible = false;
        m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
        m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
        m_peekHudHeld = false;
        nextIn.active = false;
        nextIn.inRace = false;
        nextIn.suppressXInput = true;
        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            m_ctrlInput = nextIn;
        }
        m_lastTrigL = trigL;
        m_lastTrigR = trigR;
        UpdateSettingsMenuVRPointer(trigL, trigR, ApplyDeadzone(stickR.y, deadzone));
        if (!btnA) m_btnAConsumedByMenu = false;
        if (!btnMenu) m_btnMenuConsumedByMenu = false;
        m_prevRawBtnA = btnA;
        m_prevRawBtnMenu = btnMenu;
        return;
    }

    const int curRepos = m_repositionMode.load(std::memory_order_acquire);
    if (curRepos != 0) {
        const bool isSmRepos   = (curRepos >= REPOS_MODE_SM_HUD_BASE && curRepos <= REPOS_MODE_SM_HUD_END);
        const bool isChatRepos = (curRepos == REPOS_MODE_CHAT);
        const bool isPtRepos   = (curRepos == REPOS_MODE_PASSTHROUGH);
        const bool validReposCtx = isPtRepos
            ? !quadInteractive
            : (isChatRepos
                ? ((inRace || inShootMania) && !quadInteractive && !inTabletop)
                : (isSmRepos
                    ? (inShootMania && !quadInteractive)
                    : (inRace && !quadInteractive && !inTabletop)));
        if (!validReposCtx) {
            StartRepositionMode(0);
        } else {
            if (isSmRepos) {
                std::lock_guard<std::mutex> lock(m_smMutex);
                m_smInput = {};
                m_smSnapTurnLatch = false;
                m_smLastTurnQpc = 0;
            }
            m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
            m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
            m_peekHudHeld = false;
            nextIn.active = false;
            nextIn.inRace = false;
            nextIn.suppressXInput = true;
            nextIn.suppressGripButtons = true;
            {
                std::lock_guard<std::mutex> lock(m_ctrlMutex);
                m_ctrlInput = nextIn;
            }
            m_lastTrigL = trigL;
            m_lastTrigR = trigR;
            UpdateRepositionControls(inRace, inShootMania, gripL > 0.55f, gripR > 0.55f, trigL, trigR,
                                     ApplyDeadzone(stickR.y, deadzone), btnX, btnB, btnMenu);
            FlushHaptics(false, false);
            if (!btnA) m_btnAConsumedByMenu = false;
            if (!btnMenu) m_btnMenuConsumedByMenu = false;
            m_prevRawBtnA = btnA;
            m_prevRawBtnMenu = btnMenu;
            return;
        }
    }

    auto evalSmBind = [&](int bind) -> bool {
        switch (bind) {
            case SM_BTN_RT:    return trigR > 0.35f;
            case SM_BTN_LT:    return trigL > 0.35f;
            case SM_BTN_RGRIP: return gripR > 0.55f;
            case SM_BTN_LGRIP: return gripL > 0.55f;
            case SM_BTN_A:     return btnA;
            case SM_BTN_B:     return btnB;
            case SM_BTN_X:     return btnX;
            case SM_BTN_Y:     return btnY;
            case SM_BTN_L3:    return clickL;
            case SM_BTN_R3:    return clickR;
            default:           return false;
        }
    };
    auto mapCtrlBtnToSmBtn = [](int ctrlBtn) -> int {
        switch (ctrlBtn) {
            case VR_CTRL_BTN_L3:    return SM_BTN_L3;
            case VR_CTRL_BTN_R3:    return SM_BTN_R3;
            case VR_CTRL_BTN_Y:     return SM_BTN_Y;
            case VR_CTRL_BTN_X:     return SM_BTN_X;
            case VR_CTRL_BTN_A:     return SM_BTN_A;
            case VR_CTRL_BTN_B:     return SM_BTN_B;
            case VR_CTRL_BTN_LGRIP: return SM_BTN_LGRIP;
            case VR_CTRL_BTN_RGRIP: return SM_BTN_RGRIP;
            default:                return SM_BTN_OFF;
        }
    };

    if (!inEditor) {
        // Configurable VR mod controller shortcuts (non-interfering with game/keyboard)
        const bool smCombatActive = inShootMania && !quadInteractive;
        const int recenterSmEquiv = mapCtrlBtnToSmBtn(ctrlBindRecenter);
        const bool suppressRecenterForSm = smCombatActive && smBindUsesButton(cfgCopy, recenterSmEquiv);
        const bool scRecenter = !suppressRecenterForSm && evalCtrlBtn(ctrlBindRecenter);
        const bool scPreset   = evalCtrlBtn(ctrlBindPreset);
        const bool scHand     = evalCtrlBtn(ctrlBindHandedness);
        const bool scPeekHud  = evalCtrlBtn(ctrlBindPeekHud);
        const bool scPtToggle = evalCtrlBtn(ctrlBindPassthrough);

        if (scRecenter && !m_prevCtrlShortcut[0]) {
            RecenterAll();
            TriggerHapticPulse(hapticHandForBind(ctrlBindRecenter, 0), 0.45f, 35);
            LOG("VR Controller Shortcut: Recentered VR pose, Menu Quad & HUD");
        }
        if (scHand && !inShootMania && !inTabletop && !m_prevCtrlShortcut[2]) {
            const char* name = ToggleCockpitHandedness();
            TriggerHapticPulse(hapticHandForBind(ctrlBindHandedness, 0), 0.50f, 40);
            LOG("VR Controller Shortcut: Cockpit <-> Default -> %s", name);
        }
        if (scPreset && !inShootMania && !inTabletop && !m_prevCtrlShortcut[1]) {
            int nextPreset = 0;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                nextPreset = (GetVRConfig().presetIndex + 1) % 5;
            }
            const char* name = ApplySeatPreset(nextPreset);
            TriggerHapticPulse(hapticHandForBind(ctrlBindPreset, 1), 0.50f, 40);
            LOG("VR Controller Shortcut: Preset -> %s", name);
        }
        if (scPtToggle && !m_prevCtrlShortcut[4]) {
            bool newPt = false;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                VRConfig& cfg = GetVRConfig();
                cfg.enableMrPassthrough = !cfg.enableMrPassthrough;
                newPt = cfg.enableMrPassthrough;
                SaveVRConfigUnlocked(cfg);
            }
            VRSettingsUI::Get().MarkDirty();
            TriggerHapticPulse(hapticHandForBind(ctrlBindPassthrough, 0), 0.40f, 30);
            LOG("VR Controller Shortcut: MR Passthrough -> %s", newPt ? "ON" : "OFF");
        }
        m_peekHudHeld = scPeekHud;
        m_prevCtrlShortcut[0] = scRecenter;
        m_prevCtrlShortcut[1] = scPreset;
        m_prevCtrlShortcut[2] = scHand;
        m_prevCtrlShortcut[3] = scPeekHud;
        m_prevCtrlShortcut[4] = scPtToggle;

        // Release-edge short tap emits a clean 90ms pulse when A / Menu is shared with VR hold toggle
        if (deferA && !btnA && m_prevRawBtnA && !m_btnAConsumedByMenu) {
            m_tapBtnAPulseUntilMs = nowCtrl + 90;
        }
        if (deferMenu && !btnMenu && m_prevRawBtnMenu && !m_btnMenuConsumedByMenu) {
            m_tapBtnMenuPulseUntilMs = nowCtrl + 90;
        }
        const bool effectiveBtnA = deferA ? (nowCtrl < m_tapBtnAPulseUntilMs) : btnA;
        const bool effectiveBtnMenu = deferMenu ? (nowCtrl < m_tapBtnMenuPulseUntilMs) : btnMenu;

        nextIn.active = true;
        nextIn.inRace = (inRace || smCombatActive) && !quadInteractive;
        nextIn.suppressXInput = (inShootMania && quadInteractive);
        nextIn.suppressRightStickDpad = smCombatActive;
        float rawSteer = ApplyDeadzone(stickL.x, deadzone);
        if (std::fabs(rawSteer) > 0.0f) {
            const float sign = (rawSteer >= 0.0f) ? 1.0f : -1.0f;
            rawSteer = sign * std::pow(std::fabs(rawSteer), std::clamp(cfgCopy.steerNonLinearity, 1.0f, 2.5f))
                            * std::clamp(cfgCopy.steerCap, 0.20f, 1.00f);
        }
        nextIn.steerX = smCombatActive ? 0.0f : rawSteer;
        nextIn.leftStickY = smCombatActive ? 0.0f : ApplyDeadzone(stickL.y, deadzone);
        nextIn.rightStickX = smCombatActive ? 0.0f : ApplyDeadzone(stickR.x, deadzone);
        nextIn.rightStickY = smCombatActive ? 0.0f : ApplyDeadzone(stickR.y, deadzone);
        nextIn.gasTrigger = trigR;
        nextIn.brakeTrigger = trigL;
        nextIn.leftGrip = gripL;
        nextIn.rightGrip = gripR;
        nextIn.btnA = effectiveBtnA;
        nextIn.btnB = btnB;
        nextIn.btnX = btnX;
        nextIn.btnY = btnY;
        nextIn.btnMenu = effectiveBtnMenu;

        if (smCombatActive) {
            ShootManiaVRInput smIn{};
            smIn.active = true;
            smIn.moveStickX = ApplyDeadzone(stickL.x, deadzone);
            smIn.moveStickY = ApplyDeadzone(stickL.y, deadzone);
            smIn.btnFire   = evalSmBind(cfgCopy.smBindShoot);
            smIn.btnAction = evalSmBind(cfgCopy.smBindAction);
            smIn.btnJump   = evalSmBind(cfgCopy.smBindJump);
            smIn.btnSlot1  = evalSmBind(cfgCopy.smBindSlot1);
            smIn.btnSlot2  = evalSmBind(cfgCopy.smBindSlot2);
            smIn.btnSlot3  = evalSmBind(cfgCopy.smBindSlot3);
            smIn.btnSlot4  = evalSmBind(cfgCopy.smBindSlot4);

            XrVector3f hPos{ 0.0f, 0.0f, 0.0f };
            XrQuaternionf hq{ 0.0f, 0.0f, 0.0f, 1.0f };
            XrVector3f rPos{ 0.0f, 0.0f, 0.0f };
            float rYaw = 0.0f;
            bool validHmd = false;
            {
                std::lock_guard<std::mutex> lock(m_poseMutex);
                validHmd = m_hasValidPose;
                hPos = m_headPos;
                hq = m_headQuat;
                rPos = m_recenterPos;
                rYaw = m_recenterYaw;
            }
            if (validHmd) {
                smIn.allowHmdPose = true;
                smIn.hmdPoseLocal = { hq, hPos };
                smIn.recenterPosLocal = rPos;
                smIn.recenterYawRad = rYaw;
                ComputeRecenteredYawPitchXR(hq, rYaw, smIn.hmdYawRad, smIn.hmdPitchRad);
            }
            if (m_ctrlVisuals[1].aimValid) {
                smIn.hasRightAimPose = true;
                smIn.rightAimPoseLocal = m_ctrlVisuals[1].aimPose;
                ComputeRecenteredYawPitchXR(m_ctrlVisuals[1].aimPose.orientation, rYaw,
                                            smIn.rightHandYawRad, smIn.rightHandPitchRad);
            }
            if (m_ctrlVisuals[1].valid) {
                smIn.hasRightGripPose = true;
                smIn.rightGripPoseLocal = m_ctrlVisuals[1].gripPose;
            }
            if (m_ctrlVisuals[0].valid || m_ctrlVisuals[0].aimValid) {
                const XrPosef& lPose = m_ctrlVisuals[0].aimValid ? m_ctrlVisuals[0].aimPose : m_ctrlVisuals[0].gripPose;
                float dummyPitch = 0.0f;
                smIn.hasLeftHandPose = true;
                smIn.hasLeftGripPose = m_ctrlVisuals[0].valid;
                smIn.leftHandPoseLocal = lPose;
                ComputeRecenteredYawPitchXR(lPose.orientation, rYaw, smIn.leftHandYawRad, dummyPitch);
            }

            constexpr float kDeg2Rad = 0.0174532925f;
            const float rx = ApplyDeadzone(stickR.x, deadzone);
            float turnDelta = 0.0f;
            LARGE_INTEGER qpcNow{};
            QueryPerformanceCounter(&qpcNow);

            std::lock_guard<std::mutex> lock(m_smMutex);
            if (cfgCopy.smTurnMode == SM_TURN_SNAP_30 || cfgCopy.smTurnMode == SM_TURN_SNAP_45) {
                const float snapRad = (cfgCopy.smTurnMode == SM_TURN_SNAP_30) ? (30.0f * kDeg2Rad) : (45.0f * kDeg2Rad);
                if (!m_smSnapTurnLatch && std::fabs(rx) > 0.65f) {
                    turnDelta = (rx > 0.0f) ? -snapRad : snapRad;
                    m_smSnapTurnLatch = true;
                    TriggerHapticPulse(1, 0.22f, 16);
                } else if (std::fabs(rx) < 0.35f) {
                    m_smSnapTurnLatch = false;
                }
            } else if (cfgCopy.smTurnMode == SM_TURN_SMOOTH) {
                m_smSnapTurnLatch = false;
                static const LONGLONG kQpcFreq = []() {
                    LARGE_INTEGER f{};
                    QueryPerformanceFrequency(&f);
                    return f.QuadPart;
                }();
                float dtTurn = 0.011f;
                if (m_smLastTurnQpc != 0 && kQpcFreq > 0) {
                    const double el = static_cast<double>(qpcNow.QuadPart - m_smLastTurnQpc) /
                                      static_cast<double>(kQpcFreq);
                    dtTurn = std::clamp(static_cast<float>(el), 0.001f, 0.05f);
                }
                if (std::fabs(rx) > 0.01f) {
                    turnDelta = -rx * (cfgCopy.smSmoothTurnSpeed * kDeg2Rad) * dtTurn;
                }
            } else {
                m_smSnapTurnLatch = false;
            }
            m_smLastTurnQpc = qpcNow.QuadPart;
            m_smInput = smIn;
            m_smPendingTurnDeltaYaw += turnDelta;
        } else {
            updateHmdOnlySmInput();
        }

        const ULONGLONG nowWheel = GetTickCount64();
        float wheelDt = 0.011f;
        if (m_lastWheelUpdateMs != 0 && nowWheel >= m_lastWheelUpdateMs) {
            wheelDt = std::clamp(static_cast<float>(nowWheel - m_lastWheelUpdateMs) / 1000.0f, 0.001f, 0.05f);
        }
        m_lastWheelUpdateMs = nowWheel;

        if (inSpectatorReplay && GameHooks::IsPhotoModeActive()) {
            const ULONGLONG nowPh = GetTickCount64();
            float dtPh = 0.011f;
            if (m_lastPhotoTickMs != 0 && nowPh >= m_lastPhotoTickMs) {
                dtPh = std::clamp(static_cast<float>(nowPh - m_lastPhotoTickMs) / 1000.0f, 0.001f, 0.05f);
            }
            m_lastPhotoTickMs = nowPh;
            const float lxPh = ApplyDeadzone(stickL.x, deadzone);
            const float lyPh = ApplyDeadzone(stickL.y, deadzone);
            const float rxPh = ApplyDeadzone(stickR.x, deadzone);
            const float ryPh = ApplyDeadzone(stickR.y, deadzone);
            const float moveSpeed = (gripL > 0.55f || gripR > 0.55f) ? 16.0f : 6.0f;
            if (std::fabs(lxPh) > 0.0f || std::fabs(lyPh) > 0.0f || std::fabs(rxPh) > 0.0f || std::fabs(ryPh) > 0.0f) {
                GameHooks::ApplyPhotoCamMove(lxPh * moveSpeed * dtPh, ryPh * moveSpeed * dtPh,
                                             lyPh * moveSpeed * dtPh, -rxPh * 1.45f * dtPh);
            }
            if (btnA && !m_prevPhotoBtnA) {
                RequestCleanPhotoCapture();
                TriggerHapticPulse(1, 0.55f, 35);
            }
            m_prevPhotoBtnA = btnA;
            if (btnB && !m_prevTabletopBtnB) {
                SendReplayPauseToggle();
                TriggerHapticPulse(1, 0.30f, 20);
            }
            m_prevTabletopBtnB = btnB;
            nextIn.active = false;
            nextIn.inRace = false;
            nextIn.suppressXInput = true;
            nextIn.suppressGripButtons = true;
        } else if (inTabletop) {
            m_prevPhotoBtnA = false;
            UpdateTabletopReplayControls(gripL > 0.55f, gripR > 0.55f,
                                         stickL.x, stickL.y, stickR.x, stickR.y,
                                         btnX, btnB, deadzone);
            nextIn.active = false;
            nextIn.inRace = false;
            nextIn.suppressXInput = true;
            nextIn.suppressGripButtons = true;
        } else {
            m_prevPhotoBtnA = false;
            if (inSpectatorReplay && cfgCopy.enableTabletopReplay) {
                if (btnB && !m_prevTabletopBtnB) {
                    TabletopCameraDelta delta{};
                    delta.toggleCockpitView = true;
                    delta.hasInput = true;
                    if (GameHooks::IsInstalled()) {
                        GameHooks::ApplyTabletopCameraDelta(delta);
                    }
                    TriggerHapticPulse(1, 0.28f, 16);
                }
                nextIn.btnB = false;
            }
            m_prevTabletopGrip[0] = m_prevTabletopGrip[1] = false;
            m_prevTabletopPinch = false;
            m_prevTabletopBtnX = false;
            m_prevTabletopBtnB = (inSpectatorReplay && cfgCopy.enableTabletopReplay) ? btnB : false;
        }

        if (inRace && !quadInteractive && !inTabletop && cfgCopy.driveSteerMode == VR_STEER_AIR_WHEEL && !cockpitRestrictedOut) {
            VehicleTelemetry tel{};
            if (GameHooks::IsInstalled()) {
                GameHooks::GetVehicleTelemetry(tel);
            }
            UpdateAirSteeringWheel(wheelDt, gripL > 0.55f, gripR > 0.55f, stickL.x, deadzone, cfgCopy, tel, nextIn.steerX);
            nextIn.suppressGripButtons = true;
        } else {
            m_wheelVisual.visible = false;
            m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
            m_airWheelPrevNear[0] = m_airWheelPrevNear[1] = false;
            m_airWheelPrevGripBtn[0] = m_airWheelPrevGripBtn[1] = false;
            m_airWheelAngleRad = 0.0f;
            m_airWheelPrevGrabCount = 0;
        }

        if (inRace && !quadInteractive && !inTabletop &&
            (m_airWheelGrabbed[0] || m_airWheelGrabbed[1] ||
             trigL > 0.10f || trigR > 0.10f ||
             std::fabs(nextIn.steerX) > 0.08f || std::fabs(nextIn.leftStickY) > 0.08f ||
             effectiveBtnA || btnB || btnX)) {
            m_lastVrDriveMs.store(GetTickCount64(), std::memory_order_relaxed);
        }

        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            m_ctrlInput = nextIn;
        }
        if (XInputHook::IsInstalled()) {
            const uint64_t lastPoll = XInputHook::GetLastSlot0PollMs();
            static ULONGLONG s_lastRescanMs = 0;
            static int s_rescanAttempts = 0;
            if (lastPoll != 0 && nowCtrl >= lastPoll && (nowCtrl - lastPoll) <= 2000) {
                s_rescanAttempts = 0;
            } else if (s_rescanAttempts < 3 && (s_lastRescanMs == 0 || (nowCtrl - s_lastRescanMs) >= 3000)) {
                HWND hwnd = m_gameHwnd.load(std::memory_order_acquire);
                if (hwnd && IsWindow(hwnd)) {
                    PostMessageW(hwnd, WM_DEVICECHANGE, 0x0007 /*DBT_DEVNODES_CHANGED*/, 0);
                    s_lastRescanMs = nowCtrl;
                    ++s_rescanAttempts;
                    LOG("Requested ManiaPlanet XInput device rescan via WM_DEVICECHANGE (attempt %d, lastPoll=%llu)",
                        s_rescanAttempts, static_cast<unsigned long long>(lastPoll));
                }
            }
        }
        m_lastTrigL = trigL;
        m_lastTrigR = trigR;
        const bool cylOkCtrl = m_extCompositionLayerCylinder && m_cylinderRuntimeOk;
        const float ctrlCurveDeg = (cylOkCtrl && !inEditor)
            ? std::clamp(cfgCopy.screenCurveDeg, 0.0f, 70.0f) : 0.0f;
        UpdateLaserPointer(quadInteractive, quadPose, quadW, quadH, trigL, trigR, ctrlCurveDeg);
        if (smCombatActive) {
            m_ctrlVisuals[0].isActivePointer = false;
            m_ctrlVisuals[0].laserMode = 0;
            m_ctrlVisuals[0].laserHit = false;
            m_ctrlVisuals[0].laserDist = 0.0f;
            if (cfgCopy.smShowAimLaser && cfgCopy.smAimMode == SM_AIM_HAND && m_ctrlVisuals[1].aimValid) {
                m_ctrlVisuals[1].isActivePointer = true;
                m_ctrlVisuals[1].laserMode = 5;
                m_ctrlVisuals[1].laserHit = false;
                m_ctrlVisuals[1].laserDist = 0.0f;
            } else {
                m_ctrlVisuals[1].isActivePointer = false;
                m_ctrlVisuals[1].laserMode = 0;
                m_ctrlVisuals[1].laserHit = false;
                m_ctrlVisuals[1].laserDist = 0.0f;
            }
        }
        FlushHaptics(inRace && !quadInteractive, smCombatActive);
    } else {
        updateHmdOnlySmInput();
        m_wheelVisual.visible = false;
        m_airWheelGrabbed[0] = m_airWheelGrabbed[1] = false;
        m_airWheelPrevNear[0] = m_airWheelPrevNear[1] = false;
        m_prevCtrlShortcut[0] = m_prevCtrlShortcut[1] = m_prevCtrlShortcut[2] = m_prevCtrlShortcut[3] = m_prevCtrlShortcut[4] = false;
        m_peekHudHeld = false;
        nextIn.active = false;
        nextIn.inRace = false;
        nextIn.suppressXInput = true;
        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            m_ctrlInput = nextIn;
        }
        m_lastTrigL = trigL;
        m_lastTrigR = trigR;
        UpdateEditorControls(edKind, hasModalMenus, quadInteractive, quadPose, quadW, quadH,
                             gripL > 0.65f, gripR > 0.65f, trigL, trigR,
                             ApplyDeadzone(stickL.x, deadzone), ApplyDeadzone(stickL.y, deadzone),
                             ApplyDeadzone(stickR.x, deadzone), ApplyDeadzone(stickR.y, deadzone),
                             btnA, btnB, btnX, btnY, btnMenu, clickL, clickR,
                             deferA, m_btnAConsumedByMenu, deferMenu, m_btnMenuConsumedByMenu);
        FlushHaptics(false, false);
    }
    if (!btnA) m_btnAConsumedByMenu = false;
    if (!btnMenu) m_btnMenuConsumedByMenu = false;
    m_prevRawBtnA = btnA;
    m_prevRawBtnMenu = btnMenu;
}

void OpenXRManager::UpdateLaserPointer(bool quadInteractive, const XrPosef& quadPose, float quadW, float quadH, float trigL, float trigR, float curveDeg) {
    m_laserHitValid = false;
    if (!quadInteractive || !m_actionsInitialized ||
        m_sessionState != XR_SESSION_STATE_FOCUSED ||
        !m_quadAnchorInitialized ||
        m_localSpace == XR_NULL_HANDLE ||
        m_frameState.predictedDisplayTime == 0 ||
        quadW <= 0.1f || quadH <= 0.1f) {
        m_hasPrevLaserUV = false;
        m_handHadHit[0] = m_handHadHit[1] = false;
        m_handHitDist[0] = m_handHitDist[1] = 0.0f;
        for (int h = 0; h < 2; ++h) {
            m_ctrlVisuals[h].isActivePointer = false;
            m_ctrlVisuals[h].laserHit = false;
            m_ctrlVisuals[h].laserDist = 0.0f;
        }
        m_activeOffQuadSinceMs = 0;
        ReleaseLaserMouseIfHeld();
        return;
    }

    const XrVector3f qCenter = quadPose.position;
    const XrVector3f qRight  = RotateVecXR(quadPose.orientation, { 1.0f, 0.0f, 0.0f });
    const XrVector3f qUp     = RotateVecXR(quadPose.orientation, { 0.0f, 1.0f, 0.0f });
    const XrVector3f qNormal = RotateVecXR(quadPose.orientation, { 0.0f, 0.0f, 1.0f });
    auto dot3 = [](const XrVector3f& a, const XrVector3f& b) -> float {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    };
    const bool useCylinderRay = (curveDeg >= 1.0f);
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float cylAngle = useCylinderRay ? std::clamp(curveDeg * kDegToRad, 0.08f, 1.40f) : 0.0f;
    const float cylRadius = useCylinderRay ? (quadW / cylAngle) : 0.0f;

    bool hitValid[2] = { false, false };
    float hitU[2] = { 0.5f, 0.5f };
    float hitV[2] = { 0.5f, 0.5f };
    float hitDist[2] = { 0.0f, 0.0f };
    float trigVal[2] = { trigL, trigR };
    for (int h = 0; h < 2; ++h) {
        if (trigVal[h] < 0.25f) {
            m_laserTriggerLatch[h] = false;
        }
    }

    for (int h = 0; h < 2; ++h) {
        if (m_aimSpace[h] == XR_NULL_HANDLE) continue;
        XrSpaceLocation loc{ XR_TYPE_SPACE_LOCATION };
        if (XR_FAILED(m_xrLocateSpace(m_aimSpace[h], m_localSpace, m_frameState.predictedDisplayTime, &loc))) {
            continue;
        }
        const XrSpaceLocationFlags needFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if ((loc.locationFlags & needFlags) != needFlags) continue;

        m_ctrlVisuals[h].aimValid = true;
        m_ctrlVisuals[h].aimPose = loc.pose;

        XrVector3f orig = loc.pose.position;
        XrVector3f dir  = RotateVecXR(loc.pose.orientation, { 0.0f, 0.0f, -1.0f });

        if (useCylinderRay) {
            const XrVector3f ocW{ orig.x - qCenter.x, orig.y - qCenter.y, orig.z - qCenter.z };
            const XrVector3f oL{ dot3(ocW, qRight), dot3(ocW, qUp), dot3(ocW, qNormal) };
            const XrVector3f dL{ dot3(dir, qRight), dot3(dir, qUp), dot3(dir, qNormal) };
            const float oz = oL.z - cylRadius;
            const float qa = dL.x * dL.x + dL.z * dL.z;
            if (qa <= 1e-6f) continue;
            const float qb = 2.0f * (oL.x * dL.x + oz * dL.z);
            const float qc = oL.x * oL.x + oz * oz - cylRadius * cylRadius;
            const float disc = qb * qb - 4.0f * qa * qc;
            if (disc < 0.0f) continue;
            const float sqrtDisc = std::sqrt(disc);
            const float inv2a = 0.5f / qa;
            const float ts[2] = { (-qb - sqrtDisc) * inv2a, (-qb + sqrtDisc) * inv2a };
            float bestT = 1e9f;
            float bestU = 0.0f, bestV = 0.0f;
            bool found = false;
            for (float tc : ts) {
                if (tc <= 0.05f || tc >= 25.0f || tc >= bestT) continue;
                const float hitX = oL.x + dL.x * tc;
                const float zRel = oz + dL.z * tc;
                if (zRel >= -1e-4f) continue;
                if ((dL.x * hitX + dL.z * zRel) <= 0.0f) continue;
                const float theta = std::atan2(hitX, -zRel);
                const float u = 0.5f + theta / cylAngle;
                const float v = 0.5f - (oL.y + dL.y * tc) / quadH;
                if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                    bestT = tc;
                    bestU = u;
                    bestV = v;
                    found = true;
                }
            }
            if (found) {
                hitValid[h] = true;
                hitU[h] = bestU;
                hitV[h] = bestV;
                hitDist[h] = bestT;
            }
        } else {
            float denom = dir.x * qNormal.x + dir.y * qNormal.y + dir.z * qNormal.z;
            if (denom >= -1e-4f) continue; // Only hit front side of quad

            XrVector3f oc{ qCenter.x - orig.x, qCenter.y - orig.y, qCenter.z - orig.z };
            float t = (oc.x * qNormal.x + oc.y * qNormal.y + oc.z * qNormal.z) / denom;
            if (t <= 0.05f || t >= 25.0f) continue;

            XrVector3f hit{ orig.x + dir.x * t, orig.y + dir.y * t, orig.z + dir.z * t };
            XrVector3f rel{ hit.x - qCenter.x, hit.y - qCenter.y, hit.z - qCenter.z };
            float localX = rel.x * qRight.x + rel.y * qRight.y + rel.z * qRight.z;
            float localY = rel.x * qUp.x    + rel.y * qUp.y    + rel.z * qUp.z;
            float u = 0.5f + localX / quadW;
            float v = 0.5f - localY / quadH;
            if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                hitValid[h] = true;
                hitU[h] = u;
                hitV[h] = v;
                hitDist[h] = t;
            }
        }
    }

    const ULONGLONG now = GetTickCount64();
    for (int h = 0; h < 2; ++h) {
        if (hitValid[h]) {
            if (!m_handHadHit[h] ||
                std::fabs(hitU[h] - m_handLastU[h]) > 0.004f ||
                std::fabs(hitV[h] - m_handLastV[h]) > 0.004f ||
                trigVal[h] > 0.35f) {
                m_handLastU[h] = hitU[h];
                m_handLastV[h] = hitV[h];
                m_handLastMoveMs[h] = now;
            }
            m_handHadHit[h] = true;
        } else {
            m_handHadHit[h] = false;
        }
    }

    if (hitValid[m_activePointerHand]) {
        m_activeOffQuadSinceMs = 0;
    } else if (m_activeOffQuadSinceMs == 0) {
        m_activeOffQuadSinceMs = now;
    }

    int other = 1 - m_activePointerHand;
    if (hitValid[other]) {
        const bool otherTriggerGrab = (trigVal[other] > 0.45f && trigVal[m_activePointerHand] < 0.30f);
        const bool otherMovingActiveIdle =
            ((now - m_handLastMoveMs[other]) < 250) &&
            ((now - m_handLastMoveMs[m_activePointerHand]) > 350);
        const bool activeGoneAndOtherReady =
            !hitValid[m_activePointerHand] &&
            (((now - m_handLastMoveMs[other]) < 1500) ||
             (m_activeOffQuadSinceMs != 0 && (now - m_activeOffQuadSinceMs) > 400));

        if (otherTriggerGrab || otherMovingActiveIdle || activeGoneAndOtherReady) {
            m_activePointerHand = other;
            m_hasPrevLaserUV = false;
            m_activeOffQuadSinceMs = 0;
            LOG("UI Laser switched to %s controller", other == 1 ? "Right" : "Left");
        }
    }

    int curHand = m_activePointerHand;
    m_handHitDist[0] = hitDist[0];
    m_handHitDist[1] = hitDist[1];
    for (int h = 0; h < 2; ++h) {
        m_ctrlVisuals[h].isActivePointer = (h == curHand);
        m_ctrlVisuals[h].laserHit = (h == curHand) && hitValid[curHand];
        m_ctrlVisuals[h].laserDist = (h == curHand && hitValid[curHand]) ? hitDist[curHand] : 0.0f;
    }

    if (!hitValid[curHand]) {
        m_hasPrevLaserUV = false;
        ReleaseLaserMouseIfHeld();
        return;
    }

    m_laserHitValid = true;
    m_laserU = hitU[curHand];
    m_laserV = hitV[curHand];

    if (!m_loggedFirstLaserHit) {
        m_loggedFirstLaserHit = true;
        LOG("UI Laser pointer active on %s controller (uv=%.3f,%.3f)",
            curHand == 1 ? "Right" : "Left", m_laserU, m_laserV);
    }

    HWND hwnd = m_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) {
        ReleaseLaserMouseIfHeld();
        return;
    }

    float tr = trigVal[curHand];
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId() && tr > 0.65f) {
        SetForegroundWindow(hwnd);
        fg = GetForegroundWindow();
        fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
    }

    if (fgPid != GetCurrentProcessId()) {
        if (!m_loggedFocusWarning) {
            m_loggedFocusWarning = true;
            LOG("UI Laser warning: ManiaPlanet window is not foreground; click blocked by Windows focus");
        }
        ReleaseLaserMouseIfHeld();
        return;
    }
    m_loggedFocusWarning = false;

    const bool clickPressEdge = !m_laserTriggerLatch[curHand] && (!m_laserMouseDown && tr > 0.65f);
    const bool movedEnough = !m_hasPrevLaserUV ||
                             std::fabs(m_laserU - m_prevLaserU) > 0.0008f ||
                             std::fabs(m_laserV - m_prevLaserV) > 0.0008f;

    if (movedEnough || clickPressEdge) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            int cw = rc.right - rc.left;
            int ch = rc.bottom - rc.top;
            if (cw > 1 && ch > 1) {
                POINT pt{
                    static_cast<LONG>(std::lround(m_laserU * static_cast<float>(cw - 1))),
                    static_cast<LONG>(std::lround(m_laserV * static_cast<float>(ch - 1)))
                };
                if (ClientToScreen(hwnd, &pt)) {
                    SetCursorPos(pt.x, pt.y);
                    m_prevLaserU = m_laserU;
                    m_prevLaserV = m_laserV;
                    m_hasPrevLaserUV = true;
                }
            }
        }
    }

    if (clickPressEdge) {
        SendMouseClickButton(true);
        m_laserMouseDown = true;
        TriggerHapticPulse(curHand, 0.35f, 18);
    } else if (m_laserMouseDown && tr < 0.45f) {
        SendMouseClickButton(false);
        m_laserMouseDown = false;
    }
}

bool OpenXRManager::BeginNextXRFrame() {
    if (!m_sessionRunning.load(std::memory_order_acquire) || m_frameActive) return false;

    m_ctrlSyncedThisFrame = false;

    LARGE_INTEGER qpcBeforeWait{};
    QueryPerformanceCounter(&qpcBeforeWait);

    XrFrameWaitInfo waitInfo{ XR_TYPE_FRAME_WAIT_INFO };
    m_frameState = { XR_TYPE_FRAME_STATE };
    XrResult res = m_xrWaitFrame(m_session, &waitInfo, &m_frameState);
    if (XR_FAILED(res)) {
        LOG("xrWaitFrame failed: %d", res);
        return false;
    }

    if (m_frameState.predictedDisplayPeriod > 1000000LL &&
        m_frameState.predictedDisplayPeriod < 100000000LL) {
        m_targetFrameMs = static_cast<float>(m_frameState.predictedDisplayPeriod) / 1000000.0f;
    }

    XrFrameBeginInfo beginInfo{ XR_TYPE_FRAME_BEGIN_INFO };
    res = m_xrBeginFrame(m_session, &beginInfo);
    if (XR_FAILED(res)) {
        LOG("xrBeginFrame failed: %d", res);
        return false;
    }

    XrViewLocateInfo locateInfo{ XR_TYPE_VIEW_LOCATE_INFO };
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = m_frameState.predictedDisplayTime;
    locateInfo.space = m_localSpace;

    float fovCropScale = 1.0f;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        fovCropScale = GetVRConfig().fovCropScale;
    }

    uint32_t viewCount = 2;
    XrViewState viewState{ XR_TYPE_VIEW_STATE };
    m_views[0] = { XR_TYPE_VIEW };
    m_views[1] = { XR_TYPE_VIEW };
    res = m_xrLocateViews(m_session, &locateInfo, &viewState, 2, &viewCount, m_views);
    if (XR_SUCCEEDED(res) && viewCount >= 2 &&
        (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        m_views[0].fov = ApplyFovCrop(m_views[0].fov, fovCropScale);
        m_views[1].fov = ApplyFovCrop(m_views[1].fov, fovCropScale);

        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_latchedViews[0] = m_views[0];
        m_latchedViews[1] = m_views[1];
        m_headPos.x = 0.5f * (m_views[0].pose.position.x + m_views[1].pose.position.x);
        m_headPos.y = 0.5f * (m_views[0].pose.position.y + m_views[1].pose.position.y);
        m_headPos.z = 0.5f * (m_views[0].pose.position.z + m_views[1].pose.position.z);
        m_headQuat = m_views[0].pose.orientation;
        m_hasValidPose = true;

        if (!m_hasRecentered) {
            m_recenterPos = m_headPos;
            m_recenterYaw = ExtractOpenXRYaw(m_headQuat);
            m_hasRecentered = true;
        }
        if (!m_quadAnchorInitialized) {
            RecenterQuadUnlocked(m_headPos, m_headQuat);
        }
    }

    {
        XrVector3f hPos{ 0.0f, 0.0f, 0.0f };
        XrQuaternionf hQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
        XrVector3f rPos{ 0.0f, 0.0f, 0.0f };
        float rYaw = 0.0f;
        bool hasHmd = false;
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            hasHmd = m_hasValidPose;
            hPos = m_headPos;
            hQuat = m_headQuat;
            rPos = m_recenterPos;
            rYaw = m_recenterYaw;
        }
        bool enableCtrl = true;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            enableCtrl = GetVRConfig().enableControllers;
        }
        ShootManiaBodyPoses bp{};
        if (hasHmd) {
            bp.valid = true;
            bp.hasHmd = true;
            bp.hmdPoseLocal = { hQuat, hPos };
            bp.recenterPosLocal = rPos;
            bp.recenterYawRad = rYaw;
            if (enableCtrl && m_actionsInitialized && m_sessionState == XR_SESSION_STATE_FOCUSED &&
                m_frameState.predictedDisplayTime != 0 && m_localSpace != XR_NULL_HANDLE) {
                const XrSpaceLocationFlags needPoseFlags =
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                auto locateHandAimOrGrip = [&](int handIdx, XrPosef& outPose) -> bool {
                    if (m_aimSpace[handIdx] != XR_NULL_HANDLE) {
                        XrSpaceLocation loc{ XR_TYPE_SPACE_LOCATION };
                        if (XR_SUCCEEDED(m_xrLocateSpace(m_aimSpace[handIdx], m_localSpace,
                                                         m_frameState.predictedDisplayTime, &loc)) &&
                            (loc.locationFlags & needPoseFlags) == needPoseFlags) {
                            outPose = loc.pose;
                            return true;
                        }
                    }
                    if (m_gripSpace[handIdx] != XR_NULL_HANDLE) {
                        XrSpaceLocation loc{ XR_TYPE_SPACE_LOCATION };
                        if (XR_SUCCEEDED(m_xrLocateSpace(m_gripSpace[handIdx], m_localSpace,
                                                         m_frameState.predictedDisplayTime, &loc)) &&
                            (loc.locationFlags & needPoseFlags) == needPoseFlags) {
                            outPose = loc.pose;
                            return true;
                        }
                    }
                    return false;
                };
                bp.hasLeftHand  = locateHandAimOrGrip(0, bp.leftAimPoseLocal);
                bp.hasRightHand = locateHandAimOrGrip(1, bp.rightAimPoseLocal);
            }
        }
        std::lock_guard<std::mutex> smLock(m_smMutex);
        m_smBodyPoses = bp;
    }

    QueryPerformanceCounter(&m_perfFrameWorkStartQpc);
    m_perfPreWaitCpuTicks = (m_perfAfterSubmitQpc.QuadPart != 0 && qpcBeforeWait.QuadPart > m_perfAfterSubmitQpc.QuadPart)
        ? (qpcBeforeWait.QuadPart - m_perfAfterSubmitQpc.QuadPart) : 0LL;

    if (m_perfStatsActive.load(std::memory_order_relaxed)) {
        BeginGpuFrameTiming();
    }

    m_frameActive = true;
    m_xrShouldRender.store(m_frameState.shouldRender != XR_FALSE, std::memory_order_release);
    m_frameActiveAtomic.store(true, std::memory_order_release);
    return true;
}

namespace {

const XrCompositionLayerBaseHeader* BuildCurvedOrFlatLayer(
    const XrCompositionLayerQuad& q,
    XrCompositionLayerCylinderKHR& cylOut,
    float curveDeg,
    bool cylinderAllowed) {
    if (cylinderAllowed && curveDeg >= 1.0f && q.size.width > 0.05f && q.size.height > 0.05f) {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
        const float centralAngle = std::clamp(curveDeg * kDegToRad, 0.08f, 1.40f);
        const float radius = q.size.width / centralAngle;
        const XrVector3f qNormal = RotateVecXR(q.pose.orientation, { 0.0f, 0.0f, 1.0f });
        cylOut = { XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
        cylOut.next = nullptr;
        cylOut.layerFlags = q.layerFlags;
        cylOut.space = q.space;
        cylOut.eyeVisibility = q.eyeVisibility;
        cylOut.subImage = q.subImage;
        cylOut.pose.orientation = q.pose.orientation;
        cylOut.pose.position = {
            q.pose.position.x + qNormal.x * radius,
            q.pose.position.y + qNormal.y * radius,
            q.pose.position.z + qNormal.z * radius
        };
        cylOut.radius = radius;
        cylOut.centralAngle = centralAngle;
        cylOut.aspectRatio = q.size.width / q.size.height;
        return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cylOut);
    }
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
}

} // namespace

void OpenXRManager::SubmitEndFrame(const XrFrameEndInfo& endInfo) {
    XrResult res = m_xrEndFrame(m_session, &endInfo);
    const XrCompositionLayerBaseHeader* const* curLayers = endInfo.layers;
    const uint32_t curCount = (endInfo.layerCount <= 24u) ? endInfo.layerCount : 24u;

    XrCompositionLayerProjectionView viewsNoDepth[2] = {};
    XrCompositionLayerProjection projNoDepth{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    const XrCompositionLayerBaseHeader* depthRetryLayers[24] = {};

    int projIdx = -1;
    if (curLayers) {
        for (uint32_t i = 0; i < curCount; ++i) {
            if (curLayers[i] && curLayers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                projIdx = static_cast<int>(i);
                break;
            }
        }
    }

    if (XR_FAILED(res) && projIdx >= 0 && curLayers[projIdx]) {
        const auto* origProj = reinterpret_cast<const XrCompositionLayerProjection*>(curLayers[projIdx]);
        if (origProj->viewCount >= 2 && origProj->views &&
            (origProj->views[0].next != nullptr || origProj->views[1].next != nullptr)) {
            viewsNoDepth[0] = origProj->views[0];
            viewsNoDepth[1] = origProj->views[1];
            viewsNoDepth[0].next = nullptr;
            viewsNoDepth[1].next = nullptr;

            projNoDepth = *origProj;
            projNoDepth.views = viewsNoDepth;

            for (uint32_t i = 0; i < curCount; ++i) {
                depthRetryLayers[i] = (static_cast<int>(i) == projIdx)
                    ? reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projNoDepth)
                    : curLayers[i];
            }

            XrFrameEndInfo retryInfo = endInfo;
            retryInfo.layerCount = curCount;
            retryInfo.layers = depthRetryLayers;

            LOG("WARNING: xrEndFrame rejected depth layer (res=%d); disabling XR depth submission and retrying", res);
            m_depthRuntimeOk = false;
            curLayers = depthRetryLayers;
            res = m_xrEndFrame(m_session, &retryInfo);
        }
    }

    if (XR_FAILED(res) && curCount > 0 && curLayers) {
        bool hasCyl = false;
        XrCompositionLayerQuad flatQuads[24];
        const XrCompositionLayerBaseHeader* flatRetryLayers[24] = {};
        for (uint32_t i = 0; i < curCount; ++i) {
            if (curLayers[i] && curLayers[i]->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                const auto* cyl = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(curLayers[i]);
                const XrVector3f qNormal = RotateVecXR(cyl->pose.orientation, { 0.0f, 0.0f, 1.0f });
                const float arcW = cyl->radius * cyl->centralAngle;
                const float arcH = (cyl->aspectRatio > 1e-4f) ? (arcW / cyl->aspectRatio) : arcW;
                flatQuads[i] = { XR_TYPE_COMPOSITION_LAYER_QUAD };
                flatQuads[i].next = nullptr;
                flatQuads[i].layerFlags = cyl->layerFlags;
                flatQuads[i].space = cyl->space;
                flatQuads[i].eyeVisibility = cyl->eyeVisibility;
                flatQuads[i].subImage = cyl->subImage;
                flatQuads[i].pose.orientation = cyl->pose.orientation;
                flatQuads[i].pose.position = {
                    cyl->pose.position.x - qNormal.x * cyl->radius,
                    cyl->pose.position.y - qNormal.y * cyl->radius,
                    cyl->pose.position.z - qNormal.z * cyl->radius
                };
                flatQuads[i].size = { arcW, arcH };
                flatRetryLayers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&flatQuads[i]);
                hasCyl = true;
            } else {
                flatRetryLayers[i] = curLayers[i];
            }
        }
        if (hasCyl) {
            XrFrameEndInfo retryInfo = endInfo;
            retryInfo.layerCount = curCount;
            retryInfo.layers = flatRetryLayers;
            LOG("WARNING: xrEndFrame rejected cylinder layer (res=%d); flattening to Quad and retrying", res);
            m_cylinderRuntimeOk = false;
            res = m_xrEndFrame(m_session, &retryInfo);
        }
    }
    if (XR_FAILED(res)) {
        if (m_endFrameFailCount == 0 || (m_endFrameFailCount % 120) == 0) {
            LOG("ERROR: xrEndFrame failed: %d (count=%u)", res, m_endFrameFailCount + 1);
        }
        ++m_endFrameFailCount;
    } else {
        m_endFrameFailCount = 0;
    }
    QueryPerformanceCounter(&m_perfAfterSubmitQpc);
    m_frameActive = false;
    m_frameActiveAtomic.store(false, std::memory_order_release);
    m_xrShouldRender.store(false, std::memory_order_release);
}

void OpenXRManager::EndXRFrameEmpty() {
    if (!m_frameActive) return;
    EndAndPollGpuFrameTiming();
    XrFrameEndInfo endInfo{ XR_TYPE_FRAME_END_INFO };
    endInfo.displayTime = m_frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = 0;
    endInfo.layers = nullptr;
    SubmitEndFrame(endInfo);
}

void OpenXRManager::QueryCursorState(bool inRace, float& outU, float& outV, bool& outVisible) {
    outU = 0.5f;
    outV = 0.5f;
    outVisible = false;

    bool showCursor = true;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        showCursor = GetVRConfig().showCursor;
    }
    if (!showCursor) return;

    HWND hwnd = m_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) {
        hwnd = GetForegroundWindow();
    }
    if (!hwnd) return;

    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0) {
        return;
    }

    POINT clientPt = ci.ptScreenPos;
    if (!ScreenToClient(hwnd, &clientPt)) return;

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return;
    int cw = rc.right - rc.left;
    int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;

    float u = static_cast<float>(clientPt.x) / static_cast<float>(cw);
    float v = static_cast<float>(clientPt.y) / static_cast<float>(ch);
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
        return;
    }

    ULONGLONG now = GetTickCount64();
    if (!m_hasLastCursorPt || ci.ptScreenPos.x != m_lastCursorPt.x || ci.ptScreenPos.y != m_lastCursorPt.y) {
        m_lastCursorPt = ci.ptScreenPos;
        m_lastCursorMoveMs = now;
        m_hasLastCursorPt = true;
    }

    if (inRace && (now - m_lastCursorMoveMs) >= 3000) {
        return;
    }

    outU = u;
    outV = v;
    outVisible = true;
}

void OpenXRManager::PollHotkeys() {
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid != GetCurrentProcessId()) return;

    KeyBind binds[HK_COUNT];
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        for (int i = 0; i < HK_COUNT; ++i) {
            binds[i] = GetVRConfig().keybinds[i];
        }
    }

    uint8_t curMods = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) curMods |= KEYMOD_CTRL;
    if (GetAsyncKeyState(VK_MENU) & 0x8000)    curMods |= KEYMOD_ALT;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)   curMods |= KEYMOD_SHIFT;

    if (VRSettingsUI::Get().IsCapturingKey() || VRSettingsUI::Get().WasKeyCaptureJustFinished()) {
        for (int i = 0; i < HK_COUNT; ++i) {
            bool down = (binds[i].vk > 0) &&
                        ((GetAsyncKeyState(binds[i].vk) & 0x8000) != 0) &&
                        (curMods == binds[i].mods);
            m_prevKeyState[i] = down;
        }
        return;
    }

    bool pressed[HK_COUNT] = {};
    for (int i = 0; i < HK_COUNT; ++i) {
        bool down = (binds[i].vk > 0) &&
                    ((GetAsyncKeyState(binds[i].vk) & 0x8000) != 0) &&
                    (curMods == binds[i].mods);
        pressed[i] = down && !m_prevKeyState[i];
        m_prevKeyState[i] = down;
    }
    g_peekHudKeyHeld.store(m_prevKeyState[HK_PEEK_HUD], std::memory_order_relaxed);
    if (pressed[HK_TAKE_PHOTO]) {
        RequestCleanPhotoCapture();
        LOG("Hotkey TakePhoto: Requested clean PNG capture");
    }

    if (pressed[HK_TOGGLE_MENU]) {
        const bool opened = VRSettingsUI::Get().ToggleOpen();
        if (opened) {
            AnchorSettingsQuadToHead();
            ReleaseAllEditorInputs();
            ReleaseLaserMouseIfHeld();
        }
        LOG("Hotkey ToggleMenu -> %s", opened ? "OPEN" : "CLOSED");
    }

    bool anyConfigChanged = false;
    const bool inSm = GameHooks::IsInstalled() && GameHooks::IsInShootMania();

    if (pressed[HK_CYCLE_RES]) {
        bool active = false;
        float newScale = 1.0f;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            VRConfig& cfg = GetVRConfig();
            if (!cfg.nativeVrResolution) {
                cfg.nativeVrResolution = true;
                cfg.vrResolutionScale = 1.00f;
                m_nativeResRuntimeOk.store(true, std::memory_order_relaxed);
            } else if (cfg.vrResolutionScale >= 0.92f && cfg.vrResolutionScale <= 1.12f) {
                cfg.vrResolutionScale = 1.25f;
            } else if (cfg.vrResolutionScale > 1.12f) {
                cfg.vrResolutionScale = 0.85f;
            } else {
                cfg.nativeVrResolution = false;
            }
            active = cfg.nativeVrResolution;
            newScale = cfg.vrResolutionScale;
            SaveVRConfigUnlocked(cfg);
            anyConfigChanged = true;
        }
        uint32_t targetW = 0, targetH = 0;
        if (active && GetDesiredRenderSize(targetW, targetH)) {
            LOG("Hotkey CycleRes: Native VR Resolution -> ON (scale=%.2f, target=%ux%u)", newScale, targetW, targetH);
        } else {
            LOG("Hotkey CycleRes: Native VR Resolution -> OFF (Desktop / 1080p)");
        }
    }
    if (!inSm && pressed[HK_TOGGLE_HANDEDNESS]) {
        const char* name = ToggleCockpitHandedness();
        anyConfigChanged = true;
        LOG("Hotkey ToggleCockpitDefault: Camera -> %s", name);
    }
    if (pressed[HK_RECENTER]) {
        RecenterAll();
        LOG("Hotkey Recenter: Recentered VR pose, Menu Quad & HUD");
    }
    if (pressed[HK_TOGGLE_QUAD]) {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        cfg.forceMode = (cfg.forceMode == VR_FORCE_QUAD) ? VR_FORCE_AUTO : VR_FORCE_QUAD;
        SaveVRConfigUnlocked(cfg);
        anyConfigChanged = true;
        LOG("Hotkey ToggleQuad: VR mode -> %s", cfg.forceMode == VR_FORCE_QUAD ? "Quad (Cinema)" : "Auto (Full 6DoF + UI Layer)");
    }
    if (!inSm && pressed[HK_CYCLE_PRESET]) {
        int nextPreset = 0;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            nextPreset = (GetVRConfig().presetIndex + 1) % 5;
        }
        const char* name = ApplySeatPreset(nextPreset);
        anyConfigChanged = true;
        LOG("Hotkey CyclePreset: Preset -> %s", name);
    }
    if (!inSm && pressed[HK_CYCLE_HORIZON]) {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        if (cfg.horizonLock < 0.25f) cfg.horizonLock = 0.35f;
        else if (cfg.horizonLock < 0.55f) cfg.horizonLock = 0.70f;
        else if (cfg.horizonLock < 0.85f) cfg.horizonLock = 1.00f;
        else cfg.horizonLock = 0.00f;
        SyncActiveProfileFromConfigUnlocked(cfg);
        SaveVRConfigUnlocked(cfg);
        anyConfigChanged = true;
        LOG("Hotkey CycleHorizon [%s]: Horizon Lock -> %.2f", cfg.activeProfileKey.c_str(), cfg.horizonLock);
    }
    if (pressed[HK_TOGGLE_HUD_LOCK]) {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        cfg.hudHeadLocked = !cfg.hudHeadLocked;
        SaveVRConfigUnlocked(cfg);
        anyConfigChanged = true;
        LOG("Hotkey ToggleHudLock: Race HUD -> %s", cfg.hudHeadLocked ? "Head-Locked (View Space)" : "Cockpit-Fixed (Local Space)");
    }

    bool adjSeat = false;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        if (pressed[HK_SEAT_LEFT])  { cfg.offsetX = std::clamp(cfg.offsetX - 0.05f, -2.5f, 2.5f); adjSeat = true; }
        if (pressed[HK_SEAT_RIGHT]) { cfg.offsetX = std::clamp(cfg.offsetX + 0.05f, -2.5f, 2.5f); adjSeat = true; }
        if (pressed[HK_SEAT_UP])    { cfg.offsetY = std::clamp(cfg.offsetY + 0.05f, -2.0f, 5.0f); adjSeat = true; }
        if (pressed[HK_SEAT_DOWN])  { cfg.offsetY = std::clamp(cfg.offsetY - 0.05f, -2.0f, 5.0f); adjSeat = true; }
        if (pressed[HK_SEAT_FWD])   { cfg.offsetZ = std::clamp(cfg.offsetZ + 0.05f, -10.0f, 5.0f); adjSeat = true; }
        if (pressed[HK_SEAT_BACK])  { cfg.offsetZ = std::clamp(cfg.offsetZ - 0.05f, -10.0f, 5.0f); adjSeat = true; }
        if (pressed[HK_SEAT_RESET]) {
            cfg.offsetX = cfg.offsetY = cfg.offsetZ = 0.0f;
            adjSeat = true;
        }
        if (adjSeat) {
            SyncActiveProfileFromConfigUnlocked(cfg);
            SaveVRConfigUnlocked(cfg);
            anyConfigChanged = true;
            if (pressed[HK_SEAT_RESET]) {
                LOG("[%s] Seat offset reset for preset=%d -> (0.00, 0.00, 0.00)",
                    cfg.activeProfileKey.c_str(), cfg.presetIndex);
            } else {
                LOG("[%s] Seat offset -> (X=%.2f, Y=%.2f, Z=%.2f)",
                    cfg.activeProfileKey.c_str(), cfg.offsetX, cfg.offsetY, cfg.offsetZ);
            }
        }
    }

    if (anyConfigChanged && VRSettingsUI::Get().IsOpen()) {
        VRSettingsUI::Get().MarkDirty();
    }
}

bool OpenXRManager::RenderControllerOverlayLayer(const XrView views[2],
                                                 XrCompositionLayerProjection& outLayer,
                                                 XrCompositionLayerProjectionView outProjViews[2],
                                                 bool hideCtrlShells) {
    if (!m_initialized.load(std::memory_order_relaxed) ||
        !m_sessionRunning.load(std::memory_order_acquire) ||
        m_localSpace == XR_NULL_HANDLE ||
        (!m_ctrlVisuals[0].valid && !m_ctrlVisuals[1].valid && !m_wheelVisual.visible)) {
        return false;
    }

    VRControllerHandVisual drawVisuals[2] = { m_ctrlVisuals[0], m_ctrlVisuals[1] };
    if (hideCtrlShells) {
        drawVisuals[0].hideShell = true;
        drawVisuals[1].hideShell = true;
    }

    const uint32_t recW = (m_viewConfigs[0].recommendedImageRectWidth >= 640u)
        ? m_viewConfigs[0].recommendedImageRectWidth : 1536u;
    const uint32_t recH = (m_viewConfigs[0].recommendedImageRectHeight >= 640u)
        ? m_viewConfigs[0].recommendedImageRectHeight : 1536u;
    const uint32_t ctrlW = std::clamp(((recW * 2u) / 3u + 15u) & ~15u, 1024u, 1536u);
    const uint32_t ctrlH = std::clamp(((recH * 2u) / 3u + 15u) & ~15u, 1024u, 1536u);

    for (int e = 0; e < 2; ++e) {
        if (views[e].fov.angleRight <= views[e].fov.angleLeft ||
            views[e].fov.angleUp    <= views[e].fov.angleDown) {
            return false;
        }
        OpenXRSwapchain& sc = m_ctrlEyeSwapchains[e];
        if (!EnsureSwapchain(sc, ctrlW, ctrlH, m_swapchainFormat)) {
            return false;
        }

        uint32_t imageIndex = 0;
        XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        if (XR_FAILED(m_xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
            return false;
        }

        XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        waitInfo.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(m_xrWaitSwapchainImage(sc.handle, &waitInfo))) {
            XrSwapchainImageReleaseInfo relInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            m_xrReleaseSwapchainImage(sc.handle, &relInfo);
            return false;
        }

        const bool rendered = m_ctrlRenderer.RenderEye(
            sc.rtvs[imageIndex], sc.width, sc.height, views[e], drawVisuals,
            m_wheelVisual.visible ? &m_wheelVisual : nullptr);

        XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        m_xrReleaseSwapchainImage(sc.handle, &releaseInfo);
        if (!rendered) {
            return false;
        }

        outProjViews[e] = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW };
        outProjViews[e].pose = views[e].pose;
        outProjViews[e].fov  = views[e].fov;
        outProjViews[e].subImage.swapchain = sc.handle;
        outProjViews[e].subImage.imageRect.offset = { 0, 0 };
        outProjViews[e].subImage.imageRect.extent = {
            static_cast<int32_t>(ctrlW),
            static_cast<int32_t>(ctrlH)
        };
    }

    outLayer = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    outLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    outLayer.space = m_localSpace;
    outLayer.viewCount = 2;
    outLayer.views = outProjViews;
    return true;
}

void OpenXRManager::OnPresent(ID3D11Texture2D* gameBackBuffer, bool& outDisableVsync) {
    outDisableVsync = false;
    GameHooks::OnFrameEnd();
    if (!m_initialized.load() || !gameBackBuffer) return;

    if (m_mockHmdMode) {
        outDisableVsync = true;
        D3D11_TEXTURE2D_DESC bbDesc{};
        gameBackBuffer->GetDesc(&bbDesc);
        if (bbDesc.Width == 0 || bbDesc.Height == 0) return;

        const bool hooksReady = GameHooks::IsInstalled();
        const bool worldRendered = m_worldRenderedThisFrame.exchange(false, std::memory_order_relaxed);
        if (worldRendered) {
            m_noWorldFrameCount = 0;
        } else if (m_noWorldFrameCount < 1000) {
            ++m_noWorldFrameCount;
        }
        const bool wantFullVR = hooksReady && (m_noWorldFrameCount <= 20);
        m_stereoOverrideActive.store(wantFullVR, std::memory_order_relaxed);

        const bool hasUI = m_uiCapturedThisFrame.exchange(false, std::memory_order_relaxed);
        const bool dualLeftReady = m_dualLeftCaptured.exchange(false, std::memory_order_acq_rel);
        m_dualLeftWorldRendered.store(false, std::memory_order_relaxed);
        const bool useDualFrame = wantFullVR && dualLeftReady &&
                                  m_dualLeftTex != nullptr &&
                                  m_dualLeftW == bbDesc.Width && m_dualLeftH == bbDesc.Height;

        ID3D11Texture2D* rightEyeTex = (hasUI && m_worldCleanTex) ? m_worldCleanTex : gameBackBuffer;
        VRAutotest::OnMockHmdPresent(m_d3d11Device, m_d3d11Context,
                                     m_dualLeftTex, rightEyeTex,
                                     useDualFrame, wantFullVR);

        UpdateMockHmdViews();
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            m_targetEye = 0;
            m_appliedEye = 0xFFFFFFFFu;
        }
        m_frameActive = true;
        m_frameActiveAtomic.store(true, std::memory_order_release);
        m_xrShouldRender.store(true, std::memory_order_release);
        m_frameState.shouldRender = XR_TRUE;
        return;
    }

    XrEventDataBuffer ev{ XR_TYPE_EVENT_DATA_BUFFER };
    while (m_xrPollEvent(m_instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            m_sessionState = sc->state;
            LOG("OpenXR SessionState -> %d", static_cast<int>(m_sessionState));
            if (m_sessionState == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo beginInfo{ XR_TYPE_SESSION_BEGIN_INFO };
                beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(m_xrBeginSession(m_session, &beginInfo))) {
                    m_sessionRunning.store(true, std::memory_order_release);
                    LOG("OpenXR Session Started!");
                }
            } else if (m_sessionState == XR_SESSION_STATE_FOCUSED) {
                RefreshDetectedControllerProfile();
            } else if (m_sessionState == XR_SESSION_STATE_STOPPING) {
                m_stereoOverrideActive.store(false);
                if (m_frameActive) EndXRFrameEmpty();
                m_xrEndSession(m_session);
                m_sessionRunning.store(false, std::memory_order_release);
                LOG("OpenXR Session Stopped.");
            } else if (m_sessionState == XR_SESSION_STATE_EXITING ||
                       m_sessionState == XR_SESSION_STATE_LOSS_PENDING) {
                Shutdown();
                return;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
            RefreshDetectedControllerProfile();
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            m_hasRecentered = false;
            m_quadAnchorInitialized = false;
            LOG("OpenXR reference space changed; auto-recentering pose & menu quad");
        }
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    }

    if (!m_sessionRunning.load(std::memory_order_acquire)) {
        m_stereoOverrideActive.store(false);
        ReleaseAllEditorInputs();
        m_editorWasActive = false;
        m_prevEditorKind = EDITOR_NONE;
        m_editorTriggerLatch[0] = m_editorTriggerLatch[1] = false;
        m_laserTriggerLatch[0] = m_laserTriggerLatch[1] = false;
        m_editorBtnLatchA = m_editorBtnLatchB = m_editorBtnLatchX = m_editorBtnLatchY = false;
        m_editorBtnLatchMenu = m_editorBtnLatchL3 = m_editorBtnLatchR3 = false;
        m_prevEditorForceFullUi = false;
        m_editorClickBlockUntilMs = 0;
        ReleaseLaserMouseIfHeld();
        {
            std::lock_guard<std::mutex> lock(m_ctrlMutex);
            m_ctrlInput = {};
        }
        return;
    }

    // Ensure Borderless Windowed when native VR resolution is active
    if (!m_loggedFullscreenExitAttempt && IsNativeVrResolutionActive()) {
        IDXGISwapChain* sc = m_gameSwapChain.load(std::memory_order_acquire);
        if (sc) {
            BOOL isFs = FALSE;
            if (SUCCEEDED(sc->GetFullscreenState(&isFs, nullptr)) && isFs) {
                m_loggedFullscreenExitAttempt = true;
                LOG("Exiting exclusive fullscreen so swapchain can resize cleanly to VR resolution");
                sc->SetFullscreenState(FALSE, nullptr);
                NotifyFullscreenBlocked();
            }
        }
    }
    EnsureBorderlessWindowFit(m_gameHwnd.load(std::memory_order_acquire));

    PollHotkeys();

    VRConfig cfgCopy;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        cfgCopy = GetVRConfig();
    }
    m_perfStatsActive.store(cfgCopy.showPerfStats, std::memory_order_relaxed);
    const int forceMode = cfgCopy.forceMode;
    const float quadWidth = cfgCopy.quadWidth;
    const float hudDistance = cfgCopy.hudDistance;
    const float hudWidth = cfgCopy.hudWidth;
    const float hudHeightOffset = cfgCopy.hudHeightOffset;
    const bool hudHeadLocked = cfgCopy.hudHeadLocked;
    const bool disableVsync = cfgCopy.disableVsync;
    const bool enableControllers = cfgCopy.enableControllers;
    const bool showControllersInMenu = cfgCopy.showControllersInMenu;
    const bool enableEditorVR = cfgCopy.enableEditorVR;

    outDisableVsync = disableVsync;

    D3D11_TEXTURE2D_DESC bbDesc{};
    gameBackBuffer->GetDesc(&bbDesc);
    if (bbDesc.Width == 0 || bbDesc.Height == 0) return;

    const bool hooksReady = GameHooks::IsInstalled();
    const bool inRace = hooksReady && GameHooks::IsInRace();
    const bool inShootMania = hooksReady && !inRace && GameHooks::IsInShootMania();
    ShootManiaLiveState smState{};
    if (inShootMania) {
        GameHooks::GetShootManiaLiveState(smState);
    }
    bool smRawCursor = false;
    if (inShootMania) {
        HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid == GetCurrentProcessId()) {
            CURSORINFO ci{};
            ci.cbSize = sizeof(ci);
            if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0) {
                smRawCursor = true;
            }
        }
    }
    const bool smUiCursorMode = inShootMania && (smState.inGameMenu || smRawCursor);
    const EditorKind edKind = (!inRace && !inShootMania && enableEditorVR && hooksReady)
        ? GameHooks::GetEditorKind() : EDITOR_NONE;
    const bool inEditor = (edKind != EDITOR_NONE);
    const bool hasModalMenus = inEditor && GameHooks::HasActiveMenus();

    const bool settingsOpen = VRSettingsUI::Get().IsOpen();
    if (settingsOpen && (!m_prevSettingsOpen || !m_settingsQuadValid)) {
        AnchorSettingsQuadToHead();
    }
    m_prevSettingsOpen = settingsOpen;
    if (settingsOpen && VRSettingsUI::Get().IsCapturingKey()) {
        VRSettingsUI::Get().PollKeyCaptureFallback();
    }

    if (hooksReady && (m_repositionMode.load(std::memory_order_relaxed) == 0)) {
        const uint32_t carModelVer = GameHooks::GetCarModelVersion();
        if ((inRace != m_prevInRaceForProfile) || (inShootMania != m_prevInSmForProfile) ||
            (carModelVer != m_lastCarModelVersion) || (++m_modePollCounter >= 15u)) {
            m_modePollCounter = 0;
            m_prevInRaceForProfile = inRace;
            m_prevInSmForProfile = inShootMania;
            m_lastCarModelVersion = carModelVer;
            char carBuf[128] = {};
            char legacyBuf[128] = {};
            if (GameHooks::GetActiveCarProfileKey(carBuf, sizeof(carBuf), legacyBuf, sizeof(legacyBuf))) {
                if (SwitchActiveModeProfile(carBuf, legacyBuf)) {
                    {
                        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                        cfgCopy = GetVRConfig();
                    }
                    VRSettingsUI::Get().MarkDirty();
                }
            }
        }
    }

    const bool worldRendered = m_worldRenderedThisFrame.exchange(false, std::memory_order_relaxed);
    if (worldRendered) {
        m_noWorldFrameCount = 0;
    } else if (m_noWorldFrameCount < 1000) {
        ++m_noWorldFrameCount;
    }

    bool wantFullVR = false;
    if (forceMode == VR_FORCE_QUAD) {
        wantFullVR = false;
    } else if (forceMode == VR_FORCE_AER) {
        wantFullVR = hooksReady;
    } else {
        wantFullVR = hooksReady && (m_noWorldFrameCount <= 20);
    }

    m_stereoOverrideActive.store(wantFullVR, std::memory_order_relaxed);

    const int reposMode = m_repositionMode.load(std::memory_order_relaxed);
    const bool cockpitRestrictedOut = cfgCopy.cockpitOnlyWheelAndHud && !IsCockpitCameraPreset(cfgCopy.presetIndex);
    const bool inTabletop = wantFullVR && inRace && hooksReady && GameHooks::IsTabletopDioramaActive();
    const bool showRearMirror = wantFullVR && inRace && !inTabletop &&
        ((cfgCopy.enableRearviewMirror && !cockpitRestrictedOut) || (reposMode == REPOS_MODE_MIRROR));
    const bool showAirWheelOverlay = wantFullVR && inRace && !inTabletop &&
        (((cfgCopy.driveSteerMode == VR_STEER_AIR_WHEEL) && !cockpitRestrictedOut) || (reposMode == REPOS_MODE_WHEEL));
    const bool showSmOrigHands = wantFullVR && inShootMania && !smUiCursorMode && !settingsOpen &&
        cfgCopy.smShowOriginalBody && smState.inFirstPerson && smState.hasCharVis;
    const bool showSmCombatCtrl = wantFullVR && inShootMania && !smUiCursorMode && !settingsOpen &&
        smState.hasCharVis &&
        (showSmOrigHands
            ? (cfgCopy.smShowAimLaser && cfgCopy.smAimMode == SM_AIM_HAND)
            : (cfgCopy.smAimMode == SM_AIM_HAND || cfgCopy.smMoveBasis == SM_MOVE_LEFT_HAND));
    const bool allowMenuCtrlOverlay =
        ((!inRace && !inShootMania) || smUiCursorMode || settingsOpen) &&
        (showControllersInMenu || settingsOpen) &&
        enableControllers && m_actionsInitialized;
    const bool allowSmCtrlOverlay =
        showSmCombatCtrl && enableControllers && m_actionsInitialized;
    const bool allowTabletopCtrlOverlay =
        inTabletop && !settingsOpen && enableControllers && m_actionsInitialized;
    const bool allowReposCtrlOverlay =
        wantFullVR && !settingsOpen && enableControllers && m_actionsInitialized &&
        ((reposMode == REPOS_MODE_PASSTHROUGH) ||
         (reposMode == REPOS_MODE_CHAT && (inRace || inShootMania) && !inTabletop) ||
         (inRace && !inTabletop && (reposMode != 0)) ||
         (inShootMania && (reposMode >= REPOS_MODE_SM_HUD_BASE && reposMode <= REPOS_MODE_SM_HUD_END)));
    const bool allowAirWheelOverlay =
        showAirWheelOverlay && ((reposMode == 0) || (enableControllers && m_actionsInitialized));
    const bool allowCtrlOverlay =
        (allowMenuCtrlOverlay || allowSmCtrlOverlay || allowTabletopCtrlOverlay ||
         allowReposCtrlOverlay || allowAirWheelOverlay) &&
        (m_sessionState == XR_SESSION_STATE_FOCUSED);

    VehicleTelemetry tel{};
    RaceHudData raceHud{};
    ShootManiaHudData smHud{};
    if (inRace && hooksReady) {
        GameHooks::GetVehicleTelemetry(tel);
        GameHooks::GetRaceHudData(raceHud);
    } else if (inShootMania && hooksReady) {
        GameHooks::GetShootManiaHudData(smHud);
    }

    if (inRace && !settingsOpen && cfgCopy.enableHapticRaceCues && raceHud.valid) {
        if (raceHud.raceState == 0 && raceHud.curRaceTimeMs < 0 && raceHud.curRaceTimeMs >= -3500) {
            const int sec = (std::max)(1, (-raceHud.curRaceTimeMs + 999) / 1000);
            if (sec <= 3 && sec != m_prevCueCountdownSec) {
                m_prevCueCountdownSec = sec;
                TriggerHapticPulse(0, 0.24f, 35);
                TriggerHapticPulse(1, 0.24f, 35);
            }
        } else if (m_prevCueRaceState == 0 && raceHud.raceState == 1 &&
                   raceHud.curRaceTimeMs >= 0 && raceHud.curRaceTimeMs < 600) {
            m_prevCueCountdownSec = -1;
            TriggerHapticPulse(0, 0.55f, 95);
            TriggerHapticPulse(1, 0.55f, 95);
        }

        if (raceHud.lastCpCrossMs != 0 && raceHud.lastCpCrossMs != m_prevCueCpCrossMs && raceHud.curCpIndex > 0) {
            m_prevCueCpCrossMs = raceHud.lastCpCrossMs;
            if (raceHud.hasSplitDelta) {
                if (raceHud.lastCpDeltaMs <= 0) {
                    TriggerHapticPulse(0, 0.42f, 42);
                    TriggerHapticPulse(1, 0.42f, 42);
                    TriggerDelayedHapticCue(0, 95, 0.42f, 45);
                    TriggerDelayedHapticCue(1, 95, 0.42f, 45);
                } else {
                    TriggerHapticPulse(0, 0.52f, 110);
                    TriggerHapticPulse(1, 0.52f, 110);
                }
            } else {
                TriggerHapticPulse(0, 0.32f, 45);
                TriggerHapticPulse(1, 0.32f, 45);
            }
        }
        m_prevCueRaceState = raceHud.raceState;
    } else if (!inRace || !raceHud.valid) {
        m_prevCueCountdownSec = -1;
        m_prevCueRaceState = -1;
        m_prevCueCpCrossMs = 0;
    }

    if (wantFullVR && inRace && !settingsOpen && cfgCopy.comfortVignette > 0) {
        static const float kVigScale[4] = { 0.0f, 0.45f, 0.72f, 1.00f };
        const float angFactor = std::clamp((tel.carAngVelMag - 0.90f) / 2.90f, 0.0f, 1.0f);
        const float airFactor = (tel.valid && tel.wheelsContact == 0 && tel.displaySpeedKmh > 120) ? 0.25f : 0.0f;
        const float targetVig = std::clamp(
            (std::max)(angFactor, airFactor) * kVigScale[std::clamp(cfgCopy.comfortVignette, 0, 3)],
            0.0f, 1.0f);
        const float alpha = (targetVig > m_vignetteAmount) ? 0.22f : 0.08f;
        m_vignetteAmount += (targetVig - m_vignetteAmount) * alpha;
        if (m_vignetteAmount < 0.005f) m_vignetteAmount = 0.0f;
    } else {
        m_vignetteAmount = 0.0f;
    }
    const float vigStrength = m_vignetteAmount;
    const float vigInner = 0.62f - 0.26f * vigStrength;
    const float vigOuter = 1.15f - 0.20f * vigStrength;

    const int activeMode = wantFullVR ? (inRace ? 2 : (inShootMania ? 4 : (inEditor ? 3 : 1))) : 0;
    {
        LARGE_INTEGER qpcNow{}, qpcFreq{};
        QueryPerformanceCounter(&qpcNow);
        QueryPerformanceFrequency(&qpcFreq);
        float rawDtSec = 0.011f;
        if (m_fadeLastQpc.QuadPart != 0 && qpcFreq.QuadPart > 0) {
            rawDtSec = static_cast<float>(
                static_cast<double>(qpcNow.QuadPart - m_fadeLastQpc.QuadPart) /
                static_cast<double>(qpcFreq.QuadPart));
        }
        m_fadeLastQpc = qpcNow;

        float curCamPos[3] = {};
        const bool curCamValid = hooksReady && GameHooks::GetLastCameraWorldPos(curCamPos);

        if (cfgCopy.comfortFadeTransitions && !settingsOpen) {
            const ULONGLONG nowFadeMs = GetTickCount64();
            auto triggerFade = [&](float target, ULONGLONG holdMs) {
                if (target > m_fadeAmount) {
                    m_fadeAmount = target;
                }
                if (nowFadeMs + holdMs > m_fadeHoldUntilMs) {
                    m_fadeHoldUntilMs = nowFadeMs + holdMs;
                }
            };

            if (rawDtSec > 0.30f) {
                triggerFade(0.90f, 120ULL);
            }
            if (m_prevFadeMode != -1 && activeMode != m_prevFadeMode) {
                triggerFade(0.85f, 100ULL);
            }
            if (inRace && raceHud.valid && m_prevFadeInRace && m_prevFadeHudValid &&
                (raceHud.nbRespawns > m_prevFadeRespawns || (raceHud.raceState == 0 && m_prevFadeRaceState != 0))) {
                triggerFade(0.78f, 60ULL);
            }
            if (wantFullVR && !inEditor && (inRace || inShootMania) && curCamValid && m_prevFadeCamValid) {
                const float dx = curCamPos[0] - m_prevFadeCamPos[0];
                const float dy = curCamPos[1] - m_prevFadeCamPos[1];
                const float dz = curCamPos[2] - m_prevFadeCamPos[2];
                const float distM = std::sqrt(dx * dx + dy * dy + dz * dz);
                const float jumpThreshold = (std::max)(18.0f, 350.0f * std::clamp(rawDtSec, 0.004f, 0.25f));
                if (distM > jumpThreshold) {
                    triggerFade(0.75f, 50ULL);
                }
            }

            if (nowFadeMs >= m_fadeHoldUntilMs) {
                const float stepDt = std::clamp(rawDtSec, 0.001f, 0.05f);
                m_fadeAmount = (std::max)(0.0f, m_fadeAmount - stepDt * 3.2f);
            }
        } else {
            m_fadeAmount = 0.0f;
            m_fadeHoldUntilMs = 0ULL;
        }

        m_prevFadeMode = activeMode;
        m_prevFadeInRace = inRace;
        m_prevFadeHudValid = inRace && raceHud.valid;
        m_prevFadeRespawns = raceHud.valid ? raceHud.nbRespawns : 0;
        m_prevFadeRaceState = raceHud.valid ? raceHud.raceState : -1;
        m_prevFadeCamValid = curCamValid;
        if (curCamValid) {
            m_prevFadeCamPos[0] = curCamPos[0];
            m_prevFadeCamPos[1] = curCamPos[1];
            m_prevFadeCamPos[2] = curCamPos[2];
        }
    }
    const float fadeBlack = m_fadeAmount;

    if (activeMode != m_lastLoggedVrMode) {
        m_lastLoggedVrMode = activeMode;
        LOG("VR mode -> %s (forceMode=%d, inRace=%d, inSM=%d, inEditor=%d kind=%d, noWorld=%u, bb=%ux%u)",
            activeMode == 2 ? "Race 6DoF Stereo + HUD Quad" :
            (activeMode == 4 ? "ShootMania 6DoF Stereo + Combat/UI Quad" :
            (activeMode == 3 ? "Editor 6DoF Stereo + Dual-Mode UI/3D" :
            (activeMode == 1 ? "Menu 3D Stereo + UI Quad" : "Fallback Cinema Quad"))),
            forceMode, inRace ? 1 : 0, inShootMania ? 1 : 0, inEditor ? 1 : 0, static_cast<int>(edKind),
            m_noWorldFrameCount, bbDesc.Width, bbDesc.Height);
    }
    if (cfgCopy.stereoMethod != m_lastLoggedStereoMethod) {
        m_lastLoggedStereoMethod = cfgCopy.stereoMethod;
        LOG("VR Stereo Method -> %s",
            (cfgCopy.stereoMethod == VR_STEREO_DUAL_EYE)
                ? (GameHooks::IsDualEyeHookReady() ? "Simultaneous Dual-Eye (Same-Frame L+R)" : "Dual-Eye requested (AER fallback)")
                : "Alternate Eye Rendering (AER)");
    }

    float aspect = static_cast<float>(bbDesc.Width) / static_cast<float>(bbDesc.Height);
    float qw = std::clamp(quadWidth, 0.6f, 8.0f);
    float qh = qw / aspect;

    float cursorU = 0.5f, cursorV = 0.5f;
    bool cursorVisible = false;
    QueryCursorState(inRace || (inShootMania && !smUiCursorMode), cursorU, cursorV, cursorVisible);

    const bool hasUI = m_uiCapturedThisFrame.exchange(false, std::memory_order_relaxed);

    // ------------------------------------------------------------------------
    // MODE 0: Opaque Cinema Quad Fallback (Splash / No 3D World / Forced F9)
    // ------------------------------------------------------------------------
    if (!wantFullVR) {
        m_dualLeftCaptured.store(false, std::memory_order_relaxed);
        m_dualLeftWorldRendered.store(false, std::memory_order_relaxed);
        m_dualLeftDepthValid.store(false, std::memory_order_relaxed);
        if (m_frameActive) {
            EndXRFrameEmpty();
            m_aerCaptured[0] = m_aerCaptured[1] = false;
            m_aerDepthCaptured[0] = m_aerDepthCaptured[1] = false;
            m_aerStaleCount = 0;
            m_aerHadUI = false;
        }

        if (!BeginNextXRFrame()) return;

        if (!m_ctrlSyncedThisFrame) {
            UpdateControllers(inRace, inShootMania, true, m_quadAnchorPose, qw, qh);
            m_ctrlSyncedThisFrame = true;
        }

        if (!EnsureSwapchain(m_quadSwapchain, bbDesc.Width, bbDesc.Height, m_swapchainFormat)) {
            EndXRFrameEmpty();
            return;
        }

        const bool cylinderAllowed = m_extCompositionLayerCylinder && m_cylinderRuntimeOk;
        const float effCurveDeg = cylinderAllowed ? std::clamp(cfgCopy.screenCurveDeg, 0.0f, 70.0f) : 0.0f;
        XrCompositionLayerQuad quadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerCylinderKHR quadCylLayer{ XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
        XrCompositionLayerQuad settingsQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad perfQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerProjection ctrlProjLayer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        XrCompositionLayerProjectionView ctrlProjViews[2] = {};
        const XrCompositionLayerBaseHeader* layers[6] = {};
        uint32_t layerCount = 0;

        const bool effCursorVis = !settingsOpen && (cursorVisible || m_laserHitValid);
        const float effCursorU = m_laserHitValid ? m_laserU : cursorU;
        const float effCursorV = m_laserHitValid ? m_laserV : cursorV;

        if (m_frameState.shouldRender && EnsureCopyTexture(bbDesc)) {
            if (bbDesc.SampleDesc.Count > 1) {
                m_d3d11Context->ResolveSubresource(m_copyTex, 0, gameBackBuffer, 0, bbDesc.Format);
            } else {
                m_d3d11Context->CopyResource(m_copyTex, gameBackBuffer);
            }
            if (BlitUIQuadToSwapchain(m_quadSwapchain, m_copySRV, bbDesc.Width, bbDesc.Height,
                                      effCursorU, effCursorV, effCursorVis, true, m_laserHitValid,
                                      0.0f, 0.0f, 1.0f, 1.0f, false, false, false, fadeBlack, 1.0f)) {
                quadLayer.layerFlags = 0;
                quadLayer.space = m_localSpace;
                quadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quadLayer.subImage.swapchain = m_quadSwapchain.handle;
                quadLayer.subImage.imageRect.offset = { 0, 0 };
                quadLayer.subImage.imageRect.extent = {
                    static_cast<int32_t>(m_quadSwapchain.width),
                    static_cast<int32_t>(m_quadSwapchain.height)
                };
                quadLayer.pose = m_quadAnchorPose;
                quadLayer.size = { qw, qh };
                const XrCompositionLayerBaseHeader* screenLayer =
                    BuildCurvedOrFlatLayer(quadLayer, quadCylLayer, effCurveDeg, cylinderAllowed);
                if (screenLayer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR && !m_loggedFirstCylinder) {
                    m_loggedFirstCylinder = true;
                    LOG("OpenXR Curved Cylinder Screen active (angle=%.1f deg, radius=%.2fm)", effCurveDeg, quadCylLayer.radius);
                }
                layers[layerCount++] = screenLayer;
            }

            if (settingsOpen && m_settingsQuadValid &&
                EnsureSwapchain(m_settingsSwapchain, VRSettingsUI::kWidth, VRSettingsUI::kHeight, m_swapchainFormat)) {
                uint32_t sImgIdx = 0;
                XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_settingsSwapchain.handle, &acq, &sImgIdx))) {
                    XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                    wt.timeout = XR_INFINITE_DURATION;
                    bool renderedSettings = false;
                    if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_settingsSwapchain.handle, &wt))) {
                        renderedSettings = VRSettingsUI::Get().RenderToRTV(
                            m_settingsSwapchain.rtvs[sImgIdx], VRSettingsUI::kWidth, VRSettingsUI::kHeight,
                            IsSrgbFormat(m_swapchainFormat));
                    }
                    XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                    m_xrReleaseSwapchainImage(m_settingsSwapchain.handle, &rel);
                    if (renderedSettings) {
                        constexpr float kPanelW = 1.22f;
                        constexpr float kPanelH = kPanelW * (static_cast<float>(VRSettingsUI::kHeight) / static_cast<float>(VRSettingsUI::kWidth));
                        settingsQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        settingsQuadLayer.space = m_localSpace;
                        settingsQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        settingsQuadLayer.subImage.swapchain = m_settingsSwapchain.handle;
                        settingsQuadLayer.subImage.imageRect.offset = { 0, 0 };
                        settingsQuadLayer.subImage.imageRect.extent = {
                            static_cast<int32_t>(VRSettingsUI::kWidth),
                            static_cast<int32_t>(VRSettingsUI::kHeight)
                        };
                        settingsQuadLayer.pose = m_settingsQuadPose;
                        settingsQuadLayer.size = { kPanelW, kPanelH };
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&settingsQuadLayer);
                    }
                }
            }
        }

        EndAndPollGpuFrameTiming();
        UpdatePerfTimingsOnSubmit();
        if (cfgCopy.showPerfStats && m_frameState.shouldRender && layerCount < 5) {
            const VRPerfMetrics perfMetrics = BuildPerfMetrics(cfgCopy);
            const bool ruPerf = IsRussianUiEffective(cfgCopy.uiLanguage);
            if (BuildPerfMonitorQuadLayer(perfMetrics, ruPerf, perfQuadLayer)) {
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&perfQuadLayer);
            }
        }

        if (m_frameState.shouldRender && allowCtrlOverlay && layerCount < 6) {
            XrView latched[2] = {};
            bool havePose = false;
            {
                std::lock_guard<std::mutex> lock(m_poseMutex);
                havePose = m_hasValidPose;
                latched[0] = m_latchedViews[0];
                latched[1] = m_latchedViews[1];
            }
            if (havePose && RenderControllerOverlayLayer(latched, ctrlProjLayer, ctrlProjViews)) {
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ctrlProjLayer);
            }
        }

        if (settingsOpen && !cfgCopy.hideMenuOnMirror) {
            VRSettingsUI::Get().RenderToBackBuffer(gameBackBuffer);
        }

        XrFrameEndInfo endInfo{ XR_TYPE_FRAME_END_INFO };
        endInfo.displayTime = m_frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = layerCount;
        endInfo.layers = layers;
        SubmitEndFrame(endInfo);
        return;
    }

    // ------------------------------------------------------------------------
    // MODE 1 & 2: Full 6DoF 3D Stereo Projection + Separated Transparent UI Quad
    // ------------------------------------------------------------------------
    uint32_t eyeW = bbDesc.Width;
    uint32_t eyeH = bbDesc.Height;
    ComputeEyeSwapchainSize(bbDesc.Width, bbDesc.Height, cfgCopy.vrUpscalerMode, eyeW, eyeH);
    const bool wantDepth = cfgCopy.enableXrDepthSubmit && IsDepthLayerSupported();

    if (m_frameActive &&
        (m_eyeSwapchains[0].width != eyeW || m_eyeSwapchains[0].height != eyeH)) {
        EndXRFrameEmpty();
        m_aerCaptured[0] = m_aerCaptured[1] = false;
        m_aerDepthCaptured[0] = m_aerDepthCaptured[1] = false;
        m_aerStaleCount = 0;
        m_aerHadUI = false;
    }

    if (!EnsureSwapchain(m_eyeSwapchains[0], eyeW, eyeH, m_swapchainFormat) ||
        !EnsureSwapchain(m_eyeSwapchains[1], eyeW, eyeH, m_swapchainFormat)) {
        if (m_frameActive) EndXRFrameEmpty();
        return;
    }

    bool haveDepthSwapchains = false;
    if (wantDepth) {
        haveDepthSwapchains =
            EnsureDepthSwapchain(m_depthSwapchains[0], eyeW, eyeH, m_depthSwapchainFormat) &&
            EnsureDepthSwapchain(m_depthSwapchains[1], eyeW, eyeH, m_depthSwapchainFormat);
    }

    if (!m_frameActive) {
        if (!BeginNextXRFrame()) return;
        {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            m_targetEye = 0;
            m_appliedEye = 0xFFFFFFFFu;
        }
        m_aerCaptured[0] = m_aerCaptured[1] = false;
        m_aerDepthCaptured[0] = m_aerDepthCaptured[1] = false;
        m_aerStaleCount = 0;
        m_aerHadUI = false;
    }

    if (inShootMania && smUiCursorMode) {
        if (!m_smUiQuadAnchored) {
            XrVector3f hp{};
            XrQuaternionf q{ 0.0f, 0.0f, 0.0f, 1.0f };
            bool hasPose = false;
            {
                std::lock_guard<std::mutex> lock(m_poseMutex);
                hasPose = m_hasValidPose;
                hp = m_headPos;
                q = m_headQuat;
            }
            if (hasPose) {
                float fwdX = -2.0f * (q.x * q.z + q.w * q.y);
                float fwdZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
                float len = std::sqrt(fwdX * fwdX + fwdZ * fwdZ);
                if (len < 1e-4f) {
                    fwdX = 0.0f;
                    fwdZ = -1.0f;
                } else {
                    fwdX /= len;
                    fwdZ /= len;
                }
                const float yaw = std::atan2(-fwdX, -fwdZ);
                const float dist = std::clamp(cfgCopy.quadDistance, 0.8f, 6.0f);
                const float heightOff = std::clamp(cfgCopy.quadHeightOffset, -1.5f, 1.5f);
                m_smUiQuadPose.orientation = { 0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw) };
                m_smUiQuadPose.position = { hp.x + fwdX * dist, hp.y + heightOff, hp.z + fwdZ * dist };
                m_smUiQuadAnchored = true;
                if (!m_quadAnchorInitialized) {
                    m_quadAnchorPose = m_smUiQuadPose;
                    m_quadAnchorInitialized = true;
                }
            }
        }
    } else {
        m_smUiQuadAnchored = false;
    }

    XrPosef menuQuadPose = m_quadAnchorPose;
    float menuQuadW = qw;
    float menuQuadH = qh;
    if (inEditor) {
        ComputeEditorQuadGeometry(qw, qh, menuQuadPose, menuQuadW, menuQuadH);
    } else if (inShootMania && smUiCursorMode && m_smUiQuadAnchored) {
        menuQuadPose = m_smUiQuadPose;
        menuQuadW = qw;
        menuQuadH = qh;
    } else if (!inRace && !inShootMania) {
        ComputeMenuQuadGeometry(qw, qh, menuQuadPose, menuQuadW, menuQuadH);
    }

    const bool quadInteractive = (!inRace && !inShootMania) || (inShootMania && smUiCursorMode) || settingsOpen;
    if (!m_ctrlSyncedThisFrame) {
        UpdateControllers(inRace, inShootMania, quadInteractive, menuQuadPose, menuQuadW, menuQuadH);
        m_ctrlSyncedThisFrame = true;
    }

    const bool dualLeftReady = m_dualLeftCaptured.exchange(false, std::memory_order_acq_rel);
    m_dualLeftWorldRendered.store(false, std::memory_order_relaxed);
    const bool useDualFrame = dualLeftReady &&
                              (cfgCopy.stereoMethod == VR_STEREO_DUAL_EYE) &&
                              m_dualLeftSRV != nullptr &&
                              m_dualLeftW == bbDesc.Width && m_dualLeftH == bbDesc.Height;

    uint32_t eye = 0;
    XrView currentView{};
    XrView leftViewDual{};
    {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        if (useDualFrame) {
            eye = 1u;
            currentView = m_latchedViews[1];
            leftViewDual = m_dualLeftView;
        } else {
            if (m_appliedEye <= 1) {
                eye = m_appliedEye;
            } else {
                eye = (m_targetEye <= 1) ? m_targetEye : 0;
            }
            currentView = m_latchedViews[eye];
        }
        m_appliedEye = 0xFFFFFFFFu;
    }

    ID3D11ShaderResourceView* worldEyeSRV = nullptr;
    if (m_frameState.shouldRender) {
        if ((cfgCopy.desktopMirrorMode == VR_MIRROR_STABILIZED ||
             cfgCopy.desktopMirrorMode == VR_MIRROR_CINEMA ||
             cfgCopy.desktopMirrorMode == VR_MIRROR_SINGLE_EYE) &&
            (useDualFrame || eye == 1u || !m_mirrorHasFrame) &&
            EnsureMirrorTexture(bbDesc, m_ovBbFmt)) {
            if (bbDesc.SampleDesc.Count > 1) {
                m_d3d11Context->ResolveSubresource(m_mirrorTex, 0, gameBackBuffer, 0, bbDesc.Format);
            } else {
                m_d3d11Context->CopyResource(m_mirrorTex, gameBackBuffer);
            }
            m_mirrorEyeQuat = currentView.pose.orientation;
            m_mirrorEyeFov = currentView.fov;
            m_mirrorHasFrame = true;
        }

        if (hasUI && m_worldCleanSRV) {
            worldEyeSRV = m_worldCleanSRV;
        } else if (EnsureCopyTexture(bbDesc)) {
            if (bbDesc.SampleDesc.Count > 1) {
                m_d3d11Context->ResolveSubresource(m_copyTex, 0, gameBackBuffer, 0, bbDesc.Format);
            } else {
                m_d3d11Context->CopyResource(m_copyTex, gameBackBuffer);
            }
            worldEyeSRV = m_copySRV;
        }

        const bool wantPt = cfgCopy.enableMrPassthrough &&
                            (!cfgCopy.mrPassthroughCockpitOnly || IsCockpitCameraPreset(cfgCopy.presetIndex) || reposMode == REPOS_MODE_PASSTHROUGH) &&
                            !inTabletop && (inRace || reposMode == REPOS_MODE_PASSTHROUGH);
        const bool fbPtActive = wantPt && EnsurePassthroughState(true);
        const bool alphaPtActive = wantPt && !fbPtActive && m_supportsAlphaBlend;
        if (!wantPt) {
            EnsurePassthroughState(false);
        }
        const bool maskPtEyes = fbPtActive || alphaPtActive || (reposMode == REPOS_MODE_PASSTHROUGH);
        VRConfig ptMaskCfg = cfgCopy;
        if (!fbPtActive && !alphaPtActive) {
            ptMaskCfg.mrPassthroughOpacity = 0.0f;
        }

        if (m_photoCapturePending.exchange(false, std::memory_order_acq_rel) && worldEyeSRV) {
            CaptureCleanPhotoPng(worldEyeSRV, bbDesc.Width, bbDesc.Height, bbDesc.Format);
        }

        if (useDualFrame) {
            m_aerCaptured[0] = false;
            m_aerCaptured[1] = false;
            m_aerDepthCaptured[0] = false;
            m_aerDepthCaptured[1] = false;
            m_aerStaleCount = 0;
            if (m_dualLeftSRV && BlitSRVToSwapchain(m_eyeSwapchains[0], m_dualLeftSRV, 0.0f, 0.0f, 1.0f, 1.0f,
                                                     vigStrength, vigInner, vigOuter,
                                                     cfgCopy.casSharpening, bbDesc.Width, bbDesc.Height, fadeBlack,
                                                     cfgCopy.vrUpscalerMode,
                                                     maskPtEyes, 0, &leftViewDual, &ptMaskCfg, reposMode == REPOS_MODE_PASSTHROUGH)) {
                m_aerViews[0] = leftViewDual;
                m_aerCaptured[0] = true;
            }
            if (worldEyeSRV && BlitSRVToSwapchain(m_eyeSwapchains[1], worldEyeSRV, 0.0f, 0.0f, 1.0f, 1.0f,
                                                  vigStrength, vigInner, vigOuter,
                                                  cfgCopy.casSharpening, bbDesc.Width, bbDesc.Height, fadeBlack,
                                                  cfgCopy.vrUpscalerMode,
                                                  maskPtEyes, 1, &currentView, &ptMaskCfg, reposMode == REPOS_MODE_PASSTHROUGH)) {
                m_aerViews[1] = currentView;
                m_aerCaptured[1] = true;
            }
            if (haveDepthSwapchains && m_aerCaptured[0] && m_aerCaptured[1]) {
                if (m_dualLeftDepthValid.exchange(false, std::memory_order_acq_rel) && m_dualLeftDepthSRV) {
                    if (BlitDepthSRVToDepthSwapchain(m_depthSwapchains[0], m_dualLeftDepthSRV,
                                                     m_dualLeftDepthW, m_dualLeftDepthH, false, false)) {
                        m_aerDepthNearZ[0] = m_dualLeftDepthNearZ;
                        m_aerDepthFarZ[0] = m_dualLeftDepthFarZ;
                        m_aerDepthCaptured[0] = true;
                    }
                }
                float nZ = 0.03f, fZ = 50000.0f;
                if (CaptureLiveSceneDepthToSwapchain(m_depthSwapchains[1], nZ, fZ)) {
                    m_aerDepthNearZ[1] = nZ;
                    m_aerDepthFarZ[1] = fZ;
                    m_aerDepthCaptured[1] = true;
                }
            } else {
                m_dualLeftDepthValid.store(false, std::memory_order_relaxed);
            }
            if (!m_loggedFirstDualEye) {
                m_loggedFirstDualEye = true;
                LOG("Simultaneous Dual-Eye Stereo active (both L+R eyes rendered in same frame %ux%u)",
                    bbDesc.Width, bbDesc.Height);
            }
        } else {
            m_dualLeftDepthValid.store(false, std::memory_order_relaxed);
            if (worldEyeSRV && BlitSRVToSwapchain(m_eyeSwapchains[eye], worldEyeSRV, 0.0f, 0.0f, 1.0f, 1.0f,
                                                  vigStrength, vigInner, vigOuter,
                                                  cfgCopy.casSharpening, bbDesc.Width, bbDesc.Height, fadeBlack,
                                                  cfgCopy.vrUpscalerMode,
                                                  maskPtEyes, static_cast<int>(eye), &currentView, &ptMaskCfg, reposMode == REPOS_MODE_PASSTHROUGH)) {
                m_aerViews[eye] = currentView;
                m_aerCaptured[eye] = true;
                if (haveDepthSwapchains) {
                    float nZ = 0.03f, fZ = 50000.0f;
                    if (CaptureLiveSceneDepthToSwapchain(m_depthSwapchains[eye], nZ, fZ)) {
                        m_aerDepthNearZ[eye] = nZ;
                        m_aerDepthFarZ[eye] = fZ;
                        m_aerDepthCaptured[eye] = true;
                    }
                }
            }
        }
    }

    m_aerHadUI = useDualFrame ? (hasUI && m_uiCleanSRV != nullptr)
                              : (m_aerHadUI || (hasUI && m_uiCleanSRV != nullptr));
    ++m_aerStaleCount;

    if ((m_aerCaptured[0] && m_aerCaptured[1]) || !m_frameState.shouldRender || m_aerStaleCount >= 2) {
        EndAndPollGpuFrameTiming();
        UpdatePerfTimingsOnSubmit();
        const VRPerfMetrics perfMetrics = BuildPerfMetrics(cfgCopy);

        XrCompositionLayerProjectionView projViews[2] = {};
        const bool cylinderAllowed = m_extCompositionLayerCylinder && m_cylinderRuntimeOk;
        const float effCurveDeg = cylinderAllowed ? std::clamp(cfgCopy.screenCurveDeg, 0.0f, 70.0f) : 0.0f;
        XrCompositionLayerDepthInfoKHR depthInfos[2] = {};
        XrCompositionLayerProjection projLayer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        XrCompositionLayerQuad quadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerCylinderKHR quadCylLayer{ XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR };
        XrCompositionLayerQuad overlayQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad hudQuadLayers[HUD_PANEL_COUNT];
        for (int p = 0; p < HUD_PANEL_COUNT; ++p) {
            hudQuadLayers[p] = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        }
        XrCompositionLayerQuad settingsQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad rearMirrorQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad chatQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad smHitQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerQuad perfQuadLayer{ XR_TYPE_COMPOSITION_LAYER_QUAD };
        XrCompositionLayerPassthroughFB fbPtLayer{ XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB };
        XrCompositionLayerProjection ctrlProjLayer{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        XrCompositionLayerProjectionView ctrlProjViews[2] = {};
        const XrCompositionLayerBaseHeader* layers[24] = {};
        uint32_t layerCount = 0;

        const bool wantPtSubmit = cfgCopy.enableMrPassthrough &&
                                  (!cfgCopy.mrPassthroughCockpitOnly || IsCockpitCameraPreset(cfgCopy.presetIndex) || reposMode == REPOS_MODE_PASSTHROUGH) &&
                                  !inTabletop && (inRace || reposMode == REPOS_MODE_PASSTHROUGH);
        const bool submitFbPt = wantPtSubmit && m_fbPassthroughActive && (m_fbPassthroughLayer != XR_NULL_HANDLE);
        const bool submitAlphaPt = wantPtSubmit && !submitFbPt && m_supportsAlphaBlend;
        const bool peekHudActive = m_peekHudHeld || g_peekHudKeyHeld.load(std::memory_order_relaxed);

        if (m_frameState.shouldRender) {
            const bool attachDepth = wantDepth && m_depthRuntimeOk &&
                m_depthSwapchains[0].handle != XR_NULL_HANDLE &&
                m_depthSwapchains[1].handle != XR_NULL_HANDLE &&
                m_aerDepthCaptured[0] && m_aerDepthCaptured[1];
            for (int e = 0; e < 2; ++e) {
                if (!m_aerCaptured[e]) {
                    if (worldEyeSRV) {
                        BlitSRVToSwapchain(m_eyeSwapchains[e], worldEyeSRV, 0.0f, 0.0f, 1.0f, 1.0f,
                                           vigStrength, vigInner, vigOuter,
                                           cfgCopy.casSharpening, bbDesc.Width, bbDesc.Height, fadeBlack,
                                           cfgCopy.vrUpscalerMode);
                    }
                    std::lock_guard<std::mutex> lock(m_poseMutex);
                    m_aerViews[e] = m_latchedViews[e];
                }
                projViews[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                projViews[e].next = nullptr;
                projViews[e].pose = m_aerViews[e].pose;
                projViews[e].fov = m_aerViews[e].fov;
                projViews[e].subImage.swapchain = m_eyeSwapchains[e].handle;
                projViews[e].subImage.imageRect.offset = { 0, 0 };
                projViews[e].subImage.imageRect.extent = {
                    static_cast<int32_t>(m_eyeSwapchains[e].width),
                    static_cast<int32_t>(m_eyeSwapchains[e].height)
                };
                if (attachDepth) {
                    depthInfos[e] = { XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR };
                    depthInfos[e].next = nullptr;
                    depthInfos[e].subImage.swapchain = m_depthSwapchains[e].handle;
                    depthInfos[e].subImage.imageRect.offset = { 0, 0 };
                    depthInfos[e].subImage.imageRect.extent = {
                        static_cast<int32_t>(m_depthSwapchains[e].width),
                        static_cast<int32_t>(m_depthSwapchains[e].height)
                    };
                    depthInfos[e].subImage.imageArrayIndex = 0;
                    depthInfos[e].minDepth = 0.0f;
                    depthInfos[e].maxDepth = 1.0f;
                    depthInfos[e].nearZ = (std::max)(0.01f, m_aerDepthNearZ[e]);
                    depthInfos[e].farZ = (std::max)(depthInfos[e].nearZ + 1.0f, m_aerDepthFarZ[e]);
                    projViews[e].next = &depthInfos[e];
                }
            }
            if (attachDepth && !m_loggedFirstDepthSubmit) {
                m_loggedFirstDepthSubmit = true;
                LOG("OpenXR Depth Submission active (XR_KHR_composition_layer_depth, nearZ=%.3f, farZ=%.1f, %ux%u)",
                    depthInfos[0].nearZ, depthInfos[0].farZ,
                    m_depthSwapchains[0].width, m_depthSwapchains[0].height);
            }
            if (submitFbPt) {
                fbPtLayer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                fbPtLayer.layerHandle = m_fbPassthroughLayer;
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fbPtLayer);
            }
            projLayer.layerFlags = (submitFbPt || submitAlphaPt) ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0u;
            projLayer.space = m_localSpace;
            projLayer.viewCount = 2;
            projLayer.views = projViews;
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projLayer);

            if (inEditor) {
                ComputeEditorQuadGeometry(qw, qh, menuQuadPose, menuQuadW, menuQuadH);
            } else if (inShootMania && smUiCursorMode && m_smUiQuadAnchored) {
                menuQuadPose = m_smUiQuadPose;
                menuQuadW = qw;
                menuQuadH = qh;
            } else if (!inRace && !inShootMania) {
                ComputeMenuQuadGeometry(qw, qh, menuQuadPose, menuQuadW, menuQuadH);
            }

            if (!settingsOpen && ((!inRace && !inShootMania && !inEditor) || (inShootMania && smUiCursorMode)) &&
                m_actionsInitialized && m_sessionState == XR_SESSION_STATE_FOCUSED) {
                if (enableControllers) {
                    UpdateLaserPointer(true, menuQuadPose, menuQuadW, menuQuadH, m_lastTrigL, m_lastTrigR,
                                       (!inEditor) ? effCurveDeg : 0.0f);
                }
            }

            const EditorPanelLayout edPanel = inEditor ? m_activeEditorPanel : EditorPanelLayout{};
            const bool editorWorldAiming = inEditor && IsEditorWorldPickActive();
            const bool show2dLaser = (!inRace && !inShootMania) || (inShootMania && smUiCursorMode);
            const bool effCursorVis = !settingsOpen &&
                ((show2dLaser && m_laserHitValid) || (!editorWorldAiming && !(inShootMania && !smUiCursorMode) && cursorVisible));
            const float effCursorU = (show2dLaser && m_laserHitValid) ? m_laserU : cursorU;
            const float effCursorV = (show2dLaser && m_laserHitValid) ? m_laserV : cursorV;
            const bool effIsLaser = (show2dLaser && m_laserHitValid);

            const bool editorUiWanted = !inEditor || edPanel.visible;
            const bool restoreStd2d = cockpitRestrictedOut && cfgCopy.autoRestoreHudOutsideCockpit;
            const bool suppressStandardRaceUi = !peekHudActive && inRace && cfgCopy.hideStandardRaceHud && !restoreStd2d &&
                                                raceHud.valid && raceHud.isCleanRacing;
            if (inRace && cfgCopy.hideStandardRaceHud) {
                const int curSup = suppressStandardRaceUi ? 1 : 0;
                if (curSup != m_lastLoggedRaceUiSuppress) {
                    m_lastLoggedRaceUiSuppress = curSup;
                    LOG("Race 2D UI suppression -> %s (valid=%d clean=%d restore2d=%d uiSeq=%d raceState=%d scoreVis=%d tab=%d menu=%u)",
                        curSup ? "HIDDEN" : "VISIBLE",
                        raceHud.valid ? 1 : 0, raceHud.isCleanRacing ? 1 : 0, restoreStd2d ? 1 : 0,
                        raceHud.uiSequence, raceHud.raceState, raceHud.scoreTableVis,
                        raceHud.tabScoreboardHeld ? 1 : 0, raceHud.inGameMenuFlags);
                }
            } else {
                m_lastLoggedRaceUiSuppress = -1;
            }
            const bool suppressStandardSmUi = !peekHudActive && inShootMania && !smUiCursorMode && cfgCopy.smHideStandardHud &&
                                              smHud.valid && smHud.isCleanCombat;
            if (inShootMania && cfgCopy.smHideStandardHud) {
                const int curSup = suppressStandardSmUi ? 1 : 0;
                if (curSup != m_lastLoggedSmUiSuppress) {
                    m_lastLoggedSmUiSuppress = curSup;
                    LOG("ShootMania 2D UI suppression -> %s (valid=%d clean=%d spawned=%d uiSeq=%d scoreVis=%d tab=%d menu=%u)",
                        curSup ? "HIDDEN" : "VISIBLE",
                        smHud.valid ? 1 : 0, smHud.isCleanCombat ? 1 : 0, smHud.isSpawned ? 1 : 0,
                        smHud.uiSequence, smHud.scoreTableVis,
                        smHud.tabScoreboardHeld ? 1 : 0, smHud.inGameMenuFlags);
                }
            } else {
                m_lastLoggedSmUiSuppress = -1;
            }
            const bool submitUiQuad = editorUiWanted && !suppressStandardRaceUi && !suppressStandardSmUi &&
                                      ((m_aerHadUI && m_uiCleanSRV != nullptr) || effCursorVis);
            if (submitUiQuad && EnsureSwapchain(m_quadSwapchain, bbDesc.Width, bbDesc.Height, m_swapchainFormat)) {
                ID3D11ShaderResourceView* uiSrc = m_aerHadUI ? m_uiCleanSRV : nullptr;
                const float blitUMin  = inEditor ? edPanel.uMin : 0.0f;
                const float blitVMin  = inEditor ? edPanel.vMin : 0.0f;
                const float blitUSize = inEditor ? edPanel.uSize : 1.0f;
                const float blitVSize = inEditor ? edPanel.vSize : 1.0f;
                const bool  blitSlate = inEditor && edPanel.useSlateBacking;
                const bool  blitGrab  = inEditor && edPanel.isDeskMode;
                const bool  blitDrag  = inEditor && edPanel.isDragging;
                if (BlitUIQuadToSwapchain(m_quadSwapchain, uiSrc, bbDesc.Width, bbDesc.Height,
                                          effCursorU, effCursorV, effCursorVis, false, effIsLaser,
                                          blitUMin, blitVMin, blitUSize, blitVSize,
                                          blitSlate, blitGrab, blitDrag, fadeBlack,
                                          inRace ? cfgCopy.hud2dOpacity : 1.0f)) {
                    quadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    quadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    quadLayer.subImage.swapchain = m_quadSwapchain.handle;
                    quadLayer.subImage.imageRect.offset = { 0, 0 };
                    quadLayer.subImage.imageRect.extent = {
                        static_cast<int32_t>(m_quadSwapchain.width),
                        static_cast<int32_t>(m_quadSwapchain.height)
                    };

                    if (inEditor) {
                        quadLayer.space = m_localSpace;
                        quadLayer.pose = edPanel.pose;
                        quadLayer.size = { edPanel.width, edPanel.height };
                    } else if (!inRace && (!inShootMania || smUiCursorMode)) {
                        quadLayer.space = m_localSpace;
                        quadLayer.pose = menuQuadPose;
                        quadLayer.size = { menuQuadW, menuQuadH };
                    } else if ((inShootMania || hudHeadLocked) && m_viewSpace != XR_NULL_HANDLE) {
                        float hw = std::clamp(hudWidth, 0.6f, 5.0f);
                        float hDist = std::clamp(hudDistance, 0.8f, 5.0f);
                        float hOffY = std::clamp(hudHeightOffset, -1.0f, 1.0f);
                        quadLayer.space = m_viewSpace;
                        quadLayer.pose = { {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, hOffY, -hDist} };
                        quadLayer.size = { hw, hw / aspect };
                    } else {
                        XrVector3f rPos{};
                        float rYaw = 0.0f;
                        {
                            std::lock_guard<std::mutex> lock(m_poseMutex);
                            rPos = m_recenterPos;
                            rYaw = m_recenterYaw;
                        }
                        float hw = std::clamp(hudWidth, 0.6f, 5.0f);
                        float hDist = std::clamp(hudDistance, 0.8f, 5.0f);
                        float hOffY = std::clamp(hudHeightOffset, -1.0f, 1.0f);
                        float fwdX = -std::sin(rYaw);
                        float fwdZ = -std::cos(rYaw);

                        quadLayer.space = m_localSpace;
                        quadLayer.pose.orientation = { 0.0f, std::sin(rYaw * 0.5f), 0.0f, std::cos(rYaw * 0.5f) };
                        quadLayer.pose.position = { rPos.x + fwdX * hDist, rPos.y + hOffY, rPos.z + fwdZ * hDist };
                        quadLayer.size = { hw, hw / aspect };
                    }

                    const XrCompositionLayerBaseHeader* uiLayer = BuildCurvedOrFlatLayer(
                        quadLayer, quadCylLayer, inEditor ? 0.0f : effCurveDeg, cylinderAllowed);
                    if (uiLayer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR && !m_loggedFirstCylinder) {
                        m_loggedFirstCylinder = true;
                        LOG("OpenXR Curved Cylinder HUD active (angle=%.1f deg, radius=%.2fm)", effCurveDeg, quadCylLayer.radius);
                    }
                    layers[layerCount++] = uiLayer;
                }
            }

            if (inRace) {
                if (!inTabletop && showRearMirror &&
                    m_rearMirrorHasFrame.load(std::memory_order_acquire) && m_rearMirrorSRV != nullptr &&
                    EnsureSwapchain(m_rearMirrorSwapchain, kRearMirrorW, kRearMirrorH, m_swapchainFormat)) {
                    if (BlitRearMirrorToSwapchain(m_rearMirrorSwapchain, m_rearMirrorSRV,
                                                  reposMode == REPOS_MODE_MIRROR, fadeBlack) &&
                        layerCount < 16) {
                        const float mw = std::clamp(cfgCopy.mirrorPose.width, 0.16f, 0.70f);
                        rearMirrorQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        rearMirrorQuadLayer.space = m_localSpace;
                        rearMirrorQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        rearMirrorQuadLayer.subImage.swapchain = m_rearMirrorSwapchain.handle;
                        rearMirrorQuadLayer.subImage.imageRect.offset = { 0, 0 };
                        rearMirrorQuadLayer.subImage.imageRect.extent = {
                            static_cast<int32_t>(kRearMirrorW),
                            static_cast<int32_t>(kRearMirrorH)
                        };
                        rearMirrorQuadLayer.pose = (reposMode == REPOS_MODE_MIRROR)
                            ? m_reposLivePose : ComputeMirrorPose(cfgCopy);
                        rearMirrorQuadLayer.size = {
                            mw,
                            mw * (static_cast<float>(kRearMirrorH) / static_cast<float>(kRearMirrorW))
                        };
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&rearMirrorQuadLayer);
                    }
                }
                const bool isSrgb = IsSrgbFormat(m_swapchainFormat);
                const bool ru = IsRussianUiEffective(cfgCopy.uiLanguage);
                const ULONGLONG nowSplitMs = GetTickCount64();
                for (int p = 0; p < HUD_PANEL_COUNT; ++p) {
                    const bool isReposThis = (reposMode == (p + 1));
                    if (inTabletop && !isReposThis) continue;
                    if ((!cfgCopy.hudPanelEnabled[p] || (cockpitRestrictedOut && !peekHudActive)) && !isReposThis) continue;
                    if (p == HUD_PANEL_SPLIT_BAR && !isReposThis) {
                        const bool splitVisible = raceHud.valid && (raceHud.lastCpCrossMs != 0) &&
                                                  (nowSplitMs >= raceHud.lastCpCrossMs) &&
                                                  ((nowSplitMs - raceHud.lastCpCrossMs) < 3200ULL);
                        if (!splitVisible) continue;
                    }
                    if (!EnsureSwapchain(m_hudSwapchains[p], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight, m_swapchainFormat)) {
                        continue;
                    }
                    uint32_t oImgIdx = 0;
                    XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                    if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_hudSwapchains[p].handle, &acq, &oImgIdx))) {
                        XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                        wt.timeout = XR_INFINITE_DURATION;
                        bool renderedPanel = false;
                        if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_hudSwapchains[p].handle, &wt))) {
                            renderedPanel = VRCockpitOverlay::Get().RenderRacePanelToRTV(
                                p, m_hudSwapchains[p].rtvs[oImgIdx], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight,
                                isSrgb, tel, raceHud, ru, cfgCopy.showPerfStats, perfMetrics,
                                isReposThis, cfgCopy.hudPanelOpacity, cfgCopy.hudMinimalStyle);
                        }
                        XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                        m_xrReleaseSwapchainImage(m_hudSwapchains[p].handle, &rel);
                        if (renderedPanel && layerCount < 15) {
                            const float pw = std::clamp(cfgCopy.hudPanels[p].width, 0.16f, 1.00f);
                            hudQuadLayers[p].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            hudQuadLayers[p].space = m_localSpace;
                            hudQuadLayers[p].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            hudQuadLayers[p].subImage.swapchain = m_hudSwapchains[p].handle;
                            hudQuadLayers[p].subImage.imageRect.offset = { 0, 0 };
                            hudQuadLayers[p].subImage.imageRect.extent = {
                                static_cast<int32_t>(VRCockpitOverlay::kWidth),
                                static_cast<int32_t>(VRCockpitOverlay::kHeight)
                            };
                            hudQuadLayers[p].pose = isReposThis ? m_reposLivePose : ComputeHudPanelPose(cfgCopy, p);
                            hudQuadLayers[p].size = { pw, pw * 0.5f };
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hudQuadLayers[p]);
                        }
                    }
                }
            } else if (inShootMania) {
                const bool isSrgb = IsSrgbFormat(m_swapchainFormat);
                const bool ru = IsRussianUiEffective(cfgCopy.uiLanguage);
                for (int p = 0; p < SM_HUD_PANEL_COUNT; ++p) {
                    const bool isReposThis = (reposMode == (REPOS_MODE_SM_HUD_BASE + p));
                    if (!isReposThis && (smUiCursorMode || !cfgCopy.smHudPanelEnabled[p])) continue;
                    if (!isReposThis && smHud.valid && !smHud.isSpawned) continue;
                    if (!EnsureSwapchain(m_hudSwapchains[p], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight, m_swapchainFormat)) {
                        continue;
                    }
                    uint32_t oImgIdx = 0;
                    XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                    if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_hudSwapchains[p].handle, &acq, &oImgIdx))) {
                        XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                        wt.timeout = XR_INFINITE_DURATION;
                        bool renderedPanel = false;
                        if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_hudSwapchains[p].handle, &wt))) {
                            renderedPanel = VRCockpitOverlay::Get().RenderSmPanelToRTV(
                                p, m_hudSwapchains[p].rtvs[oImgIdx], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight,
                                isSrgb, smHud, ru, cfgCopy.showPerfStats, perfMetrics,
                                isReposThis, cfgCopy.smHudOpacity, cfgCopy.smHudMinimalStyle);
                        }
                        XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                        m_xrReleaseSwapchainImage(m_hudSwapchains[p].handle, &rel);
                        if (renderedPanel && layerCount < 15) {
                            const int anchor = std::clamp(cfgCopy.smHudPanelAnchor[p], 0, SM_HUD_ANCHOR_COUNT - 1);
                            const float minW = (anchor == SM_HUD_ANCHOR_HEAD) ? 0.14f : 0.08f;
                            const float maxW = (anchor == SM_HUD_ANCHOR_HEAD) ? 0.85f : 0.45f;
                            const float pw = std::clamp(cfgCopy.smHudPanels[p].width, minW, maxW);
                            bool useViewSpace = false;
                            const XrPosef panelPose = isReposThis ? m_reposLivePose
                                                                 : ComputeSmHudPanelPose(cfgCopy, p, false, useViewSpace);
                            hudQuadLayers[p].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            hudQuadLayers[p].space = (useViewSpace && !isReposThis && m_viewSpace != XR_NULL_HANDLE)
                                ? m_viewSpace : m_localSpace;
                            hudQuadLayers[p].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            hudQuadLayers[p].subImage.swapchain = m_hudSwapchains[p].handle;
                            hudQuadLayers[p].subImage.imageRect.offset = { 0, 0 };
                            hudQuadLayers[p].subImage.imageRect.extent = {
                                static_cast<int32_t>(VRCockpitOverlay::kWidth),
                                static_cast<int32_t>(VRCockpitOverlay::kHeight)
                            };
                            hudQuadLayers[p].pose = panelPose;
                            hudQuadLayers[p].size = { pw, pw * 0.5f };
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hudQuadLayers[p]);
                        }
                    }
                }
            } else {
                const bool wantHints = inEditor && cfgCopy.showEditorHints &&
                    !settingsOpen && !hasModalMenus && !m_editorCenterDialogActive &&
                    (edKind == EDITOR_MAP || edKind == EDITOR_PAINTER);
                if (wantHints &&
                    EnsureSwapchain(m_overlaySwapchain, VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight, m_swapchainFormat)) {
                    uint32_t oImgIdx = 0;
                    XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                    if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_overlaySwapchain.handle, &acq, &oImgIdx))) {
                        XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                        wt.timeout = XR_INFINITE_DURATION;
                        bool renderedOv = false;
                        if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_overlaySwapchain.handle, &wt))) {
                            const bool isSrgb = IsSrgbFormat(m_swapchainFormat);
                            const bool ru = IsRussianUiEffective(cfgCopy.uiLanguage);
                            renderedOv = VRCockpitOverlay::Get().RenderEditorHintsToRTV(
                                m_overlaySwapchain.rtvs[oImgIdx], VRCockpitOverlay::kWidth, VRCockpitOverlay::kHeight,
                                isSrgb, edKind, ru);
                        }
                        XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                        m_xrReleaseSwapchainImage(m_overlaySwapchain.handle, &rel);
                        if (renderedOv) {
                            constexpr float kDeg2Rad = 0.0174532925f;
                            XrVector3f rPos{};
                            float rYaw = 0.0f;
                            bool hasRec = false;
                            {
                                std::lock_guard<std::mutex> lock(m_poseMutex);
                                hasRec = m_hasRecentered;
                                rPos = m_recenterPos;
                                rYaw = m_recenterYaw;
                            }
                            if (!hasRec) { rPos = { 0.0f, 0.0f, 0.0f }; rYaw = 0.0f; }
                            const XrQuaternionf rYawQ{ 0.0f, std::sin(0.5f * rYaw), 0.0f, std::cos(0.5f * rYaw) };
                            const XrVector3f off{ -0.68f, 0.34f, -1.55f };
                            const XrVector3f rotOff = RotateVecXR(rYawQ, off);
                            const XrQuaternionf tiltQ = NormalizeQuatXR(MulQuatXR(
                                QuatFromAxisAngleXR({ 0.0f, 1.0f, 0.0f }, 20.0f * kDeg2Rad),
                                QuatFromAxisAngleXR({ 1.0f, 0.0f, 0.0f }, 10.0f * kDeg2Rad)));
                            overlayQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            overlayQuadLayer.space = m_localSpace;
                            overlayQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            overlayQuadLayer.subImage.swapchain = m_overlaySwapchain.handle;
                            overlayQuadLayer.subImage.imageRect.offset = { 0, 0 };
                            overlayQuadLayer.subImage.imageRect.extent = {
                                static_cast<int32_t>(VRCockpitOverlay::kWidth),
                                static_cast<int32_t>(VRCockpitOverlay::kHeight)
                            };
                            overlayQuadLayer.pose.position = { rPos.x + rotOff.x, rPos.y + rotOff.y, rPos.z + rotOff.z };
                            overlayQuadLayer.pose.orientation = NormalizeQuatXR(MulQuatXR(rYawQ, tiltQ));
                            overlayQuadLayer.size = { 0.58f, 0.29f };
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&overlayQuadLayer);
                        }
                    }
                }
            }

            if ((inRace || inShootMania) && !inTabletop &&
                ((cfgCopy.enableChatHud && (!inShootMania || !smUiCursorMode)) || peekHudActive || reposMode == REPOS_MODE_CHAT)) {
                VRChatSnapshot chatSnap{};
                GameHooks::GetChatSnapshot(chatSnap);
                float fadeAlpha = 1.0f;
                const bool isChatRepos = (reposMode == REPOS_MODE_CHAT);
                if (!isChatRepos && !peekHudActive && cfgCopy.chatAutoFade) {
                    if (!chatSnap.valid || chatSnap.lineCount <= 0) {
                        fadeAlpha = 0.0f;
                    } else {
                        const double ageSec = (GetTickCount64() >= chatSnap.lastChangeMs)
                            ? static_cast<double>(GetTickCount64() - chatSnap.lastChangeMs) * 0.001 : 0.0;
                        const double holdSec = static_cast<double>(std::clamp(cfgCopy.chatFadeSec, 3.0f, 60.0f));
                        if (ageSec > holdSec) {
                            fadeAlpha = static_cast<float>(std::clamp(1.0 - (ageSec - holdSec) / 1.8, 0.0, 1.0));
                        }
                    }
                }
                if (fadeAlpha > 0.02f && layerCount < 22 &&
                    EnsureSwapchain(m_chatSwapchain, VRCockpitOverlay::kChatW, VRCockpitOverlay::kChatH, m_swapchainFormat)) {
                    uint32_t cImgIdx = 0;
                    XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                    if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_chatSwapchain.handle, &acq, &cImgIdx))) {
                        XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                        wt.timeout = XR_INFINITE_DURATION;
                        bool renderedChat = false;
                        if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_chatSwapchain.handle, &wt))) {
                            renderedChat = VRCockpitOverlay::Get().RenderChatPanelToRTV(
                                m_chatSwapchain.rtvs[cImgIdx], VRCockpitOverlay::kChatW, VRCockpitOverlay::kChatH,
                                IsSrgbFormat(m_swapchainFormat), chatSnap, IsRussianUiEffective(cfgCopy.uiLanguage),
                                isChatRepos, cfgCopy.chatOpacity, fadeAlpha);
                        }
                        XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                        m_xrReleaseSwapchainImage(m_chatSwapchain.handle, &rel);
                        if (renderedChat) {
                            const float cw = std::clamp(cfgCopy.chatPose.width, 0.20f, 1.20f);
                            chatQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            chatQuadLayer.space = m_localSpace;
                            chatQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            chatQuadLayer.subImage.swapchain = m_chatSwapchain.handle;
                            chatQuadLayer.subImage.imageRect.offset = { 0, 0 };
                            chatQuadLayer.subImage.imageRect.extent = {
                                static_cast<int32_t>(VRCockpitOverlay::kChatW),
                                static_cast<int32_t>(VRCockpitOverlay::kChatH)
                            };
                            chatQuadLayer.pose = isChatRepos ? m_reposLivePose : ComputeChatPose(cfgCopy);
                            chatQuadLayer.size = { cw, cw * (static_cast<float>(VRCockpitOverlay::kChatH) / static_cast<float>(VRCockpitOverlay::kChatW)) };
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&chatQuadLayer);
                        }
                    }
                }
            }

            if (inShootMania && !smUiCursorMode && cfgCopy.smEnableHitIndicator && m_viewSpace != XR_NULL_HANDLE && layerCount < 22 &&
                EnsureSwapchain(m_smHitSwapchain, VRCockpitOverlay::kSmHitSize, VRCockpitOverlay::kSmHitSize, m_swapchainFormat)) {
                uint32_t hImgIdx = 0;
                XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_smHitSwapchain.handle, &acq, &hImgIdx))) {
                    XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                    wt.timeout = XR_INFINITE_DURATION;
                    bool renderedHit = false;
                    if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_smHitSwapchain.handle, &wt))) {
                        renderedHit = VRCockpitOverlay::Get().RenderSmHitIndicatorToRTV(
                            m_smHitSwapchain.rtvs[hImgIdx], VRCockpitOverlay::kSmHitSize, VRCockpitOverlay::kSmHitSize,
                            IsSrgbFormat(m_swapchainFormat), smHud, GetTickCount64());
                    }
                    XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                    m_xrReleaseSwapchainImage(m_smHitSwapchain.handle, &rel);
                    if (renderedHit) {
                        smHitQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        smHitQuadLayer.space = m_viewSpace;
                        smHitQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        smHitQuadLayer.subImage.swapchain = m_smHitSwapchain.handle;
                        smHitQuadLayer.subImage.imageRect.offset = { 0, 0 };
                        smHitQuadLayer.subImage.imageRect.extent = {
                            static_cast<int32_t>(VRCockpitOverlay::kSmHitSize),
                            static_cast<int32_t>(VRCockpitOverlay::kSmHitSize)
                        };
                        smHitQuadLayer.pose = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -0.85f } };
                        smHitQuadLayer.size = { 0.46f, 0.46f };
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&smHitQuadLayer);
                    }
                }
            }

            if (settingsOpen && m_settingsQuadValid &&
                EnsureSwapchain(m_settingsSwapchain, VRSettingsUI::kWidth, VRSettingsUI::kHeight, m_swapchainFormat)) {
                uint32_t sImgIdx = 0;
                XrSwapchainImageAcquireInfo acq{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
                if (XR_SUCCEEDED(m_xrAcquireSwapchainImage(m_settingsSwapchain.handle, &acq, &sImgIdx))) {
                    XrSwapchainImageWaitInfo wt{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
                    wt.timeout = XR_INFINITE_DURATION;
                    bool renderedSettings = false;
                    if (XR_SUCCEEDED(m_xrWaitSwapchainImage(m_settingsSwapchain.handle, &wt))) {
                        renderedSettings = VRSettingsUI::Get().RenderToRTV(
                            m_settingsSwapchain.rtvs[sImgIdx], VRSettingsUI::kWidth, VRSettingsUI::kHeight,
                            IsSrgbFormat(m_swapchainFormat));
                    }
                    XrSwapchainImageReleaseInfo rel{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
                    m_xrReleaseSwapchainImage(m_settingsSwapchain.handle, &rel);
                    if (renderedSettings) {
                        constexpr float kPanelW = 1.22f;
                        constexpr float kPanelH = kPanelW * (static_cast<float>(VRSettingsUI::kHeight) / static_cast<float>(VRSettingsUI::kWidth));
                        settingsQuadLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        settingsQuadLayer.space = m_localSpace;
                        settingsQuadLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        settingsQuadLayer.subImage.swapchain = m_settingsSwapchain.handle;
                        settingsQuadLayer.subImage.imageRect.offset = { 0, 0 };
                        settingsQuadLayer.subImage.imageRect.extent = {
                            static_cast<int32_t>(VRSettingsUI::kWidth),
                            static_cast<int32_t>(VRSettingsUI::kHeight)
                        };
                        settingsQuadLayer.pose = m_settingsQuadPose;
                        settingsQuadLayer.size = { kPanelW, kPanelH };
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&settingsQuadLayer);
                    }
                }
            }

            if (cfgCopy.showPerfStats && layerCount < 23) {
                const bool ruPerf = IsRussianUiEffective(cfgCopy.uiLanguage);
                if (BuildPerfMonitorQuadLayer(perfMetrics, ruPerf, perfQuadLayer)) {
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&perfQuadLayer);
                }
            }

            const bool hideCtrlForWheelHands = !inTabletop && showAirWheelOverlay &&
                cfgCopy.airWheelShowHands && (reposMode != REPOS_MODE_WHEEL) && !settingsOpen;
            const bool hideCtrlShells = (showSmOrigHands && !(reposMode >= REPOS_MODE_SM_HUD_BASE && reposMode <= REPOS_MODE_SM_HUD_END)) || hideCtrlForWheelHands;
            if (allowCtrlOverlay && layerCount < 24 && RenderControllerOverlayLayer(m_aerViews, ctrlProjLayer, ctrlProjViews, hideCtrlShells)) {
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ctrlProjLayer);
            }
        }

        XrFrameEndInfo endInfo{ XR_TYPE_FRAME_END_INFO };
        endInfo.displayTime = m_frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = submitAlphaPt ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = layerCount;
        endInfo.layers = layers;
        SubmitEndFrame(endInfo);
        m_aerHadUI = false;

        if (BeginNextXRFrame()) {
            std::lock_guard<std::mutex> lock(m_poseMutex);
            m_targetEye = 0;
            m_appliedEye = 0xFFFFFFFFu;
            m_aerCaptured[0] = m_aerCaptured[1] = false;
            m_aerDepthCaptured[0] = m_aerDepthCaptured[1] = false;
            m_aerStaleCount = 0;
        }
    } else {
        std::lock_guard<std::mutex> lock(m_poseMutex);
        m_targetEye = 1u - eye;
    }

    if (cfgCopy.desktopMirrorMode != VR_MIRROR_RAW) {
        RenderDesktopMirror(gameBackBuffer,
                            static_cast<VRDesktopMirrorMode>(cfgCopy.desktopMirrorMode),
                            cfgCopy.desktopMirrorZoom,
                            cfgCopy.desktopMirrorCrop16x9);
    }

    if (settingsOpen && !cfgCopy.hideMenuOnMirror) {
        VRSettingsUI::Get().RenderToBackBuffer(gameBackBuffer);
    }
}
