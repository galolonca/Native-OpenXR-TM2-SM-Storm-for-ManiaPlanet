#include "d3d11_hook.h"
#include "openxr_manager.h"
#include "game_hooks.h"
#include "xinput_hook.h"
#include "vr_config.h"
#include "vr_settings_ui.h"
#include "log.h"
#include "MinHook.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>

typedef HRESULT(WINAPI* PFN_Present)(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
typedef HRESULT(WINAPI* PFN_SetFullscreenState)(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget);
typedef HRESULT(WINAPI* PFN_ResizeBuffers)(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreatePixelShader)(ID3D11Device* pDevice, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader);
typedef void(STDMETHODCALLTYPE* PFN_PSSetShader)(ID3D11DeviceContext* pContext, ID3D11PixelShader* pPixelShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext* pContext, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext* pContext, UINT VertexCount, UINT StartVertexLocation);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext* pContext, UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext* pContext, UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargets)(ID3D11DeviceContext* pContext, UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView);
typedef void(STDMETHODCALLTYPE* PFN_OMSetBlendState)(ID3D11DeviceContext* pContext, ID3D11BlendState* pBlendState, const FLOAT BlendFactor[4], UINT SampleMask);
typedef void(STDMETHODCALLTYPE* PFN_ClearState)(ID3D11DeviceContext* pContext);

static PFN_Present g_originalPresent = nullptr;
static PFN_SetFullscreenState g_originalSetFullscreenState = nullptr;
static PFN_ResizeBuffers g_originalResizeBuffers = nullptr;
static PFN_CreatePixelShader g_originalCreatePixelShader = nullptr;
static PFN_PSSetShader g_originalPSSetShader = nullptr;
static PFN_DrawIndexed g_originalDrawIndexed = nullptr;
static PFN_Draw g_originalDraw = nullptr;
static PFN_DrawIndexedInstanced g_originalDrawIndexedInstanced = nullptr;
static PFN_DrawInstanced g_originalDrawInstanced = nullptr;
static PFN_OMSetRenderTargets g_originalOMSetRenderTargets = nullptr;
static PFN_OMSetBlendState g_originalOMSetBlendState = nullptr;
static PFN_ClearState g_originalClearState = nullptr;

static std::atomic<bool> g_hooksInstalled{ false };
static std::atomic<bool> g_modInitialized{ false };
static std::atomic<bool> g_loggedPreventFullscreen{ false };
static std::atomic<IDXGISwapChain*> g_gameSwapChain{ nullptr };
static INIT_ONCE g_mhInitOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_hookDevOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_hookCtxOnce = INIT_ONCE_STATIC_INIT;

static ID3D11Device* g_cachedDevice = nullptr;
static ID3D11DeviceContext* g_cachedContext = nullptr;

static thread_local bool t_inOpenXRCall = false;
static thread_local bool t_inPresent = false;

namespace {

enum class TrackedPSKind : uint8_t {
    None = 0,
    CarGlassPass1 = 1,
    CarGlassPass2 = 2,
    ToneMapLumi = 3
};

struct TrackedPSInfo {
    TrackedPSKind kind = TrackedPSKind::None;
    UINT texSlot = 0; // TMapFresnel slot for CarGlassPass1, or first D3D_SIT_TEXTURE slot for ToneMapLumi
};

constexpr size_t kMaxThreadContexts = 4;
struct ThreadContextShaderSlot {
    ID3D11DeviceContext* ctx = nullptr;
    TrackedPSInfo info{};
};
struct ThreadContextTracker {
    ThreadContextShaderSlot slots[kMaxThreadContexts] = {};
    size_t nextEvict = 0;
};

static SRWLOCK g_trackedPSLock = SRWLOCK_INIT;
static std::unordered_map<ID3D11PixelShader*, TrackedPSInfo> g_trackedPSMap;
static std::atomic<bool> g_hasTrackedShaders{ false };
static std::atomic<uint32_t> g_glassPass1Detected{ 0 };
static std::atomic<uint32_t> g_glassPass2Detected{ 0 };
static std::atomic<uint32_t> g_toneMapLumiDetected{ 0 };
static std::atomic<bool> g_loggedGlassHidden{ false };

static thread_local ThreadContextTracker t_ctxTracker;

inline uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint16_t ReadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline bool RdefStringEquals(const uint8_t* rdef, uint32_t rdefSize, uint32_t strOff, const char* target) {
    if (!target || strOff >= rdefSize) return false;
    const size_t tLen = std::strlen(target);
    if (strOff + tLen >= rdefSize) return false;
    return std::memcmp(rdef + strOff, target, tLen + 1) == 0;
}

bool ClassifyTrackedPixelShader(const void* bytecode, SIZE_T len, TrackedPSKind& outKind, UINT& outTexSlot) {
    outKind = TrackedPSKind::None;
    outTexSlot = 0;
    if (!bytecode || len < 36) return false;

    const auto* bytes = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(bytes, "DXBC", 4) != 0) return false;

    const uint32_t ver1 = ReadU32(bytes + 20);
    const uint32_t totalSize = ReadU32(bytes + 24);
    const uint32_t chunkCount = ReadU32(bytes + 28);
    if (ver1 != 1 || totalSize < 36 || totalSize > len || chunkCount == 0 || chunkCount > 64) {
        return false;
    }
    if (32u + chunkCount * 4u > totalSize) return false;

    for (uint32_t ci = 0; ci < chunkCount; ++ci) {
        const uint32_t off = ReadU32(bytes + 32u + ci * 4u);
        if (off > totalSize - 8u) continue;
        if (std::memcmp(bytes + off, "RDEF", 4) != 0) continue;

        const uint32_t rdefSize = ReadU32(bytes + off + 4u);
        if (rdefSize < 28u || rdefSize > totalSize - (off + 8u)) return false;

        const uint8_t* rdef = bytes + off + 8u;
        const uint32_t cbCount  = ReadU32(rdef + 0);
        const uint32_t cbOffset = ReadU32(rdef + 4);
        const uint32_t rbCount  = ReadU32(rdef + 8);
        const uint32_t rbOffset = ReadU32(rdef + 12);
        const uint16_t version  = ReadU16(rdef + 16);
        const uint16_t progType = ReadU16(rdef + 18);

        if (progType != 0xFFFFu) return false; // Pixel shaders only

        bool hasTranslucent = false;
        bool hasFresnel = false;
        UINT fresnelSlot = 0;
        UINT firstTexSlot = 0xFFFFFFFFu;

        const uint32_t rbStride = (version >= 0x0501u) ? 40u : 32u;
        const uint32_t clampedRb = (std::min)(rbCount, 256u);
        if (rbOffset <= rdefSize) {
            for (uint32_t j = 0; j < clampedRb; ++j) {
                const uint32_t ro = rbOffset + j * rbStride;
                if (ro > rdefSize || rdefSize - ro < 32u) break;
                const uint32_t rnOff = ReadU32(rdef + ro + 0);
                const uint32_t rtype = ReadU32(rdef + ro + 4);
                const uint32_t bindPt = ReadU32(rdef + ro + 20);
                if (rtype == 2u) { // D3D_SIT_TEXTURE
                    if (bindPt < 16u && (firstTexSlot == 0xFFFFFFFFu || bindPt < firstTexSlot)) {
                        firstTexSlot = bindPt;
                    }
                    if (RdefStringEquals(rdef, rdefSize, rnOff, "TMapTranslucent")) {
                        hasTranslucent = true;
                    } else if (RdefStringEquals(rdef, rdefSize, rnOff, "TMapFresnel")) {
                        hasFresnel = true;
                        fresnelSlot = bindPt;
                    }
                }
            }
        }

        if (hasTranslucent && hasFresnel && fresnelSlot < 16u) {
            outKind = TrackedPSKind::CarGlassPass1;
            outTexSlot = fresnelSlot;
            return true;
        }

        if (cbOffset <= rdefSize) {
            const uint32_t varStride = (version >= 0x0500u) ? 40u : 24u;
            const uint32_t clampedCb = (std::min)(cbCount, 64u);
            for (uint32_t j = 0; j < clampedCb; ++j) {
                const uint32_t co = cbOffset + j * 24u;
                if (co > rdefSize || rdefSize - co < 24u) break;
                const uint32_t varCnt = (std::min)(ReadU32(rdef + co + 4u), 256u);
                const uint32_t varOffset = ReadU32(rdef + co + 8u);
                if (varOffset > rdefSize) continue;
                for (uint32_t k = 0; k < varCnt; ++k) {
                    const uint32_t vo = varOffset + k * varStride;
                    if (vo > rdefSize || rdefSize - vo < 24u) break;
                    const uint32_t vnOff = ReadU32(rdef + vo + 0);
                    if (!hasTranslucent &&
                        (RdefStringEquals(rdef, rdefSize, vnOff, "g_GbxDraw_TmCarGlass") ||
                         RdefStringEquals(rdef, rdefSize, vnOff, "GbxTmCarGlassP2S1"))) {
                        outKind = TrackedPSKind::CarGlassPass2;
                        outTexSlot = 0;
                        return true;
                    }
                    if (RdefStringEquals(rdef, rdefSize, vnOff, "LumiVect_Epsilon")) {
                        outKind = TrackedPSKind::ToneMapLumi;
                        outTexSlot = (firstTexSlot < 16u) ? firstTexSlot : 0u;
                        return true;
                    }
                }
            }
        }
        return false;
    }
    return false;
}

inline TrackedPSInfo GetContextPixelShaderInfo(ID3D11DeviceContext* ctx) {
    if (!ctx) return {};
    for (size_t i = 0; i < kMaxThreadContexts; ++i) {
        if (t_ctxTracker.slots[i].ctx == ctx) {
            return t_ctxTracker.slots[i].info;
        }
    }
    return {};
}

inline void SetContextPixelShaderInfo(ID3D11DeviceContext* ctx, TrackedPSInfo info) {
    if (!ctx) return;
    for (size_t i = 0; i < kMaxThreadContexts; ++i) {
        if (t_ctxTracker.slots[i].ctx == ctx) {
            t_ctxTracker.slots[i].info = info;
            return;
        }
    }
    for (size_t i = 0; i < kMaxThreadContexts; ++i) {
        if (!t_ctxTracker.slots[i].ctx) {
            t_ctxTracker.slots[i].ctx = ctx;
            t_ctxTracker.slots[i].info = info;
            return;
        }
    }
    const size_t slot = t_ctxTracker.nextEvict++ % kMaxThreadContexts;
    t_ctxTracker.slots[slot].ctx = ctx;
    t_ctxTracker.slots[slot].info = info;
}

bool HookVtableSlot(void** vtable, size_t index, void* detour, void** origOut, const char* name, bool critical) {
    void* target = vtable[index];
    MH_STATUS st = MH_CreateHook(target, detour, origOut);
    if (st == MH_OK || st == MH_ERROR_ALREADY_CREATED) {
        MH_EnableHook(target);
        LOG("Hooked %s (%p)", name, target);
        return true;
    }
    LOG("%s: Failed to hook %s (status=%d)", critical ? "ERROR" : "WARNING", name, static_cast<int>(st));
    return false;
}

class ScopedFlag {
public:
    explicit ScopedFlag(bool& flag) : m_flag(flag), m_prev(flag) {
        m_flag = true;
    }
    ~ScopedFlag() {
        m_flag = m_prev;
    }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
private:
    bool& m_flag;
    bool m_prev;
};

struct alignas(16) ExpMaskCBData {
    float nearZ;
    float farZ;
    float zMode;
    float cutoffM;
    float invBiasScale;
    float srcW;
    float srcH;
    float depthW;
    float depthH;
    float useDepthMask;
    float pad0;
    float pad1;
};
static_assert(sizeof(ExpMaskCBData) == 48, "ExpMaskCBData size mismatch");

const char* g_expVS = R"(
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

const char* g_expTilePS = R"(
Texture2D<float4> srcTex : register(t0);
#ifdef MSAA_DEPTH
Texture2DMS<float> depthTex : register(t1);
#else
Texture2D<float> depthTex : register(t1);
#endif
cbuffer ExpMaskCB : register(b0) {
    float nearZ;
    float farZ;
    float zMode;
    float cutoffM;
    float invBiasScale;
    float srcW;
    float srcH;
    float depthW;
    float depthH;
    float useDepthMask;
    float pad0;
    float pad1;
};
float ComputeLinearZ(float d) {
    float n = max(nearZ, 0.005f);
    float f = max(farZ, n + 10.0f);
    if (zMode > 1.5f) {
        float A = n / (n - f);
        float B = (n * f) / (f - n);
        return B / max(d - A, 1e-6f);
    }
    float A = f / (f - n);
    float B = (n * f) / (f - n);
    return B / max(A - d, 1e-6f);
}
float SampleDepthAtUV(float2 uv) {
    int2 dc = int2(clamp(floor(uv * float2(depthW, depthH)), float2(0.0f, 0.0f), float2(depthW - 1.0f, depthH - 1.0f)));
#ifdef MSAA_DEPTH
    return depthTex.Load(dc, 0);
#else
    return depthTex.Load(int3(dc, 0));
#endif
}
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 tileIdx = floor(pos.xy);
    float sumLogL = 0.0f;
    float sumW = 0.0f;
    float allLogL = 0.0f;
    [unroll]
    for (int j = 0; j < 4; ++j) {
        [unroll]
        for (int i = 0; i < 4; ++i) {
            float2 suv = (tileIdx + float2((i + 0.5f) * 0.25f, (j + 0.5f) * 0.25f)) / 16.0f;
            int2 sc = int2(clamp(floor(suv * float2(srcW, srcH)), float2(0.0f, 0.0f), float2(srcW - 1.0f, srcH - 1.0f)));
            float3 rgb = max(srcTex.Load(int3(sc, 0)).rgb, 0.0f);
            float L = max(dot(rgb, float3(0.27f, 0.67f, 0.06f)), 1e-4f);
            float logL = log2(L);
            float lz = ComputeLinearZ(SampleDepthAtUV(suv));
            float w = smoothstep(cutoffM - 0.20f, cutoffM + 0.10f, lz);
            sumLogL += w * logL;
            sumW += w;
            allLogL += logL;
        }
    }
    return float4(sumLogL, sumW, allLogL, 16.0f);
}
)";

const char* g_expAvgPS = R"(
Texture2D<float4> tileTex : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float totLogL = 0.0f;
    float totW = 0.0f;
    float totAllLogL = 0.0f;
    float totAllCnt = 0.0f;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            float4 t = tileTex.Load(int3(x, y, 0));
            totLogL += t.x;
            totW += t.y;
            totAllLogL += t.z;
            totAllCnt += t.w;
        }
    }
    float outsideLumi = 0.5f;
    if (totW > 0.5f) {
        outsideLumi = exp2(totLogL / totW);
    } else {
        outsideLumi = clamp(exp2(totAllLogL / max(totAllCnt, 1.0f)), 0.15f, 2.0f);
    }
    return float4(outsideLumi, outsideLumi, outsideLumi, 1.0f);
}
)";

const char* g_expApplyPS = R"(
Texture2D<float4> srcTex : register(t0);
#ifndef FALLBACK_MODE
#ifdef MSAA_DEPTH
Texture2DMS<float> depthTex : register(t1);
#else
Texture2D<float> depthTex : register(t1);
#endif
Texture2D<float4> avgTex : register(t2);
#endif
cbuffer ExpMaskCB : register(b0) {
    float nearZ;
    float farZ;
    float zMode;
    float cutoffM;
    float invBiasScale;
    float srcW;
    float srcH;
    float depthW;
    float depthH;
    float useDepthMask;
    float pad0;
    float pad1;
};
#ifndef FALLBACK_MODE
float ComputeLinearZ(float d) {
    float n = max(nearZ, 0.005f);
    float f = max(farZ, n + 10.0f);
    if (zMode > 1.5f) {
        float A = n / (n - f);
        float B = (n * f) / (f - n);
        return B / max(d - A, 1e-6f);
    }
    float A = f / (f - n);
    float B = (n * f) / (f - n);
    return B / max(A - d, 1e-6f);
}
float SampleDepthAtUV(float2 uv) {
    int2 dc = int2(clamp(floor(uv * float2(depthW, depthH)), float2(0.0f, 0.0f), float2(depthW - 1.0f, depthH - 1.0f)));
#ifdef MSAA_DEPTH
    return depthTex.Load(dc, 0);
#else
    return depthTex.Load(int3(dc, 0));
#endif
}
#endif
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    int2 sc = int2(clamp(floor(pos.xy), float2(0.0f, 0.0f), float2(srcW - 1.0f, srcH - 1.0f)));
    float4 hdr = srcTex.Load(int3(sc, 0));
    float3 outRgb = hdr.rgb;
#ifndef FALLBACK_MODE
    if (useDepthMask > 0.5f) {
        float2 pixUV = pos.xy / float2(srcW, srcH);
        float lz = ComputeLinearZ(SampleDepthAtUV(pixUV));
        float w = smoothstep(cutoffM - 0.20f, cutoffM + 0.10f, lz);
        float outsideLumi = avgTex.Load(int3(0, 0, 0)).r;
        outRgb = lerp(float3(outsideLumi, outsideLumi, outsideLumi), outRgb, w);
    }
#else
    if (useDepthMask > 0.5f) {
        float l = dot(max(outRgb, 0.0f), float3(0.27f, 0.67f, 0.06f));
        if (l < 0.12f) {
            outRgb += (0.12f - l);
        }
    }
#endif
    outRgb *= invBiasScale;
    return float4(outRgb, hdr.a);
}
)";

static SRWLOCK g_sceneDepthLock = SRWLOCK_INIT;
static ID3D11Texture2D* g_sceneDepthTex = nullptr;
static ID3D11ShaderResourceView* g_sceneDepthSRV = nullptr;
static UINT g_sceneDepthW = 0;
static UINT g_sceneDepthH = 0;
static UINT g_sceneDepthSamples = 1;
static DXGI_FORMAT g_sceneDepthFmt = DXGI_FORMAT_UNKNOWN;
static bool g_sceneDepthHasSRV = false;
static std::atomic<bool> g_loggedDepthSRV{ false };
static std::atomic<bool> g_loggedDepthFallback{ false };
static std::atomic<bool> g_loggedCockpitExpActive{ false };

struct CockpitExpResources {
    ID3D11Device* dev = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* psTile = nullptr;
    ID3D11PixelShader* psTileMS = nullptr;
    ID3D11PixelShader* psAvg = nullptr;
    ID3D11PixelShader* psApply = nullptr;
    ID3D11PixelShader* psApplyMS = nullptr;
    ID3D11PixelShader* psFallback = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11Texture2D* tileTex = nullptr;
    ID3D11RenderTargetView* tileRTV = nullptr;
    ID3D11ShaderResourceView* tileSRV = nullptr;
    ID3D11Texture2D* avgTex = nullptr;
    ID3D11RenderTargetView* avgRTV = nullptr;
    ID3D11ShaderResourceView* avgSRV = nullptr;
    ID3D11Texture2D* maskTex = nullptr;
    ID3D11RenderTargetView* maskRTV = nullptr;
    ID3D11ShaderResourceView* maskSRV = nullptr;
    UINT maskW = 0;
    UINT maskH = 0;
    DXGI_FORMAT maskFmt = DXGI_FORMAT_UNKNOWN;
    bool failed = false;
};

static SRWLOCK g_expResLock = SRWLOCK_INIT;
static CockpitExpResources g_expRes;

void ReleaseMaskTargetOnlyLocked() {
    if (g_expRes.maskSRV) { g_expRes.maskSRV->Release(); g_expRes.maskSRV = nullptr; }
    if (g_expRes.maskRTV) { g_expRes.maskRTV->Release(); g_expRes.maskRTV = nullptr; }
    if (g_expRes.maskTex) { g_expRes.maskTex->Release(); g_expRes.maskTex = nullptr; }
    g_expRes.maskW = 0;
    g_expRes.maskH = 0;
    g_expRes.maskFmt = DXGI_FORMAT_UNKNOWN;
}

void ReleaseCockpitExpResLocked() {
    ReleaseMaskTargetOnlyLocked();
    if (g_expRes.avgSRV)     { g_expRes.avgSRV->Release(); g_expRes.avgSRV = nullptr; }
    if (g_expRes.avgRTV)     { g_expRes.avgRTV->Release(); g_expRes.avgRTV = nullptr; }
    if (g_expRes.avgTex)     { g_expRes.avgTex->Release(); g_expRes.avgTex = nullptr; }
    if (g_expRes.tileSRV)    { g_expRes.tileSRV->Release(); g_expRes.tileSRV = nullptr; }
    if (g_expRes.tileRTV)    { g_expRes.tileRTV->Release(); g_expRes.tileRTV = nullptr; }
    if (g_expRes.tileTex)    { g_expRes.tileTex->Release(); g_expRes.tileTex = nullptr; }
    if (g_expRes.cb)         { g_expRes.cb->Release(); g_expRes.cb = nullptr; }
    if (g_expRes.blend)      { g_expRes.blend->Release(); g_expRes.blend = nullptr; }
    if (g_expRes.dss)        { g_expRes.dss->Release(); g_expRes.dss = nullptr; }
    if (g_expRes.rs)         { g_expRes.rs->Release(); g_expRes.rs = nullptr; }
    if (g_expRes.psFallback) { g_expRes.psFallback->Release(); g_expRes.psFallback = nullptr; }
    if (g_expRes.psApplyMS)  { g_expRes.psApplyMS->Release(); g_expRes.psApplyMS = nullptr; }
    if (g_expRes.psApply)    { g_expRes.psApply->Release(); g_expRes.psApply = nullptr; }
    if (g_expRes.psAvg)      { g_expRes.psAvg->Release(); g_expRes.psAvg = nullptr; }
    if (g_expRes.psTileMS)   { g_expRes.psTileMS->Release(); g_expRes.psTileMS = nullptr; }
    if (g_expRes.psTile)     { g_expRes.psTile->Release(); g_expRes.psTile = nullptr; }
    if (g_expRes.vs)         { g_expRes.vs->Release(); g_expRes.vs = nullptr; }
    if (g_expRes.dev)        { g_expRes.dev->Release(); g_expRes.dev = nullptr; }
    g_expRes.failed = false;
}

void ReleaseCockpitExposureResources() {
    AcquireSRWLockExclusive(&g_sceneDepthLock);
    if (g_sceneDepthSRV) { g_sceneDepthSRV->Release(); g_sceneDepthSRV = nullptr; }
    if (g_sceneDepthTex) { g_sceneDepthTex->Release(); g_sceneDepthTex = nullptr; }
    g_sceneDepthW = 0;
    g_sceneDepthH = 0;
    g_sceneDepthSamples = 1;
    g_sceneDepthFmt = DXGI_FORMAT_UNKNOWN;
    g_sceneDepthHasSRV = false;
    ReleaseSRWLockExclusive(&g_sceneDepthLock);

    AcquireSRWLockExclusive(&g_expResLock);
    ReleaseCockpitExpResLocked();
    ReleaseSRWLockExclusive(&g_expResLock);
}

bool CompileShaderHelper(const char* src, const char* dbg, const char* prof,
                         const D3D_SHADER_MACRO* macros, ID3DBlob** outBlob) {
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), dbg, macros, nullptr, "main", prof, 0, 0, outBlob, &err);
    if (FAILED(hr)) {
        LOG("ERROR: %s compile failed: %s", dbg,
            err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown");
        if (err) err->Release();
        return false;
    }
    if (err) err->Release();
    return true;
}

bool CreateRT2D(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                ID3D11Texture2D** outTex, ID3D11RenderTargetView** outRTV, ID3D11ShaderResourceView** outSRV) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, outTex)) || !*outTex) return false;
    if (FAILED(dev->CreateRenderTargetView(*outTex, nullptr, outRTV)) || !*outRTV) return false;
    if (FAILED(dev->CreateShaderResourceView(*outTex, nullptr, outSRV)) || !*outSRV) return false;
    return true;
}

bool EnsureCockpitExpStaticResourcesLocked(ID3D11Device* dev) {
    if (!dev) return false;
    if (g_expRes.dev == dev && !g_expRes.failed && g_expRes.vs && g_expRes.psFallback) {
        return true;
    }
    if (g_expRes.dev != dev) {
        ReleaseCockpitExpResLocked();
        g_expRes.dev = dev;
        g_expRes.dev->AddRef();
    } else if (g_expRes.failed) {
        return false;
    }

    auto createPS = [&](const char* src, const char* name, const D3D_SHADER_MACRO* macros, ID3D11PixelShader** outPS) -> bool {
        ID3DBlob* b = nullptr;
        if (!CompileShaderHelper(src, name, "ps_5_0", macros, &b)) return false;
        HRESULT hr = dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, outPS);
        b->Release();
        return SUCCEEDED(hr) && *outPS;
    };

    ID3DBlob* vsB = nullptr;
    if (!CompileShaderHelper(g_expVS, "TM2VR_ExpVS", "vs_5_0", nullptr, &vsB)) {
        g_expRes.failed = true;
        return false;
    }
    HRESULT hr = dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &g_expRes.vs);
    vsB->Release();
    if (FAILED(hr) || !g_expRes.vs) {
        g_expRes.failed = true;
        return false;
    }

    const D3D_SHADER_MACRO mMsaa[] = { { "MSAA_DEPTH", "1" }, { nullptr, nullptr } };
    const D3D_SHADER_MACRO mFallback[] = { { "FALLBACK_MODE", "1" }, { nullptr, nullptr } };
    if (!createPS(g_expTilePS,  "TM2VR_ExpTilePS",     nullptr,   &g_expRes.psTile) ||
        !createPS(g_expTilePS,  "TM2VR_ExpTileMS_PS",  mMsaa,     &g_expRes.psTileMS) ||
        !createPS(g_expAvgPS,   "TM2VR_ExpAvgPS",      nullptr,   &g_expRes.psAvg) ||
        !createPS(g_expApplyPS, "TM2VR_ExpApplyPS",    nullptr,   &g_expRes.psApply) ||
        !createPS(g_expApplyPS, "TM2VR_ExpApplyMS_PS", mMsaa,     &g_expRes.psApplyMS) ||
        !createPS(g_expApplyPS, "TM2VR_ExpFallbackPS", mFallback, &g_expRes.psFallback)) {
        g_expRes.failed = true;
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(dev->CreateRasterizerState(&rd, &g_expRes.rs))) {
        g_expRes.failed = true;
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(dev->CreateDepthStencilState(&dsd, &g_expRes.dss))) {
        g_expRes.failed = true;
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bd, &g_expRes.blend))) {
        g_expRes.failed = true;
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(ExpMaskCBData);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &g_expRes.cb))) {
        g_expRes.failed = true;
        return false;
    }

    if (!CreateRT2D(dev, 16u, 16u, DXGI_FORMAT_R16G16B16A16_FLOAT,
                    &g_expRes.tileTex, &g_expRes.tileRTV, &g_expRes.tileSRV) ||
        !CreateRT2D(dev, 1u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT,
                    &g_expRes.avgTex, &g_expRes.avgRTV, &g_expRes.avgSRV)) {
        g_expRes.failed = true;
        return false;
    }

    return true;
}

class ExpStateBackup {
public:
    explicit ExpStateBackup(ID3D11DeviceContext* ctx) : m_ctx(ctx) {
        if (!m_ctx) return;
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, &m_dsv);
        m_ctx->RSGetViewports(&m_numVp, m_vps);
        m_ctx->RSGetState(&m_rs);
        m_ctx->OMGetBlendState(&m_bs, m_bf, &m_sm);
        m_ctx->OMGetDepthStencilState(&m_dss, &m_sref);
        m_ctx->VSGetShader(&m_vs, nullptr, nullptr);
        m_ctx->PSGetShader(&m_ps, nullptr, nullptr);
        m_ctx->GSGetShader(&m_gs, nullptr, nullptr);
        m_ctx->HSGetShader(&m_hs, nullptr, nullptr);
        m_ctx->DSGetShader(&m_ds, nullptr, nullptr);
        m_ctx->IAGetInputLayout(&m_il);
        m_ctx->IAGetPrimitiveTopology(&m_topo);
        m_ctx->PSGetShaderResources(0, 3, m_srvs);
        m_ctx->PSGetConstantBuffers(0, 1, &m_cb);
    }

    ~ExpStateBackup() {
        if (!m_ctx) return;
        ID3D11ShaderResourceView* nullSrvs[3] = {};
        m_ctx->PSSetShaderResources(0, 3, nullSrvs);

        if (g_originalOMSetRenderTargets) {
            g_originalOMSetRenderTargets(m_ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
        } else {
            m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
        }
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (m_rtvs[i]) m_rtvs[i]->Release();
        }
        if (m_dsv) m_dsv->Release();

        m_ctx->RSSetViewports(m_numVp, m_vps);
        m_ctx->RSSetState(m_rs);
        if (m_rs) m_rs->Release();

        D3D11Hook::CallOriginalOMSetBlendState(m_ctx, m_bs, m_bf, m_sm);
        if (m_bs) m_bs->Release();

        m_ctx->OMSetDepthStencilState(m_dss, m_sref);
        if (m_dss) m_dss->Release();

        m_ctx->VSSetShader(m_vs, nullptr, 0);
        if (m_vs) m_vs->Release();
        if (g_originalPSSetShader) {
            g_originalPSSetShader(m_ctx, m_ps, nullptr, 0);
        } else {
            m_ctx->PSSetShader(m_ps, nullptr, 0);
        }
        if (m_ps) m_ps->Release();
        m_ctx->GSSetShader(m_gs, nullptr, 0);
        if (m_gs) m_gs->Release();
        m_ctx->HSSetShader(m_hs, nullptr, 0);
        if (m_hs) m_hs->Release();
        m_ctx->DSSetShader(m_ds, nullptr, 0);
        if (m_ds) m_ds->Release();

        m_ctx->IASetInputLayout(m_il);
        if (m_il) m_il->Release();
        m_ctx->IASetPrimitiveTopology(m_topo);

        m_ctx->PSSetShaderResources(0, 3, m_srvs);
        for (UINT i = 0; i < 3; ++i) {
            if (m_srvs[i]) m_srvs[i]->Release();
        }
        m_ctx->PSSetConstantBuffers(0, 1, &m_cb);
        if (m_cb) m_cb->Release();
    }

    ExpStateBackup(const ExpStateBackup&) = delete;
    ExpStateBackup& operator=(const ExpStateBackup&) = delete;

private:
    ID3D11DeviceContext* m_ctx = nullptr;
    ID3D11RenderTargetView* m_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* m_dsv = nullptr;
    UINT m_numVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT m_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11BlendState* m_bs = nullptr;
    FLOAT m_bf[4] = {};
    UINT m_sm = 0xFFFFFFFFu;
    ID3D11DepthStencilState* m_dss = nullptr;
    UINT m_sref = 0;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11GeometryShader* m_gs = nullptr;
    ID3D11HullShader* m_hs = nullptr;
    ID3D11DomainShader* m_ds = nullptr;
    ID3D11InputLayout* m_il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY m_topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11ShaderResourceView* m_srvs[3] = {};
    ID3D11Buffer* m_cb = nullptr;
};

template <typename DrawFn>
bool ApplyCockpitExposureFilter(ID3D11DeviceContext* ctx, TrackedPSInfo psInfo, DrawFn&& drawFn) {
    if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        !g_originalOMSetRenderTargets || !g_originalPSSetShader || !g_originalDraw) {
        return false;
    }

    const bool fixOn = GetFixCockpitAutoExposureAtomic().load(std::memory_order_relaxed);
    const float biasEV = std::clamp(GetCockpitExposureBiasAtomic().load(std::memory_order_relaxed), -1.5f, 1.5f);
    if (!fixOn && std::fabs(biasEV) <= 0.01f) return false;

    ID3D11ShaderResourceView* origSrcSRV = nullptr;
    ctx->PSGetShaderResources(psInfo.texSlot, 1, &origSrcSRV);
    if (!origSrcSRV) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC origSrvDesc{};
    origSrcSRV->GetDesc(&origSrvDesc);
    if (origSrvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
        origSrcSRV->Release();
        return false;
    }

    ID3D11Resource* srcRes = nullptr;
    origSrcSRV->GetResource(&srcRes);
    ID3D11Texture2D* srcTex = nullptr;
    if (!srcRes || FAILED(srcRes->QueryInterface(IID_PPV_ARGS(&srcTex))) || !srcTex) {
        if (srcRes) srcRes->Release();
        origSrcSRV->Release();
        return false;
    }
    srcRes->Release();

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcTex->GetDesc(&srcDesc);
    if (srcDesc.Width < 640u || srcDesc.Height < 360u || srcDesc.SampleDesc.Count != 1u || srcDesc.ArraySize != 1u) {
        srcTex->Release();
        origSrcSRV->Release();
        return false;
    }

    ID3D11ShaderResourceView* depthSRV = nullptr;
    UINT depthW = 0, depthH = 0, depthSamples = 1;
    bool hasDepthSRV = false;
    AcquireSRWLockShared(&g_sceneDepthLock);
    if (g_sceneDepthHasSRV && g_sceneDepthSRV) {
        depthSRV = g_sceneDepthSRV;
        depthSRV->AddRef();
        depthW = g_sceneDepthW;
        depthH = g_sceneDepthH;
        depthSamples = g_sceneDepthSamples;
        hasDepthSRV = true;
    }
    ReleaseSRWLockShared(&g_sceneDepthLock);

    if (hasDepthSRV && (srcDesc.Width * 2u < depthW || srcDesc.Height * 2u < depthH)) {
        depthSRV->Release();
        srcTex->Release();
        origSrcSRV->Release();
        return false;
    }

    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    if (!dev) {
        if (depthSRV) depthSRV->Release();
        srcTex->Release();
        origSrcSRV->Release();
        return false;
    }

    ID3D11ShaderResourceView* maskSRV = nullptr;
    bool prepared = false;

    {
        ScopedFlag xrGuard(t_inOpenXRCall);
        AcquireSRWLockExclusive(&g_expResLock);

        if (srcTex != g_expRes.maskTex && EnsureCockpitExpStaticResourcesLocked(dev)) {
            DXGI_FORMAT targetFmt = origSrvDesc.Format;
            UINT fmtSupp = 0;
            if (targetFmt == DXGI_FORMAT_UNKNOWN ||
                FAILED(dev->CheckFormatSupport(targetFmt, &fmtSupp)) ||
                (fmtSupp & D3D11_FORMAT_SUPPORT_RENDER_TARGET) == 0 ||
                (fmtSupp & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0) {
                targetFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
            }

            bool maskReady = (g_expRes.maskTex != nullptr && g_expRes.maskRTV != nullptr && g_expRes.maskSRV != nullptr &&
                              g_expRes.maskW == srcDesc.Width && g_expRes.maskH == srcDesc.Height && g_expRes.maskFmt == targetFmt);
            if (!maskReady) {
                ReleaseMaskTargetOnlyLocked();
                maskReady = CreateRT2D(dev, srcDesc.Width, srcDesc.Height, targetFmt,
                                       &g_expRes.maskTex, &g_expRes.maskRTV, &g_expRes.maskSRV);
                if (maskReady) {
                    g_expRes.maskW = srcDesc.Width;
                    g_expRes.maskH = srcDesc.Height;
                    g_expRes.maskFmt = targetFmt;
                } else {
                    ReleaseMaskTargetOnlyLocked();
                }
            }

            if (maskReady) {
                float nearZ = 0.03f, farZ = 50000.0f;
                uint32_t zMode = 2u;
                GameHooks::GetLastSceneDepthParams(nearZ, farZ, zMode);

                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(ctx->Map(g_expRes.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                    auto* p = static_cast<ExpMaskCBData*>(mapped.pData);
                    p->nearZ        = (std::max)(nearZ, 0.005f);
                    p->farZ         = (std::max)(farZ, p->nearZ + 10.0f);
                    p->zMode        = static_cast<float>(zMode);
                    p->cutoffM      = 1.85f;
                    p->invBiasScale = std::pow(2.0f, -biasEV);
                    p->srcW         = static_cast<float>(srcDesc.Width);
                    p->srcH         = static_cast<float>(srcDesc.Height);
                    p->depthW       = static_cast<float>(hasDepthSRV ? depthW : srcDesc.Width);
                    p->depthH       = static_cast<float>(hasDepthSRV ? depthH : srcDesc.Height);
                    p->useDepthMask = fixOn ? 1.0f : 0.0f;
                    p->pad0         = 0.0f;
                    p->pad1         = 0.0f;
                    ctx->Unmap(g_expRes.cb, 0);

                    ExpStateBackup stateGuard(ctx);

                    ctx->IASetInputLayout(nullptr);
                    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    ctx->VSSetShader(g_expRes.vs, nullptr, 0);
                    ctx->GSSetShader(nullptr, nullptr, 0);
                    ctx->HSSetShader(nullptr, nullptr, 0);
                    ctx->DSSetShader(nullptr, nullptr, 0);
                    ctx->RSSetState(g_expRes.rs);
                    ctx->OMSetDepthStencilState(g_expRes.dss, 0);
                    const float bf[4] = { 0, 0, 0, 0 };
                    D3D11Hook::CallOriginalOMSetBlendState(ctx, g_expRes.blend, bf, 0xFFFFFFFFu);
                    ctx->PSSetConstantBuffers(0, 1, &g_expRes.cb);

                    auto setVp = [&](UINT w, UINT h) {
                        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f };
                        ctx->RSSetViewports(1, &vp);
                    };

                    if (hasDepthSRV && fixOn) {
                        const bool isMs = (depthSamples > 1u);
                        ID3D11ShaderResourceView* null3[3] = {};

                        // Pass 1: 16x16 outside-the-cockpit geometric-mean tile reduction
                        ctx->PSSetShaderResources(0, 3, null3);
                        g_originalOMSetRenderTargets(ctx, 1, &g_expRes.tileRTV, nullptr);
                        setVp(16u, 16u);
                        g_originalPSSetShader(ctx, isMs ? g_expRes.psTileMS : g_expRes.psTile, nullptr, 0);
                        ID3D11ShaderResourceView* srvs1[2] = { origSrcSRV, depthSRV };
                        ctx->PSSetShaderResources(0, 2, srvs1);
                        g_originalDraw(ctx, 3, 0);

                        // Pass 2: 1x1 global geometric-mean luminance
                        ctx->PSSetShaderResources(0, 3, null3);
                        g_originalOMSetRenderTargets(ctx, 1, &g_expRes.avgRTV, nullptr);
                        setVp(1u, 1u);
                        g_originalPSSetShader(ctx, g_expRes.psAvg, nullptr, 0);
                        ctx->PSSetShaderResources(0, 1, &g_expRes.tileSRV);
                        g_originalDraw(ctx, 3, 0);

                        // Pass 3: full-res depth-masked HDR pre-filter + exposure bias
                        ctx->PSSetShaderResources(0, 3, null3);
                        g_originalOMSetRenderTargets(ctx, 1, &g_expRes.maskRTV, nullptr);
                        setVp(srcDesc.Width, srcDesc.Height);
                        g_originalPSSetShader(ctx, isMs ? g_expRes.psApplyMS : g_expRes.psApply, nullptr, 0);
                        ID3D11ShaderResourceView* srvs3[3] = { origSrcSRV, depthSRV, g_expRes.avgSRV };
                        ctx->PSSetShaderResources(0, 3, srvs3);
                        g_originalDraw(ctx, 3, 0);
                        ctx->PSSetShaderResources(0, 3, null3);
                    } else {
                        // Fallback single-pass dark-floor + exposure bias
                        ID3D11ShaderResourceView* null3[3] = {};
                        ctx->PSSetShaderResources(0, 3, null3);
                        g_originalOMSetRenderTargets(ctx, 1, &g_expRes.maskRTV, nullptr);
                        setVp(srcDesc.Width, srcDesc.Height);
                        g_originalPSSetShader(ctx, g_expRes.psFallback, nullptr, 0);
                        ctx->PSSetShaderResources(0, 1, &origSrcSRV);
                        g_originalDraw(ctx, 3, 0);
                        ctx->PSSetShaderResources(0, 3, null3);
                    }

                    maskSRV = g_expRes.maskSRV;
                    maskSRV->AddRef();
                    prepared = true;

                    if (!g_loggedCockpitExpActive.exchange(true, std::memory_order_relaxed)) {
                        LOG("Depth-masked cockpit auto-exposure active (src=%ux%u, depth=%ux%u msaa=%u, zMode=%u, hasDepthSRV=%d)",
                            srcDesc.Width, srcDesc.Height, depthW, depthH, depthSamples, zMode, hasDepthSRV ? 1 : 0);
                    }
                }
            }
        }

        ReleaseSRWLockExclusive(&g_expResLock);
    }

    dev->Release();
    if (depthSRV) depthSRV->Release();
    srcTex->Release();

    if (prepared && maskSRV) {
        ctx->PSSetShaderResources(psInfo.texSlot, 1, &maskSRV);
        drawFn();
        ctx->PSSetShaderResources(psInfo.texSlot, 1, &origSrcSRV);
        maskSRV->Release();
        origSrcSRV->Release();
        return true;
    }

    if (maskSRV) maskSRV->Release();
    origSrcSRV->Release();
    return false;
}

template <typename DrawFn>
void ExecuteWithShaderFilters(ID3D11DeviceContext* ctx, DrawFn&& drawFn) {
    if (!ctx || D3D11Hook::IsInOpenXRCall() || !GameHooks::IsInRace()) {
        drawFn();
        return;
    }

    const TrackedPSInfo info = GetContextPixelShaderInfo(ctx);
    if (info.kind == TrackedPSKind::None) {
        drawFn();
        return;
    }

    if (!OpenXRManager::Get().IsInitialized()) {
        drawFn();
        return;
    }

    const int preset = GetActivePresetAtomic().load(std::memory_order_relaxed);
    if (info.kind == TrackedPSKind::CarGlassPass1 || info.kind == TrackedPSKind::CarGlassPass2) {
        if (!GetDisableCarGlassReflectionsAtomic().load(std::memory_order_relaxed) || preset < 0 || preset > 3) {
            drawFn();
            return;
        }
        if (!g_loggedGlassHidden.exchange(true, std::memory_order_relaxed)) {
            LOG("Disabled car window glass rendering in Cockpit/Hood VR mode (preset=%d, skipped CarGlass Pass1 & Pass2)", preset);
        }
        return;
    }

    if (info.kind == TrackedPSKind::ToneMapLumi) {
        if (IsCockpitCameraPreset(preset) && OpenXRManager::Get().IsStereoOverrideActive() &&
            !GameHooks::IsRearMirrorPassActive()) {
            if (ApplyCockpitExposureFilter(ctx, info, drawFn)) {
                return;
            }
        }
        drawFn();
        return;
    }

    drawFn();
}

HRESULT STDMETHODCALLTYPE Hooked_CreatePixelShader(ID3D11Device* dev, const void* pShaderBytecode, SIZE_T BytecodeLength,
                                                  ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader) {
    HRESULT hr = g_originalCreatePixelShader(dev, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
    if (SUCCEEDED(hr) && ppPixelShader && *ppPixelShader && !D3D11Hook::IsInOpenXRCall()) {
        TrackedPSKind kind = TrackedPSKind::None;
        UINT texSlot = 0;
        const bool tracked = ClassifyTrackedPixelShader(pShaderBytecode, BytecodeLength, kind, texSlot);

        AcquireSRWLockExclusive(&g_trackedPSLock);
        if (tracked && kind != TrackedPSKind::None) {
            g_trackedPSMap[*ppPixelShader] = { kind, texSlot };
            ReleaseSRWLockExclusive(&g_trackedPSLock);
            g_hasTrackedShaders.store(true, std::memory_order_release);

            if (kind == TrackedPSKind::CarGlassPass1) {
                uint32_t n = g_glassPass1Detected.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 2) {
                    LOG("Detected CarGlass Pass1 pixel shader #%u (%p, TMapFresnel=t%u)", n, *ppPixelShader, texSlot);
                }
            } else if (kind == TrackedPSKind::CarGlassPass2) {
                uint32_t n = g_glassPass2Detected.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 2) {
                    LOG("Detected CarGlass Pass2 reflection pixel shader #%u (%p)", n, *ppPixelShader);
                }
            } else if (kind == TrackedPSKind::ToneMapLumi) {
                uint32_t n = g_toneMapLumiDetected.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 3) {
                    LOG("Detected ToneMap luminance pixel shader #%u (%p, srcTex=t%u)", n, *ppPixelShader, texSlot);
                }
            }
        } else {
            g_trackedPSMap.erase(*ppPixelShader);
            ReleaseSRWLockExclusive(&g_trackedPSLock);
        }
    }
    return hr;
}

void STDMETHODCALLTYPE Hooked_PSSetShader(ID3D11DeviceContext* ctx, ID3D11PixelShader* pPixelShader,
                                         ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances) {
    g_originalPSSetShader(ctx, pPixelShader, ppClassInstances, NumClassInstances);
    if (!ctx) return;
    if (!pPixelShader || !g_hasTrackedShaders.load(std::memory_order_acquire)) {
        SetContextPixelShaderInfo(ctx, {});
        return;
    }

    TrackedPSInfo found{};
    AcquireSRWLockShared(&g_trackedPSLock);
    auto it = g_trackedPSMap.find(pPixelShader);
    if (it != g_trackedPSMap.end()) {
        found = it->second;
    }
    ReleaseSRWLockShared(&g_trackedPSLock);
    SetContextPixelShaderInfo(ctx, found);
}

void STDMETHODCALLTYPE Hooked_ClearState(ID3D11DeviceContext* ctx) {
    g_originalClearState(ctx);
    SetContextPixelShaderInfo(ctx, {});
}

void STDMETHODCALLTYPE Hooked_DrawIndexed(ID3D11DeviceContext* ctx, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) {
    ExecuteWithShaderFilters(ctx, [&]() {
        g_originalDrawIndexed(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
    });
}

void STDMETHODCALLTYPE Hooked_Draw(ID3D11DeviceContext* ctx, UINT VertexCount, UINT StartVertexLocation) {
    ExecuteWithShaderFilters(ctx, [&]() {
        g_originalDraw(ctx, VertexCount, StartVertexLocation);
    });
}

void STDMETHODCALLTYPE Hooked_DrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT IndexCountPerInstance, UINT InstanceCount,
                                                     UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation) {
    ExecuteWithShaderFilters(ctx, [&]() {
        g_originalDrawIndexedInstanced(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    });
}

void STDMETHODCALLTYPE Hooked_DrawInstanced(ID3D11DeviceContext* ctx, UINT VertexCountPerInstance, UINT InstanceCount,
                                            UINT StartVertexLocation, UINT StartInstanceLocation) {
    ExecuteWithShaderFilters(ctx, [&]() {
        g_originalDrawInstanced(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    });
}

void STDMETHODCALLTYPE Hooked_OMSetRenderTargets(ID3D11DeviceContext* ctx, UINT NumViews,
                                                ID3D11RenderTargetView* const* ppRenderTargetViews,
                                                ID3D11DepthStencilView* pDepthStencilView) {
    g_originalOMSetRenderTargets(ctx, NumViews, ppRenderTargetViews, pDepthStencilView);

    if (!ctx || t_inOpenXRCall || t_inPresent ||
        !pDepthStencilView || NumViews == 0 || !ppRenderTargetViews || !ppRenderTargetViews[0] ||
        GameHooks::IsRearMirrorPassActive() ||
        (!GameHooks::IsInRace() && !OpenXRManager::Get().IsStereoOverrideActive())) {
        return;
    }

    ID3D11Resource* dRes = nullptr;
    pDepthStencilView->GetResource(&dRes);
    if (!dRes) return;
    ID3D11Texture2D* dTex = nullptr;
    if (FAILED(dRes->QueryInterface(IID_PPV_ARGS(&dTex))) || !dTex) {
        dRes->Release();
        return;
    }
    dRes->Release();

    D3D11_TEXTURE2D_DESC dDesc{};
    dTex->GetDesc(&dDesc);
    if (dDesc.Width < 640u || dDesc.Height < 360u || dDesc.ArraySize != 1u ||
        (dDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0) {
        dTex->Release();
        return;
    }

    bool rtvMatches = false;
    ID3D11Resource* rRes = nullptr;
    ppRenderTargetViews[0]->GetResource(&rRes);
    if (rRes) {
        ID3D11Texture2D* rTex = nullptr;
        if (SUCCEEDED(rRes->QueryInterface(IID_PPV_ARGS(&rTex))) && rTex) {
            D3D11_TEXTURE2D_DESC rDesc{};
            rTex->GetDesc(&rDesc);
            rtvMatches = (rDesc.Width == dDesc.Width && rDesc.Height == dDesc.Height && rDesc.ArraySize == 1u);
            rTex->Release();
        }
        rRes->Release();
    }
    if (!rtvMatches) {
        dTex->Release();
        return;
    }

    AcquireSRWLockExclusive(&g_sceneDepthLock);
    if (dTex != g_sceneDepthTex) {
        if (g_sceneDepthSRV) { g_sceneDepthSRV->Release(); g_sceneDepthSRV = nullptr; }
        if (g_sceneDepthTex) { g_sceneDepthTex->Release(); g_sceneDepthTex = nullptr; }
        g_sceneDepthTex = dTex;
        g_sceneDepthTex->AddRef();
        g_sceneDepthW = dDesc.Width;
        g_sceneDepthH = dDesc.Height;
        g_sceneDepthSamples = dDesc.SampleDesc.Count;
        g_sceneDepthFmt = dDesc.Format;
        g_sceneDepthHasSRV = false;

        DXGI_FORMAT srvFmt = DXGI_FORMAT_UNKNOWN;
        switch (dDesc.Format) {
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_D24_UNORM_S8_UINT:
                srvFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                break;
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT:
                srvFmt = DXGI_FORMAT_R32_FLOAT;
                break;
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
                srvFmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
                break;
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_D16_UNORM:
                srvFmt = DXGI_FORMAT_R16_UNORM;
                break;
            default:
                break;
        }

        if ((dDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && srvFmt != DXGI_FORMAT_UNKNOWN) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            if (dev) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
                srvd.Format = srvFmt;
                if (dDesc.SampleDesc.Count > 1u) {
                    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
                } else {
                    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    srvd.Texture2D.MostDetailedMip = 0;
                    srvd.Texture2D.MipLevels = 1;
                }
                if (SUCCEEDED(dev->CreateShaderResourceView(dTex, &srvd, &g_sceneDepthSRV)) && g_sceneDepthSRV) {
                    g_sceneDepthHasSRV = true;
                    if (!g_loggedDepthSRV.exchange(true, std::memory_order_relaxed)) {
                        LOG("Captured main scene depth SRV (%ux%u, msaa=%u, fmt=%d)",
                            dDesc.Width, dDesc.Height, dDesc.SampleDesc.Count, static_cast<int>(dDesc.Format));
                    }
                }
                dev->Release();
            }
        } else if (!g_loggedDepthFallback.exchange(true, std::memory_order_relaxed)) {
            LOG("Scene depth buffer (%ux%u, msaa=%u, fmt=%d) lacks SRV flag; using fallback cockpit exposure filter",
                dDesc.Width, dDesc.Height, dDesc.SampleDesc.Count, static_cast<int>(dDesc.Format));
        }
    }
    ReleaseSRWLockExclusive(&g_sceneDepthLock);
    dTex->Release();
}

void STDMETHODCALLTYPE Hooked_OMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* pBlendState,
                                              const FLOAT BlendFactor[4], UINT SampleMask) {
    if (OpenXRManager::Get().IsCapturingUIOnThisThread(ctx)) {
        ID3D11BlendState* uiState = OpenXRManager::Get().GetUIBlendState(pBlendState);
        if (uiState) {
            g_originalOMSetBlendState(ctx, uiState, BlendFactor, SampleMask);
            return;
        }
    }
    g_originalOMSetBlendState(ctx, pBlendState, BlendFactor, SampleMask);
}

BOOL CALLBACK HookDeviceOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
    auto* dev = static_cast<ID3D11Device*>(param);
    if (!dev) return TRUE;

    void** vtable = *reinterpret_cast<void***>(dev);
    HookVtableSlot(vtable, 15, reinterpret_cast<void*>(Hooked_CreatePixelShader),
                   reinterpret_cast<void**>(&g_originalCreatePixelShader),
                   "ID3D11Device::CreatePixelShader", false);
    return TRUE;
}

BOOL CALLBACK HookContextOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
    auto* ctx = static_cast<ID3D11DeviceContext*>(param);
    if (!ctx) return TRUE;

    void** vtable = *reinterpret_cast<void***>(ctx);
    HookVtableSlot(vtable, 9,   reinterpret_cast<void*>(Hooked_PSSetShader),
                   reinterpret_cast<void**>(&g_originalPSSetShader),
                   "ID3D11DeviceContext::PSSetShader", false);
    HookVtableSlot(vtable, 12,  reinterpret_cast<void*>(Hooked_DrawIndexed),
                   reinterpret_cast<void**>(&g_originalDrawIndexed),
                   "ID3D11DeviceContext::DrawIndexed", false);
    HookVtableSlot(vtable, 13,  reinterpret_cast<void*>(Hooked_Draw),
                   reinterpret_cast<void**>(&g_originalDraw),
                   "ID3D11DeviceContext::Draw", false);
    HookVtableSlot(vtable, 20,  reinterpret_cast<void*>(Hooked_DrawIndexedInstanced),
                   reinterpret_cast<void**>(&g_originalDrawIndexedInstanced),
                   "ID3D11DeviceContext::DrawIndexedInstanced", false);
    HookVtableSlot(vtable, 21,  reinterpret_cast<void*>(Hooked_DrawInstanced),
                   reinterpret_cast<void**>(&g_originalDrawInstanced),
                   "ID3D11DeviceContext::DrawInstanced", false);
    HookVtableSlot(vtable, 33,  reinterpret_cast<void*>(Hooked_OMSetRenderTargets),
                   reinterpret_cast<void**>(&g_originalOMSetRenderTargets),
                   "ID3D11DeviceContext::OMSetRenderTargets", false);
    HookVtableSlot(vtable, 35,  reinterpret_cast<void*>(Hooked_OMSetBlendState),
                   reinterpret_cast<void**>(&g_originalOMSetBlendState),
                   "ID3D11DeviceContext::OMSetBlendState", false);
    HookVtableSlot(vtable, 110, reinterpret_cast<void*>(Hooked_ClearState),
                   reinterpret_cast<void**>(&g_originalClearState),
                   "ID3D11DeviceContext::ClearState", false);
    return TRUE;
}

void EnsureContextHookedFromSwapChain(IDXGISwapChain* pSwapChain) {
    if (!pSwapChain) return;
    ID3D11Device* device = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        D3D11Hook::OnDeviceCreated(device, context);
        if (context) {
            context->Release();
        }
        device->Release();
    }
}

} // namespace

static BOOL CALLBACK InitMinHookOnce(PINIT_ONCE, PVOID, PVOID*) {
    MH_STATUS st = MH_Initialize();
    LOG("MH_Initialize status=%d", static_cast<int>(st));
    return TRUE;
}

namespace D3D11Hook {

void OnDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* immediateContext) {
    if (!IsGameProcess() || IsInOpenXRCall()) return;
    InitOnceExecuteOnce(&g_mhInitOnce, InitMinHookOnce, nullptr, nullptr);
    if (device) {
        InitOnceExecuteOnce(&g_hookDevOnce, HookDeviceOnceCallback, device, nullptr);
    }
    if (immediateContext) {
        InitOnceExecuteOnce(&g_hookCtxOnce, HookContextOnceCallback, immediateContext, nullptr);
    }
}

bool IsGameProcess() {
    char procPath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, procPath, MAX_PATH);
    const char* procName = strrchr(procPath, '\\');
    procName = procName ? procName + 1 : procPath;

    return (_stricmp(procName, "ManiaPlanet.exe") == 0 ||
            _stricmp(procName, "ManiaPlanet32.exe") == 0);
}

bool IsInOpenXRCall() {
    return t_inOpenXRCall;
}

void CallOriginalOMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* state, const FLOAT factor[4], UINT mask) {
    if (!ctx) return;
    if (g_originalOMSetBlendState) {
        g_originalOMSetBlendState(ctx, state, factor, mask);
    } else {
        ctx->OMSetBlendState(state, factor, mask);
    }
}

void EnsureModReady() {
    if (!IsGameProcess()) return;
    bool expected = false;
    if (g_modInitialized.compare_exchange_strong(expected, true)) {
        VRLog::ResetLogFile();
        LOG("Trackmania 2 Native OpenXR VR Mod attached (Zero Openplanet).");
        LoadVRConfig();
        GameHooks::Install();
        XInputHook::Install();
    }
}

static HRESULT WINAPI Hooked_Present(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags) {
    static ULONGLONG lastInitAttempt = 0;

    if (t_inPresent) {
        return g_originalPresent(pSwapChain, SyncInterval, Flags);
    }

    IDXGISwapChain* primaryChain = g_gameSwapChain.load(std::memory_order_acquire);
    if (primaryChain && pSwapChain != primaryChain) {
        return g_originalPresent(pSwapChain, SyncInterval, Flags);
    }

    ScopedFlag presentGuard(t_inPresent);

    DXGI_SWAP_CHAIN_DESC sd{};
    if (SUCCEEDED(pSwapChain->GetDesc(&sd))) {
        OpenXRManager::Get().SetGameSwapChain(pSwapChain, sd.OutputWindow);
    } else {
        OpenXRManager::Get().SetGameSwapChain(pSwapChain, nullptr);
    }

    if (!OpenXRManager::Get().IsInitialized()) {
        ULONGLONG now = GetTickCount64();
        if (now - lastInitAttempt >= 2000) {
            lastInitAttempt = now;
            LOG("Attempting OpenXR initialization...");
            ID3D11Device* device = nullptr;
            if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
                ID3D11DeviceContext* context = nullptr;
                device->GetImmediateContext(&context);
                if (context) {
                    OnDeviceCreated(device, context);
                    bool ok = false;
                    {
                        ScopedFlag xrGuard(t_inOpenXRCall);
                        ok = OpenXRManager::Get().Initialize(device, context);
                    }
                    if (ok) {
                        g_cachedDevice = device;
                        g_cachedContext = context;
                        g_cachedDevice->AddRef();
                        g_cachedContext->AddRef();
                    }
                    context->Release();
                }
                device->Release();
            } else {
                LOG("Failed to query ID3D11Device from SwapChain");
            }
        }
    }

    bool disableVsync = false;
    if (OpenXRManager::Get().IsInitialized()) {
        ID3D11Texture2D* backBuffer = nullptr;
        if (SUCCEEDED(pSwapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
            {
                ScopedFlag xrGuard(t_inOpenXRCall);
                OpenXRManager::Get().OnPresent(backBuffer, disableVsync);
            }
            backBuffer->Release();
        }
    } else {
        ID3D11Texture2D* backBuffer = nullptr;
        if (SUCCEEDED(pSwapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
            {
                ScopedFlag xrGuard(t_inOpenXRCall);
                VRSettingsUI::Get().TickFlatMode(pSwapChain, backBuffer);
            }
            backBuffer->Release();
        }
    }

    UINT effectiveSync = disableVsync ? 0u : SyncInterval;
    return g_originalPresent(pSwapChain, effectiveSync, Flags);
}

static HRESULT WINAPI Hooked_SetFullscreenState(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget) {
    IDXGISwapChain* primaryChain = g_gameSwapChain.load(std::memory_order_acquire);
    if (!IsInOpenXRCall() && (!primaryChain || pSwapChain == primaryChain) &&
        Fullscreen && OpenXRManager::Get().ShouldPreventFullscreen()) {
        OpenXRManager::Get().NotifyFullscreenBlocked();
        if (!g_loggedPreventFullscreen.exchange(true, std::memory_order_relaxed)) {
            LOG("Blocked exclusive fullscreen transition so native VR resolution stays active in Borderless Windowed mode");
        }
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    return g_originalSetFullscreenState(pSwapChain, Fullscreen, pTarget);
}

static HRESULT WINAPI Hooked_ResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height,
                                           DXGI_FORMAT NewFormat, UINT SwapChainFlags) {
    IDXGISwapChain* primaryChain = g_gameSwapChain.load(std::memory_order_acquire);
    if (primaryChain && pSwapChain != primaryChain) {
        return g_originalResizeBuffers(pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    }

    LOG("Hooked_ResizeBuffers(%ux%u, fmt=%d)", Width, Height, static_cast<int>(NewFormat));
    {
        ScopedFlag xrGuard(t_inOpenXRCall);
        ReleaseCockpitExposureResources();
        OpenXRManager::Get().OnResizeBuffers();
    }
    HRESULT hr = g_originalResizeBuffers(pSwapChain, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    if (FAILED(hr)) {
        LOG("ERROR: IDXGISwapChain::ResizeBuffers(%ux%u) failed (hr=0x%08X)", Width, Height, static_cast<unsigned int>(hr));
        if (OpenXRManager::Get().IsNativeVrResolutionActive()) {
            OpenXRManager::Get().DisableNativeVrResolutionRuntime();
        }
    } else {
        DXGI_SWAP_CHAIN_DESC sd{};
        if (SUCCEEDED(pSwapChain->GetDesc(&sd))) {
            OpenXRManager::Get().SetGameSwapChain(pSwapChain, sd.OutputWindow);
        }
    }
    return hr;
}

void OnSwapChainCreated(IDXGISwapChain* pSwapChain) {
    if (!IsGameProcess() || !pSwapChain || IsInOpenXRCall()) return;
    EnsureModReady();

    IDXGISwapChain* expectedChain = nullptr;
    if (g_gameSwapChain.compare_exchange_strong(expectedChain, pSwapChain, std::memory_order_release)) {
        DXGI_SWAP_CHAIN_DESC sd{};
        HWND hwnd = SUCCEEDED(pSwapChain->GetDesc(&sd)) ? sd.OutputWindow : nullptr;
        OpenXRManager::Get().SetGameSwapChain(pSwapChain, hwnd);
    }

    bool expected = false;
    if (!g_hooksInstalled.compare_exchange_strong(expected, true)) {
        return;
    }

    InitOnceExecuteOnce(&g_mhInitOnce, InitMinHookOnce, nullptr, nullptr);
    EnsureContextHookedFromSwapChain(pSwapChain);

    void** vtable = *reinterpret_cast<void***>(pSwapChain);
    void* pPresent = vtable[8];
    void* pSetFullscreenState = vtable[10];
    void* pResizeBuffers = vtable[13];

    if (MH_CreateHook(pPresent, reinterpret_cast<void*>(Hooked_Present),
                      reinterpret_cast<void**>(&g_originalPresent)) == MH_OK) {
        MH_EnableHook(pPresent);
        LOG("Hooked IDXGISwapChain::Present (%p)", pPresent);
    } else {
        LOG("ERROR: Failed to hook IDXGISwapChain::Present");
    }

    if (MH_CreateHook(pSetFullscreenState, reinterpret_cast<void*>(Hooked_SetFullscreenState),
                      reinterpret_cast<void**>(&g_originalSetFullscreenState)) == MH_OK) {
        MH_EnableHook(pSetFullscreenState);
        LOG("Hooked IDXGISwapChain::SetFullscreenState (%p)", pSetFullscreenState);
    } else {
        LOG("WARNING: Failed to hook IDXGISwapChain::SetFullscreenState");
    }

    if (MH_CreateHook(pResizeBuffers, reinterpret_cast<void*>(Hooked_ResizeBuffers),
                      reinterpret_cast<void**>(&g_originalResizeBuffers)) == MH_OK) {
        MH_EnableHook(pResizeBuffers);
        LOG("Hooked IDXGISwapChain::ResizeBuffers (%p)", pResizeBuffers);
    } else {
        LOG("ERROR: Failed to hook IDXGISwapChain::ResizeBuffers");
    }
}

void Shutdown(bool processTerminating) {
    g_gameSwapChain.store(nullptr, std::memory_order_release);
    if (!processTerminating) {
        XInputHook::Uninstall();
        GameHooks::Uninstall();
        if (g_hooksInstalled.exchange(false)) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
        }
        VRSettingsUI::Get().Shutdown();
        OpenXRManager::Get().Shutdown();
        ReleaseCockpitExposureResources();
        g_hasTrackedShaders.store(false, std::memory_order_release);
        AcquireSRWLockExclusive(&g_trackedPSLock);
        g_trackedPSMap.clear();
        ReleaseSRWLockExclusive(&g_trackedPSLock);
        if (g_cachedContext) {
            g_cachedContext->Release();
            g_cachedContext = nullptr;
        }
        if (g_cachedDevice) {
            g_cachedDevice->Release();
            g_cachedDevice = nullptr;
        }
    }
}

bool AcquireSceneDepthSnapshot(CapturedSceneDepth& outDepth) {
    outDepth = {};
    AcquireSRWLockShared(&g_sceneDepthLock);
    if (g_sceneDepthTex != nullptr && g_sceneDepthW > 0u && g_sceneDepthH > 0u) {
        outDepth.tex = g_sceneDepthTex;
        outDepth.tex->AddRef();
        if (g_sceneDepthHasSRV && g_sceneDepthSRV) {
            outDepth.srv = g_sceneDepthSRV;
            outDepth.srv->AddRef();
        }
        outDepth.width = g_sceneDepthW;
        outDepth.height = g_sceneDepthH;
        outDepth.sampleCount = g_sceneDepthSamples;
        outDepth.format = g_sceneDepthFmt;
    }
    ReleaseSRWLockShared(&g_sceneDepthLock);
    return outDepth.tex != nullptr;
}

} // namespace D3D11Hook
