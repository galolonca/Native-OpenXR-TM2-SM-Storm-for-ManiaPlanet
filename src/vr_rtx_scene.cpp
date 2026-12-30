#include "vr_rtx_scene.h"
#include "vr_rtx.h"
#include "log.h"

#include <dxgi1_2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <excpt.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "shaders/VS_RtxFull.h"
#include "shaders/PS_SampleAvgColor.h"
#include "shaders/PS_BlitAtlasTile.h"

namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

constexpr uint32_t kMaxNewProtosPerFrame = 16;
constexpr uint32_t kMaxAlbedosPerFrame   = 8;
constexpr uint32_t kMaxDynDrawsPerFrame  = 32;
constexpr uint32_t kMaxSurfelsPerProto   = 192;
constexpr uint32_t kMaxInstBufBytes      = 512u * 1024u;
constexpr uint32_t kMaxCbShadowBytes     = 4096u;
constexpr uint32_t kAlbedoRingSize       = 8u;
constexpr uint32_t kSceneVSize           = 704u;
constexpr uint32_t kSceneVW2COffset      = 512u;
constexpr uint32_t kSceneVEyeOffset      = 624u;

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

inline bool RdefStrEq(const uint8_t* rdef, uint32_t rdefSize, uint32_t off, const char* target) {
    if (!target || off >= rdefSize) return false;
    const size_t n = std::strlen(target);
    if (off + n >= rdefSize) return false;
    return std::memcmp(rdef + off, target, n + 1) == 0;
}

inline float HalfToFloat(uint16_t h) {
    const uint32_t sign = (uint32_t(h >> 15) & 1u) << 31;
    const uint32_t exp  = (uint32_t(h >> 10) & 0x1Fu);
    const uint32_t mant = (uint32_t(h) & 0x03FFu);
    uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127 - 15 + 1;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            f = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

UINT FormatByteSize(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return 16u;
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R32G32B32_TYPELESS:
            return 12u;
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 8u;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return 4u;
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SINT:
            return 2u;
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SINT:
            return 1u;
        default:
            return 0u;
    }
}

struct InputLayoutInfo {
    bool        valid = false;
    UINT        posSlot = 0;
    UINT        posOffset = 0;
    DXGI_FORMAT posFmt = DXGI_FORMAT_UNKNOWN;
    bool        hasNrm = false;
    UINT        nrmSlot = 0;
    UINT        nrmOffset = 0;
    DXGI_FORMAT nrmFmt = DXGI_FORMAT_UNKNOWN;
    bool        hasUv = false;
    UINT        uvSlot = 0;
    UINT        uvOffset = 0;
    DXGI_FORMAT uvFmt = DXGI_FORMAT_UNKNOWN;
    bool        hasBone = false;
    UINT        boneSlot = 0;
    UINT        boneOffset = 0;
    DXGI_FORMAT boneFmt = DXGI_FORMAT_UNKNOWN;
};

struct VertexShaderInfo {
    bool     valid = false;
    bool     isZOnly = false;
    bool     isSkinned = false;
    bool     hasWorldMat = false;
    bool     hasCamMat = false;
    bool     hasInstStart = false;
    uint8_t  objCbSlot = 0xFF;
    uint8_t  sceneCbSlot = 0xFF;
    uint8_t  instBufSlot = 0xFF;
    uint32_t worldMatOff = 0;
    uint32_t camMatOff = 0;
    uint32_t instStartOff = 0;
    uint32_t bonesOff = 0;
    uint32_t boneCount = 0;
};

struct ShadowBuf {
    std::vector<uint8_t> data;
    void*                mappedPtr = nullptr;
    uint32_t             byteWidth = 0;
    bool                 filled = false;
    bool                 isConstBuf = false;
    bool                 isInstBuf = false;
};

struct BufMeta {
    uint32_t byteWidth = 0;
    uint32_t bindFlags = 0;
    bool     isBuffer = false;
};

struct ProtoKey {
    ID3D11Buffer*      vbPos = nullptr;
    ID3D11Buffer*      ib = nullptr;
    UINT               startIndex = 0;
    UINT               indexCount = 0;
    INT                baseVertex = 0;
    ID3D11InputLayout* il = nullptr;

    bool operator==(const ProtoKey& o) const {
        return vbPos == o.vbPos && ib == o.ib && startIndex == o.startIndex &&
               indexCount == o.indexCount && baseVertex == o.baseVertex && il == o.il;
    }
};

struct ProtoKeyHash {
    size_t operator()(const ProtoKey& k) const {
        size_t h = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.vbPos));
        auto mix = [&](size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        mix(reinterpret_cast<uintptr_t>(k.ib));
        mix(static_cast<size_t>(k.startIndex));
        mix(static_cast<size_t>(k.indexCount));
        mix(static_cast<size_t>(k.baseVertex));
        mix(reinterpret_cast<uintptr_t>(k.il));
        return h;
    }
};

struct LocalSurfel {
    float pos[3];
    float radius;
    float nrm[3];
    float pad;
};

struct MeshProto {
    uint32_t                     id = 0;
    bool                         ready = false;
    bool                         failed = false;
    bool                         isDynamic = false;
    bool                         albedoProbed = false;
    bool                         hasRealAlbedo = false;
    bool                         hasValidUv = false;
    bool                         hasAtlasTile = false;
    uint32_t                     atlasTile = 0;
    bool                         canCutout = false;
    bool                         isCutout = false;
    bool                         multiStaticSameFrame = false;
    uint32_t                     singleInstCount = 0;
    uint32_t                     lastSingleFrame = 0;
    uint32_t                     moveHits = 0;
    uint8_t                      prevFramePosCnt = 0;
    uint8_t                      curFramePosCnt = 0;
    float                        prevFramePos[4][3] = {};
    float                        curFramePos[4][3] = {};
    float                        baseAlbedo[4] = { 0.42f, 0.42f, 0.42f, 1.0f };
    float                        emissiveColor[3] = { 0.0f, 0.0f, 0.0f };
    float                        emissiveBoost = 0.0f;
    float                        localCenter[3] = {};
    float                        localRadius = 1.0f;
    std::vector<VRRtxWorldVert>  verts;
    std::vector<uint8_t>         boneIndices; // for skinned dynamic car prototypes
    std::vector<uint32_t>        indices;
    std::vector<LocalSurfel>     surfels;
};

struct PendingProtoReadback {
    uint32_t        protoId = 0;
    ID3D11Buffer*   stIb = nullptr;
    ID3D11Buffer*   stVbPos = nullptr;
    ID3D11Buffer*   stVbNrm = nullptr;
    ID3D11Buffer*   stVbUv = nullptr;
    ID3D11Buffer*   stVbBone = nullptr;
    UINT            ibBytes = 0;
    DXGI_FORMAT     ibFmt = DXGI_FORMAT_R16_UINT;
    UINT            indexCount = 0;
    INT             baseVertex = 0;
    UINT            vbPosBytes = 0;
    UINT            vbPosStride = 0;
    UINT            vbNrmBytes = 0;
    UINT            vbNrmStride = 0;
    UINT            vbUvBytes = 0;
    UINT            vbUvStride = 0;
    UINT            vbBoneBytes = 0;
    UINT            vbBoneStride = 0;
    InputLayoutInfo il;
    bool            isSkinned = false;
    bool            isDynamic = false;
    uint32_t        ageFrames = 0;
};

struct PendingInstReadback {
    ID3D11Resource* res = nullptr;
    ID3D11Buffer*   stBuf = nullptr;
    UINT            byteWidth = 0;
    uint32_t        ageFrames = 0;
};

struct QueuedAlbedoProbe {
    uint32_t                  protoId = 0;
    uint32_t                  emitterId = 0;
    bool                      isEmissive = false;
    ID3D11ShaderResourceView* srv = nullptr;
};

struct AlbedoRingSlot {
    ID3D11Texture2D*          rtTex = nullptr;
    ID3D11RenderTargetView*   rtv = nullptr;
    ID3D11Texture2D*          stTex = nullptr;
    uint32_t                  protoId = 0;
    uint32_t                  emitterId = 0;
    bool                      isEmissive = false;
    bool                      pending = false;
    uint32_t                  ageFrames = 0;
};

struct StaticEmitter {
    uint32_t protoId = 0;
    float    pos[3] = {};
    float    radius = 1.0f;
    float    color[3] = {};
    float    peakLuma = 0.0f;
    bool     probed = false;
    bool     active = false;
};

struct EmitterHashKey {
    int32_t qx, qy, qz;
    bool operator==(const EmitterHashKey& o) const {
        return qx == o.qx && qy == o.qy && qz == o.qz;
    }
};

struct EmitterHashKeyHash {
    size_t operator()(const EmitterHashKey& k) const {
        size_t h = std::hash<int32_t>{}(k.qx);
        h ^= std::hash<int32_t>{}(k.qy) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<int32_t>{}(k.qz) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct InstanceHashKey {
    uint32_t protoId;
    int32_t  qx, qy, qz;
    int16_t  m00, m11, m22;
    int16_t  m02;

    bool operator==(const InstanceHashKey& o) const {
        return protoId == o.protoId && qx == o.qx && qy == o.qy && qz == o.qz &&
               m00 == o.m00 && m11 == o.m11 && m22 == o.m22 && m02 == o.m02;
    }
};

struct InstanceHashKeyHash {
    size_t operator()(const InstanceHashKey& k) const {
        size_t h = std::hash<uint32_t>{}(k.protoId);
        auto mix = [&](size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
        mix(static_cast<size_t>(k.qx));
        mix(static_cast<size_t>(k.qy));
        mix(static_cast<size_t>(k.qz));
        mix(static_cast<size_t>(static_cast<uint16_t>(k.m00)) | (static_cast<size_t>(static_cast<uint16_t>(k.m11)) << 16));
        mix(static_cast<size_t>(static_cast<uint16_t>(k.m22)) | (static_cast<size_t>(static_cast<uint16_t>(k.m02)) << 16));
        return h;
    }
};

// Always-populated shader & layout reflection maps (even when RTX is OFF)
SRWLOCK g_metaLock = SRWLOCK_INIT;
std::unordered_map<ID3D11InputLayout*, InputLayoutInfo>   g_ilMap;
std::unordered_map<ID3D11VertexShader*, VertexShaderInfo> g_vsMap;

// Lock-free render-thread mirrors to skip non-matching draws in ~5 ns
thread_local bool t_fastVsValid = false;
thread_local bool t_fastVsSkinned = false;
thread_local bool t_fastVsZOnly = false;
thread_local bool t_fastVsHasInst = false;
thread_local bool t_fastIlValid = false;
thread_local bool t_fastBlendEnabled = false;
std::atomic<bool> g_fastStaticThrottle{ false };
std::atomic<bool> g_fastStaticCapFull{ false };
std::atomic<bool> g_fastStaticScanThisFrame{ true };
std::atomic<bool> g_albedoDirtyAtomic{ true };
std::atomic<bool> g_hasActiveMapped{ false };

// Active-only scene capture state (guarded by g_sceneMutex)
struct SceneState {
    std::mutex mutex;

    // Bound state on main immediate context (Eye 0)
    ID3D11VertexShader* curVs = nullptr;
    VertexShaderInfo    curVsInfo{};
    ID3D11InputLayout*  curIl = nullptr;
    InputLayoutInfo     curIlInfo{};
    ID3D11BlendState*   lastBs = nullptr;
    bool                curBlendEnabled = false;

    // Last valid main-pass SceneV camera for CarSkin_DefWrite_v VisualToCamera -> VisualToWorld fallback
    bool  hasSceneCam = false;
    float lastW2C[12] = {};
    float lastEye[3] = {};

    // Previous Eye 0 resolved car position (for moving non-instanced proto detection)
    bool  curCarValid = false;
    float curCarPos[3] = {};

    // Buffer shadowing & lightweight metadata cache
    std::unordered_map<ID3D11Resource*, ShadowBuf> shadowBufs;
    std::unordered_map<ID3D11Resource*, BufMeta>   bufMetaCache;
    std::unordered_set<ID3D11Resource*>            trackedInstBufs;
    std::unordered_set<ID3D11Resource*>            pendingInstSet;
    std::vector<PendingInstReadback>               pendingInstReadbacks;

    // Per-map static world cache
    uintptr_t lastRootMapPtr = 0;
    uint64_t  resetEpoch = 1;
    std::unordered_map<ProtoKey, uint32_t, ProtoKeyHash>            protoLookup;
    std::vector<MeshProto>                                          protos;
    std::vector<PendingProtoReadback>                               pendingProtos;
    std::unordered_set<InstanceHashKey, InstanceHashKeyHash>        instanceDedup;
    std::vector<VRRtxStaticInstance>                                staticInstances;
    std::unordered_set<EmitterHashKey, EmitterHashKeyHash>          emitterDedup;
    std::vector<StaticEmitter>                                      staticEmitters;
    uint64_t                                                        staticTriSum = 0;
    uint32_t                                                        newProtosThisFrame = 0;
    uint32_t                                                        poolVertsUsed = 0;
    uint32_t                                                        poolIndicesUsed = 0;
    uint32_t                                                        eye0FrameIndex = 0;
    uint32_t                                                        lastStaticGrowthFrame = 0;
    bool                                                            albedoDirty = true;

    // Per-frame dynamic skinned car mesh
    std::vector<VRRtxWorldVert>      dynVerts;
    std::vector<uint32_t>            dynIndices;
    std::unordered_set<uint64_t>     dynDrawDedup;
    uint32_t                         dynDrawsThisFrame = 0;

    // Diagnostic one-shot logs
    bool logged10Protos = false;
    bool logged50Protos = false;
    bool loggedFirstCar = false;
    bool loggedFirstEmitter = false;

    // Async 1x1 albedo probe + shared 2048x2048 diffuse texture atlas (32x32 tiles of 64x64)
    std::vector<QueuedAlbedoProbe> queuedAlbedos;
    ID3D11Device*             probeDev = nullptr;
    bool                      probeFailed = false;
    ID3D11VertexShader*       probeVs = nullptr;
    ID3D11PixelShader*        probePs = nullptr;
    ID3D11PixelShader*        atlasPs = nullptr;
    ID3D11SamplerState*       probeSamp = nullptr;
    ID3D11SamplerState*       atlasSampWrap = nullptr;
    ID3D11RasterizerState*    probeRs = nullptr;
    ID3D11DepthStencilState*  probeDss = nullptr;
    ID3D11BlendState*         probeBs = nullptr;
    ID3D11Texture2D*          atlasTex = nullptr;
    ID3D11RenderTargetView*   atlasRtv = nullptr;
    uint64_t                  atlasDevEpoch = 0;
    uint32_t                  nextAtlasTile = 0;
    std::unordered_map<ID3D11Resource*, uint32_t> texToAtlasTile;
    AlbedoRingSlot            albedoRing[kAlbedoRingSize];
    uint32_t                  albedoCursor = 0;

    void releaseProbeRes() {
        for (auto& qa : queuedAlbedos) SafeRelease(qa.srv);
        queuedAlbedos.clear();
        for (auto& s : albedoRing) {
            SafeRelease(s.stTex);
            SafeRelease(s.rtv);
            SafeRelease(s.rtTex);
            s.protoId = 0;
            s.pending = false;
            s.ageFrames = 0;
        }
        texToAtlasTile.clear();
        nextAtlasTile = 0;
        SafeRelease(atlasRtv);
        SafeRelease(atlasTex);
        SafeRelease(atlasSampWrap);
        SafeRelease(atlasPs);
        SafeRelease(probeBs);
        SafeRelease(probeDss);
        SafeRelease(probeRs);
        SafeRelease(probeSamp);
        SafeRelease(probePs);
        SafeRelease(probeVs);
        SafeRelease(probeDev);
        probeFailed = false;
        albedoCursor = 0;
    }

    void releasePendingStaging() {
        for (auto& p : pendingProtos) {
            SafeRelease(p.stIb);
            SafeRelease(p.stVbPos);
            SafeRelease(p.stVbNrm);
            SafeRelease(p.stVbUv);
            SafeRelease(p.stVbBone);
        }
        pendingProtos.clear();
        for (auto& pi : pendingInstReadbacks) {
            SafeRelease(pi.stBuf);
        }
        pendingInstReadbacks.clear();
        pendingInstSet.clear();
        for (auto& qa : queuedAlbedos) SafeRelease(qa.srv);
        queuedAlbedos.clear();
    }

    void clearWorldCache(bool bumpEpoch) {
        releasePendingStaging();
        protoLookup.clear();
        protos.clear();
        instanceDedup.clear();
        staticInstances.clear();
        emitterDedup.clear();
        staticEmitters.clear();
        texToAtlasTile.clear();
        nextAtlasTile = 0;
        staticTriSum = 0;
        poolVertsUsed = 0;
        poolIndicesUsed = 0;
        eye0FrameIndex = 0;
        lastStaticGrowthFrame = 0;
        albedoDirty = true;
        g_albedoDirtyAtomic.store(true, std::memory_order_release);
        g_fastStaticThrottle.store(false, std::memory_order_relaxed);
        g_fastStaticCapFull.store(false, std::memory_order_relaxed);
        g_fastStaticScanThisFrame.store(true, std::memory_order_relaxed);
        dynVerts.clear();
        dynIndices.clear();
        dynDrawDedup.clear();
        dynDrawsThisFrame = 0;
        newProtosThisFrame = 0;
        logged10Protos = false;
        logged50Protos = false;
        loggedFirstCar = false;
        loggedFirstEmitter = false;
        // Also clear transient buffer/inst pointers on map reset so stale addresses aren't reused
        trackedInstBufs.clear();
        shadowBufs.clear();
        bufMetaCache.clear();
        g_hasActiveMapped.store(false, std::memory_order_relaxed);
        hasSceneCam = false;
        curCarValid = false;
        if (bumpEpoch) ++resetEpoch;
    }

    bool ensureProbeRes(ID3D11Device* dev) {
        if (!dev) return false;
        if (probeDev == dev && probePs && probeVs) return true;
        if (probeDev != dev) {
            releaseProbeRes();
            probeDev = dev;
            probeDev->AddRef();
        } else if (probeFailed) {
            return false;
        }

        bool ok = true;
        ok &= SUCCEEDED(dev->CreateVertexShader(g_VS_RtxFull, sizeof(g_VS_RtxFull), nullptr, &probeVs));
        ok &= SUCCEEDED(dev->CreatePixelShader(g_PS_SampleAvgColor, sizeof(g_PS_SampleAvgColor), nullptr, &probePs));
        ok &= SUCCEEDED(dev->CreatePixelShader(g_PS_BlitAtlasTile, sizeof(g_PS_BlitAtlasTile), nullptr, &atlasPs));

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok &= SUCCEEDED(dev->CreateSamplerState(&sd, &probeSamp));
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        ok &= SUCCEEDED(dev->CreateSamplerState(&sd, &atlasSampWrap));

        // Shared 2048x2048 diffuse texture atlas (32x32 = 1024 tiles of 64x64)
        D3D11_TEXTURE2D_DESC atd{};
        atd.Width = 2048;
        atd.Height = 2048;
        atd.MipLevels = 1;
        atd.ArraySize = 1;
        atd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        atd.SampleDesc.Count = 1;
        atd.Usage = D3D11_USAGE_DEFAULT;
        atd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        atd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (SUCCEEDED(dev->CreateTexture2D(&atd, nullptr, &atlasTex)) && atlasTex) {
            if (SUCCEEDED(dev->CreateRenderTargetView(atlasTex, nullptr, &atlasRtv)) && atlasRtv) {
                ++atlasDevEpoch;
            } else {
                SafeRelease(atlasTex);
            }
        }

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        ok &= SUCCEEDED(dev->CreateRasterizerState(&rd, &probeRs));

        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ok &= SUCCEEDED(dev->CreateDepthStencilState(&dd, &probeDss));

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok &= SUCCEEDED(dev->CreateBlendState(&bd, &probeBs));

        for (uint32_t i = 0; i < kAlbedoRingSize && ok; ++i) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 2;
            td.Height = 1;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            ok &= SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &albedoRing[i].rtTex));
            if (ok) ok &= SUCCEEDED(dev->CreateRenderTargetView(albedoRing[i].rtTex, nullptr, &albedoRing[i].rtv));

            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (ok) ok &= SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &albedoRing[i].stTex));
        }

        if (!ok) {
            LOG("RTX Scene: Albedo probe resource init failed");
            probeFailed = true;
            return false;
        }
        return true;
    }
};

SceneState& GetState() {
    static SceneState* s = new SceneState();
    return *s;
}

std::atomic<uint64_t> g_resetEpochAtomic{ 1 };

bool IsFinite3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool IsValidRigid3x4(const float m[12]) {
    for (int i = 0; i < 12; ++i) {
        if (!std::isfinite(m[i])) return false;
    }
    if (std::fabs(m[3]) > 50000.0f || std::fabs(m[7]) > 50000.0f || std::fabs(m[11]) > 50000.0f) {
        return false;
    }
    float lens[3];
    for (int r = 0; r < 3; ++r) {
        const float l2 = m[r * 4 + 0] * m[r * 4 + 0] + m[r * 4 + 1] * m[r * 4 + 1] + m[r * 4 + 2] * m[r * 4 + 2];
        if (l2 < 0.01f || l2 > 2500.0f) return false;
        lens[r] = std::sqrt(l2);
    }
    for (int r = 0; r < 3; ++r) {
        const int s = (r + 1) % 3;
        const float d = (m[r * 4 + 0] * m[s * 4 + 0] + m[r * 4 + 1] * m[s * 4 + 1] + m[r * 4 + 2] * m[s * 4 + 2]) / (lens[r] * lens[s]);
        if (std::fabs(d) > 0.25f) return false;
    }
    return true;
}

void ComposeCamToWorld(const float w2c[12], const float eye[3], const float v2c[12], float outV2W[12]) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            outV2W[r * 4 + c] = w2c[0 * 4 + r] * v2c[0 * 4 + c] +
                                w2c[1 * 4 + r] * v2c[1 * 4 + c] +
                                w2c[2 * 4 + r] * v2c[2 * 4 + c];
        }
        outV2W[r * 4 + 3] = w2c[0 * 4 + r] * v2c[3] +
                            w2c[1 * 4 + r] * v2c[7] +
                            w2c[2 * 4 + r] * v2c[11] +
                            eye[r];
    }
}

void MulAffine3x4(const float a[12], const float b[12], float out[12]) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] +
                             a[r * 4 + 1] * b[1 * 4 + c] +
                             a[r * 4 + 2] * b[2 * 4 + c];
        }
        out[r * 4 + 3] = a[r * 4 + 0] * b[3] +
                         a[r * 4 + 1] * b[7] +
                         a[r * 4 + 2] * b[11] +
                         a[r * 4 + 3];
    }
}

// Exact ManiaPlanet t119 g_Buf_InstanceTQuats formula (verified from Block_TDSN_DefWrite_v DXBC ASM)
bool QuatTransTo3x4(const float q[4], const float t[3], float out[12]) {
    if (!std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2]) || !std::isfinite(q[3]) ||
        !IsFinite3(t)) {
        return false;
    }
    const float len2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (len2 < 0.01f || len2 > 4.0f) return false;
    const float invL = 1.0f / std::sqrt(len2);
    const float x = q[0] * invL;
    const float y = q[1] * invL;
    const float z = q[2] * invL;
    const float w = q[3] * invL;

    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    out[0]  = 1.0f - 2.0f * (yy + zz);
    out[1]  = 2.0f * (xy - wz);
    out[2]  = 2.0f * (xz + wy);
    out[3]  = t[0];

    out[4]  = 2.0f * (xy + wz);
    out[5]  = 1.0f - 2.0f * (xx + zz);
    out[6]  = 2.0f * (yz - wx);
    out[7]  = t[1];

    out[8]  = 2.0f * (xz - wy);
    out[9]  = 2.0f * (yz + wx);
    out[10] = 1.0f - 2.0f * (xx + yy);
    out[11] = t[2];
    return IsValidRigid3x4(out);
}

bool DecodeFloat3(const uint8_t* p, DXGI_FORMAT fmt, uint32_t avail, float out[3]) {
    if (!p) return false;
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            if (avail < 12u) return false;
            std::memcpy(out, p, 12u);
            return IsFinite3(out);
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            if (avail < 6u) return false;
            {
                uint16_t h[3];
                std::memcpy(h, p, 6u);
                out[0] = HalfToFloat(h[0]);
                out[1] = HalfToFloat(h[1]);
                out[2] = HalfToFloat(h[2]);
                return IsFinite3(out);
            }
        case DXGI_FORMAT_R8G8B8A8_SNORM:
            if (avail < 3u) return false;
            {
                const int8_t* s = reinterpret_cast<const int8_t*>(p);
                out[0] = (std::max)(-1.0f, float(s[0]) / 127.0f);
                out[1] = (std::max)(-1.0f, float(s[1]) / 127.0f);
                out[2] = (std::max)(-1.0f, float(s[2]) / 127.0f);
                return true;
            }
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            if (avail < 3u) return false;
            out[0] = (float(p[0]) / 255.0f) * 2.0f - 1.0f;
            out[1] = (float(p[1]) / 255.0f) * 2.0f - 1.0f;
            out[2] = (float(p[2]) / 255.0f) * 2.0f - 1.0f;
            return true;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            if (avail < 4u) return false;
            {
                const uint32_t v = ReadU32(p);
                out[0] = (float(v & 0x3FFu) / 1023.0f) * 2.0f - 1.0f;
                out[1] = (float((v >> 10) & 0x3FFu) / 1023.0f) * 2.0f - 1.0f;
                out[2] = (float((v >> 20) & 0x3FFu) / 1023.0f) * 2.0f - 1.0f;
                return true;
            }
        case DXGI_FORMAT_R16G16B16A16_SNORM:
            if (avail < 6u) return false;
            {
                const int16_t* s = reinterpret_cast<const int16_t*>(p);
                out[0] = (std::max)(-1.0f, float(s[0]) / 32767.0f);
                out[1] = (std::max)(-1.0f, float(s[1]) / 32767.0f);
                out[2] = (std::max)(-1.0f, float(s[2]) / 32767.0f);
                return true;
            }
        default:
            return false;
    }
}

bool DecodeFloat2(const uint8_t* p, DXGI_FORMAT fmt, uint32_t avail, float out[2]) {
    if (!p) return false;
    switch (fmt) {
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            if (avail < 8u) return false;
            std::memcpy(out, p, 8u);
            return std::isfinite(out[0]) && std::isfinite(out[1]);
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            if (avail < 4u) return false;
            {
                uint16_t h[2];
                std::memcpy(h, p, 4u);
                out[0] = HalfToFloat(h[0]);
                out[1] = HalfToFloat(h[1]);
                return std::isfinite(out[0]) && std::isfinite(out[1]);
            }
        case DXGI_FORMAT_R16G16_UNORM:
            if (avail < 4u) return false;
            {
                uint16_t u[2];
                std::memcpy(u, p, 4u);
                out[0] = float(u[0]) / 65535.0f;
                out[1] = float(u[1]) / 65535.0f;
                return true;
            }
        case DXGI_FORMAT_R16G16_SNORM:
            if (avail < 4u) return false;
            {
                int16_t s[2];
                std::memcpy(s, p, 4u);
                out[0] = (std::max)(-1.0f, float(s[0]) / 32767.0f);
                out[1] = (std::max)(-1.0f, float(s[1]) / 32767.0f);
                return true;
            }
        default:
            return false;
    }
}

uint8_t DecodeBoneIndex(const uint8_t* p, DXGI_FORMAT fmt, uint32_t avail) {
    if (!p) return 0;
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R8_UINT:
            return (avail >= 1u) ? p[0] : 0;
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16_UINT:
            return (avail >= 2u) ? static_cast<uint8_t>((std::min)(UINT(ReadU16(p)), 255u)) : 0;
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32_UINT:
            return (avail >= 4u) ? static_cast<uint8_t>((std::min)(ReadU32(p), 255u)) : 0;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            return (avail >= 1u) ? p[0] : 0;
        default:
            return 0;
    }
}

// Standalone leaf helper with zero C++ unwinding so MSVC accepts SEH __try/__except.
bool SafeCopyMem(void* dst, const void* src, size_t n) {
    if (!dst || !src || n == 0) return false;
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

BufMeta QueryBufMetaFresh(ID3D11Resource* res) {
    BufMeta m{};
    if (!res) return m;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        m.isBuffer = true;
        m.byteWidth = d.ByteWidth;
        m.bindFlags = d.BindFlags;
    }
    return m;
}

BufMeta QueryBufMetaCached(SceneState& st, ID3D11Resource* res) {
    auto it = st.bufMetaCache.find(res);
    if (it != st.bufMetaCache.end()) return it->second;
    BufMeta m = QueryBufMetaFresh(res);
    if (st.bufMetaCache.size() >= 4096u) st.bufMetaCache.clear();
    st.bufMetaCache[res] = m;
    return m;
}

ID3D11Buffer* CreateStagingSlice(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                                 ID3D11Buffer* src, UINT srcOffset, UINT byteLen) {
    if (!dev || !ctx || !src || byteLen == 0) return nullptr;
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = byteLen;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* dst = nullptr;
    if (FAILED(dev->CreateBuffer(&sd, nullptr, &dst)) || !dst) return nullptr;
    D3D11_BOX box{ srcOffset, 0u, 0u, srcOffset + byteLen, 1u, 1u };
    ctx->CopySubresourceRegion(dst, 0u, 0u, 0u, 0u, src, 0u, &box);
    return dst;
}

bool ExtractSceneCamFromBuffer(const ShadowBuf& sb, float outW2C[12], float outEye[3]) {
    if (!sb.filled || sb.byteWidth != kSceneVSize || sb.data.size() < kSceneVSize) return false;
    float w2c[12], eye[3];
    std::memcpy(w2c, sb.data.data() + kSceneVW2COffset, sizeof(w2c));
    std::memcpy(eye, sb.data.data() + kSceneVEyeOffset, sizeof(eye));
    if (IsValidRigid3x4(w2c) && IsFinite3(eye) &&
        std::fabs(eye[0]) < 50000.0f && std::fabs(eye[1]) < 50000.0f && std::fabs(eye[2]) < 50000.0f) {
        std::memcpy(outW2C, w2c, sizeof(w2c));
        std::memcpy(outEye, eye, sizeof(eye));
        return true;
    }
    return false;
}

size_t PurgeProtoFromStatic(SceneState& st, uint32_t protoId) {
    if (protoId >= st.protos.size()) return 0;
    const uint64_t triPerInst = st.protos[protoId].ready ? (st.protos[protoId].indices.size() / 3u) : 0ull;
    auto newEnd = std::remove_if(st.staticInstances.begin(), st.staticInstances.end(),
                                 [protoId](const VRRtxStaticInstance& si) {
                                     return si.protoId == protoId;
                                 });
    const size_t removed = static_cast<size_t>(st.staticInstances.end() - newEnd);
    st.staticInstances.erase(newEnd, st.staticInstances.end());
    if (removed > 0 && triPerInst > 0) {
        const uint64_t dec = triPerInst * removed;
        st.staticTriSum = (st.staticTriSum > dec) ? (st.staticTriSum - dec) : 0ull;
    }
    if (removed > 0) {
        for (auto it = st.instanceDedup.begin(); it != st.instanceDedup.end(); ) {
            if (it->protoId == protoId) it = st.instanceDedup.erase(it);
            else ++it;
        }
    }
    return removed;
}

void RegisterStaticInstance(SceneState& st, uint32_t protoId, const float mat[12], bool fromInstArray) {
    if (protoId >= st.protos.size() || st.protos[protoId].isDynamic) return;
    if (st.staticInstances.size() >= VRRtxScene::kMaxStaticInstances) return;

    MeshProto& pr = st.protos[protoId];

    // Layer 5: Self-healing moving-prototype detector for non-instanced single draws.
    // Static map geometry stays at fixed world coords across frames; moving car parts/wheels shift
    // between frames (0.04m..60m) and never match any previous-frame position of that proto.
    if (!fromInstArray) {
        const float px = mat[3], py = mat[7], pz = mat[11];
        const bool isSmallOrUnknown = (!pr.ready || pr.localRadius < 14.0f);
        bool nearCar = false;
        if (st.curCarValid) {
            const float cx = px - st.curCarPos[0];
            const float cy = py - st.curCarPos[1];
            const float cz = pz - st.curCarPos[2];
            nearCar = (cx * cx + cy * cy + cz * cz < 5.5f * 5.5f);
        }
        if (pr.lastSingleFrame != st.eye0FrameIndex) {
            if (pr.lastSingleFrame > 0 && pr.curFramePosCnt > 0) {
                pr.prevFramePosCnt = pr.curFramePosCnt;
                std::memcpy(pr.prevFramePos, pr.curFramePos, sizeof(pr.prevFramePos));
            }
            pr.curFramePosCnt = 0;
            pr.lastSingleFrame = st.eye0FrameIndex;
        }
        bool matchedPrev = false;
        float minPrevDist = 1e30f;
        for (uint8_t i = 0; i < pr.prevFramePosCnt; ++i) {
            const float dx = px - pr.prevFramePos[i][0];
            const float dy = py - pr.prevFramePos[i][1];
            const float dz = pz - pr.prevFramePos[i][2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < minPrevDist) minPrevDist = d;
            if (d < 0.035f) matchedPrev = true;
        }
        bool dupSameFrame = false;
        for (uint8_t i = 0; i < pr.curFramePosCnt; ++i) {
            const float dx = px - pr.curFramePos[i][0];
            const float dy = py - pr.curFramePos[i][1];
            const float dz = pz - pr.curFramePos[i][2];
            if (dx * dx + dy * dy + dz * dz < 0.035f * 0.035f) {
                dupSameFrame = true;
                break;
            }
        }
        if (!dupSameFrame && pr.curFramePosCnt < 4u) {
            pr.curFramePos[pr.curFramePosCnt][0] = px;
            pr.curFramePos[pr.curFramePosCnt][1] = py;
            pr.curFramePos[pr.curFramePosCnt][2] = pz;
            ++pr.curFramePosCnt;
        }
        const bool validCarMove = nearCar && minPrevDist >= 0.04f && minPrevDist <= 45.0f;
        const bool validSingleMove = !nearCar && pr.curFramePosCnt == 1u && pr.prevFramePosCnt == 1u &&
                                     minPrevDist >= 0.04f && minPrevDist <= 3.5f;
        const uint32_t reqHits = nearCar ? 2u : 3u;
        if (pr.singleInstCount >= 1u && pr.prevFramePosCnt > 0 && !matchedPrev &&
            isSmallOrUnknown && (validCarMove || validSingleMove)) {
            ++pr.moveHits;
            if (pr.moveHits >= reqHits) {
                pr.isDynamic = true;
                const size_t purged = PurgeProtoFromStatic(st, protoId);
                LOG("RTX Scene: Auto-classified moving proto=%u as dynamic (d=%.2fm, nearCar=%d) and purged %zu leaked static instances",
                    protoId, minPrevDist, nearCar ? 1 : 0, purged);
                return;
            }
        }
        ++pr.singleInstCount;
    }

    InstanceHashKey hk{};
    hk.protoId = protoId;
    hk.qx = static_cast<int32_t>(std::lround(mat[3]  * 10.0f));
    hk.qy = static_cast<int32_t>(std::lround(mat[7]  * 10.0f));
    hk.qz = static_cast<int32_t>(std::lround(mat[11] * 10.0f));
    hk.m00 = static_cast<int16_t>(std::clamp(std::lround(mat[0]  * 20.0f), -32000L, 32000L));
    hk.m11 = static_cast<int16_t>(std::clamp(std::lround(mat[5]  * 20.0f), -32000L, 32000L));
    hk.m22 = static_cast<int16_t>(std::clamp(std::lround(mat[10] * 20.0f), -32000L, 32000L));
    hk.m02 = static_cast<int16_t>(std::clamp(std::lround(mat[2]  * 20.0f), -32000L, 32000L));
    if (!st.instanceDedup.insert(hk).second) return;

    VRRtxStaticInstance inst{};
    inst.protoId = protoId;
    std::memcpy(inst.mat, mat, sizeof(inst.mat));
    if (pr.ready) {
        const float* lc = pr.localCenter;
        inst.center[0] = mat[0] * lc[0] + mat[1] * lc[1] + mat[2] * lc[2] + mat[3];
        inst.center[1] = mat[4] * lc[0] + mat[5] * lc[1] + mat[6] * lc[2] + mat[7];
        inst.center[2] = mat[8] * lc[0] + mat[9] * lc[1] + mat[10] * lc[2] + mat[11];
        inst.radius = pr.localRadius;
        st.staticTriSum += pr.indices.size() / 3u;
    } else {
        inst.center[0] = mat[3];
        inst.center[1] = mat[7];
        inst.center[2] = mat[11];
        inst.radius = 8.0f;
    }
    st.staticInstances.push_back(inst);
    st.lastStaticGrowthFrame = st.eye0FrameIndex;
}

void RegisterStaticEmitter(SceneState& st, ID3D11DeviceContext* ctx, uint32_t protoId,
                           const float mat[12], int8_t lightTexSlot, bool isAdditiveLight) {
    if (st.staticEmitters.size() >= VRRtxScene::kMaxStaticEmitters) return;
    if (!ctx) return;

    float pos[3] = { mat[3], mat[7], mat[11] };
    float rad = isAdditiveLight ? 0.9f : 1.4f;
    if (protoId != UINT32_MAX && protoId < st.protos.size() && st.protos[protoId].ready) {
        const float* lc = st.protos[protoId].localCenter;
        pos[0] = mat[0] * lc[0] + mat[1] * lc[1] + mat[2] * lc[2] + mat[3];
        pos[1] = mat[4] * lc[0] + mat[5] * lc[1] + mat[6] * lc[2] + mat[7];
        pos[2] = mat[8] * lc[0] + mat[9] * lc[1] + mat[10] * lc[2] + mat[11];
        rad = std::clamp(st.protos[protoId].localRadius * 0.45f, 0.5f, 4.5f);
    }
    if (!IsFinite3(pos)) return;

    EmitterHashKey hk{
        static_cast<int32_t>(std::lround(pos[0] * 1.333f)),
        static_cast<int32_t>(std::lround(pos[1] * 1.333f)),
        static_cast<int32_t>(std::lround(pos[2] * 1.333f))
    };
    if (!st.emitterDedup.insert(hk).second) return;

    if (st.queuedAlbedos.size() >= kMaxAlbedosPerFrame) {
        st.emitterDedup.erase(hk);
        return;
    }

    const UINT slot = (lightTexSlot >= 0) ? static_cast<UINT>(lightTexSlot) : 0u;
    ID3D11ShaderResourceView* emSrv = nullptr;
    ctx->PSGetShaderResources(slot, 1, &emSrv);
    if (!emSrv) {
        st.emitterDedup.erase(hk);
        return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    emSrv->GetDesc(&sd);
    if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
        emSrv->Release();
        st.emitterDedup.erase(hk);
        return;
    }

    const uint32_t emId = static_cast<uint32_t>(st.staticEmitters.size());
    StaticEmitter em{};
    em.protoId = protoId;
    em.pos[0] = pos[0];
    em.pos[1] = pos[1];
    em.pos[2] = pos[2];
    em.radius = rad;
    em.probed = true;
    em.active = false;
    (void)isAdditiveLight;
    st.staticEmitters.push_back(em);
    st.queuedAlbedos.push_back({ protoId, emId, true, emSrv });
}

void FinalizeProtoFromReadback(SceneState& st, const PendingProtoReadback& prb,
                               const uint8_t* ibData, const uint8_t* vbPosData,
                               const uint8_t* vbNrmData, const uint8_t* vbUvData,
                               const uint8_t* vbBoneData) {
    if (prb.protoId >= st.protos.size()) return;
    MeshProto& proto = st.protos[prb.protoId];
    proto.isDynamic = proto.isDynamic || prb.isSkinned || prb.isDynamic;

    const UINT idxStride = (prb.ibFmt == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
    const uint32_t triIdxCnt = (prb.indexCount / 3u) * 3u;
    if (triIdxCnt < 3u || prb.ibBytes < triIdxCnt * idxStride) {
        proto.failed = true;
        return;
    }

    int64_t minV = INT64_MAX;
    int64_t maxV = -1;
    std::vector<int64_t> rawIdx(triIdxCnt);
    for (uint32_t i = 0; i < triIdxCnt; ++i) {
        uint32_t r = (idxStride == 4u) ? ReadU32(ibData + i * 4u) : uint32_t(ReadU16(ibData + i * 2u));
        int64_t v = int64_t(r) + int64_t(prb.baseVertex);
        if (v < 0) {
            proto.failed = true;
            return;
        }
        rawIdx[i] = v;
        if (v < minV) minV = v;
        if (v > maxV) maxV = v;
    }

    if (maxV < minV) {
        proto.failed = true;
        return;
    }
    const int64_t vCount64 = maxV - minV + 1;
    if (vCount64 < 3 || vCount64 > int64_t(VRRtxScene::kMaxProtoVerts) ||
        triIdxCnt > VRRtxScene::kMaxProtoIndices) {
        proto.failed = true;
        return;
    }
    const uint32_t vCount = static_cast<uint32_t>(vCount64);

    if (!prb.isSkinned && (st.poolVertsUsed + vCount > VRRtxScene::kMaxTotalPoolVerts ||
                           st.poolIndicesUsed + triIdxCnt > VRRtxScene::kMaxTotalPoolIndices)) {
        proto.failed = true;
        return;
    }

    const UINT posStride = prb.vbPosStride;
    if (posStride == 0 || uint64_t(maxV) * posStride + prb.il.posOffset + 6u > prb.vbPosBytes) {
        proto.failed = true;
        return;
    }

    proto.verts.resize(vCount);
    proto.indices.resize(triIdxCnt);
    if (prb.isSkinned) proto.boneIndices.resize(vCount, 0);

    float bmin[3] = {  1e30f,  1e30f,  1e30f };
    float bmax[3] = { -1e30f, -1e30f, -1e30f };
    float uMin = 1e30f, uMax = -1e30f, vMin = 1e30f, vMax = -1e30f;
    bool haveAnyNrm = false;
    bool haveAnyUv = false;

    for (uint32_t i = 0; i < vCount; ++i) {
        const uint64_t origV = static_cast<uint64_t>(minV + i);
        const uint64_t posOff = origV * posStride + prb.il.posOffset;
        float p[3] = {};
        if (!DecodeFloat3(vbPosData + posOff, prb.il.posFmt,
                          (posOff < prb.vbPosBytes) ? (prb.vbPosBytes - UINT(posOff)) : 0u, p)) {
            proto.failed = true;
            proto.verts.clear();
            proto.indices.clear();
            return;
        }
        proto.verts[i].pos[0] = p[0];
        proto.verts[i].pos[1] = p[1];
        proto.verts[i].pos[2] = p[2];
        proto.verts[i].u = 0.0f;
        proto.verts[i].nrm[0] = 0.0f;
        proto.verts[i].nrm[1] = 0.0f;
        proto.verts[i].nrm[2] = 0.0f;
        proto.verts[i].v = 0.0f;

        if (prb.il.hasUv && vbUvData && prb.vbUvStride > 0) {
            const uint64_t uOff = origV * prb.vbUvStride + prb.il.uvOffset;
            float uv[2] = {};
            if (uOff < prb.vbUvBytes &&
                DecodeFloat2(vbUvData + uOff, prb.il.uvFmt, prb.vbUvBytes - UINT(uOff), uv) &&
                std::fabs(uv[0]) < 256.0f && std::fabs(uv[1]) < 256.0f) {
                proto.verts[i].u = uv[0];
                proto.verts[i].v = uv[1];
                if (uv[0] < uMin) uMin = uv[0];
                if (uv[0] > uMax) uMax = uv[0];
                if (uv[1] < vMin) vMin = uv[1];
                if (uv[1] > vMax) vMax = uv[1];
                haveAnyUv = true;
            }
        }

        for (int c = 0; c < 3; ++c) {
            if (p[c] < bmin[c]) bmin[c] = p[c];
            if (p[c] > bmax[c]) bmax[c] = p[c];
        }

        if (prb.il.hasNrm && vbNrmData && prb.vbNrmStride > 0) {
            const uint64_t nOff = origV * prb.vbNrmStride + prb.il.nrmOffset;
            float n[3] = {};
            if (nOff < prb.vbNrmBytes &&
                DecodeFloat3(vbNrmData + nOff, prb.il.nrmFmt, prb.vbNrmBytes - UINT(nOff), n)) {
                const float nl2 = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
                if (nl2 > 0.04f && nl2 < 4.0f) {
                    const float inv = 1.0f / std::sqrt(nl2);
                    proto.verts[i].nrm[0] = n[0] * inv;
                    proto.verts[i].nrm[1] = n[1] * inv;
                    proto.verts[i].nrm[2] = n[2] * inv;
                    haveAnyNrm = true;
                }
            }
        }

        if (prb.isSkinned && prb.il.hasBone && vbBoneData && prb.vbBoneStride > 0) {
            const uint64_t bOff = origV * prb.vbBoneStride + prb.il.boneOffset;
            if (bOff < prb.vbBoneBytes) {
                proto.boneIndices[i] = DecodeBoneIndex(vbBoneData + bOff, prb.il.boneFmt, prb.vbBoneBytes - UINT(bOff));
            }
        }
    }

    const float dx = bmax[0] - bmin[0];
    const float dy = bmax[1] - bmin[1];
    const float dz = bmax[2] - bmin[2];
    const float maxExt = (std::max)(dx, (std::max)(dy, dz));
    const float diag = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(diag) || maxExt < 0.05f || maxExt > 2500.0f) {
        proto.failed = true;
        proto.verts.clear();
        proto.indices.clear();
        return;
    }

    proto.localCenter[0] = 0.5f * (bmin[0] + bmax[0]);
    proto.localCenter[1] = 0.5f * (bmin[1] + bmax[1]);
    proto.localCenter[2] = 0.5f * (bmin[2] + bmax[2]);
    proto.localRadius = 0.5f * diag;
    proto.hasValidUv = haveAnyUv && ((uMax - uMin) > 1e-4f || (vMax - vMin) > 1e-4f);

    for (uint32_t i = 0; i < triIdxCnt; ++i) {
        proto.indices[i] = static_cast<uint32_t>(rawIdx[i] - minV);
    }

    // Compute smooth normals if missing or degenerate
    if (!haveAnyNrm) {
        for (uint32_t t = 0; t < triIdxCnt; t += 3u) {
            const uint32_t i0 = proto.indices[t + 0u];
            const uint32_t i1 = proto.indices[t + 1u];
            const uint32_t i2 = proto.indices[t + 2u];
            const float* p0 = proto.verts[i0].pos;
            const float* p1 = proto.verts[i1].pos;
            const float* p2 = proto.verts[i2].pos;
            const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
            const float e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
            const float fn[3] = {
                e1[1] * e2[2] - e1[2] * e2[1],
                e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0]
            };
            for (uint32_t idx : { i0, i1, i2 }) {
                proto.verts[idx].nrm[0] += fn[0];
                proto.verts[idx].nrm[1] += fn[1];
                proto.verts[idx].nrm[2] += fn[2];
            }
        }
        for (auto& v : proto.verts) {
            const float nl2 = v.nrm[0] * v.nrm[0] + v.nrm[1] * v.nrm[1] + v.nrm[2] * v.nrm[2];
            if (nl2 > 1e-8f) {
                const float inv = 1.0f / std::sqrt(nl2);
                v.nrm[0] *= inv;
                v.nrm[1] *= inv;
                v.nrm[2] *= inv;
            } else {
                v.nrm[0] = 0.0f;
                v.nrm[1] = 1.0f;
                v.nrm[2] = 0.0f;
            }
        }
    }

    // Generate well-distributed local surfels for Non-RT 3D Voxel GI (up to 192 per prototype)
    const uint32_t triCount = triIdxCnt / 3u;
    const uint32_t step = (std::max)(1u, triCount / kMaxSurfelsPerProto);
    proto.surfels.reserve((std::min)(triCount, kMaxSurfelsPerProto));
    for (uint32_t t = 0; t < triCount && proto.surfels.size() < kMaxSurfelsPerProto; t += step) {
        const auto& v0 = proto.verts[proto.indices[t * 3u + 0u]];
        const auto& v1 = proto.verts[proto.indices[t * 3u + 1u]];
        const auto& v2 = proto.verts[proto.indices[t * 3u + 2u]];
        const float e1[3] = { v1.pos[0] - v0.pos[0], v1.pos[1] - v0.pos[1], v1.pos[2] - v0.pos[2] };
        const float e2[3] = { v2.pos[0] - v0.pos[0], v2.pos[1] - v0.pos[1], v2.pos[2] - v0.pos[2] };
        const float cr[3] = {
            e1[1] * e2[2] - e1[2] * e2[1],
            e1[2] * e2[0] - e1[0] * e2[2],
            e1[0] * e2[1] - e1[1] * e2[0]
        };
        const float area2 = std::sqrt(cr[0] * cr[0] + cr[1] * cr[1] + cr[2] * cr[2]);
        if (area2 < 0.02f) continue;

        LocalSurfel sf{};
        sf.pos[0] = (v0.pos[0] + v1.pos[0] + v2.pos[0]) * (1.0f / 3.0f);
        sf.pos[1] = (v0.pos[1] + v1.pos[1] + v2.pos[1]) * (1.0f / 3.0f);
        sf.pos[2] = (v0.pos[2] + v1.pos[2] + v2.pos[2]) * (1.0f / 3.0f);
        sf.radius = std::clamp(std::sqrt(area2 * 0.5f), 0.35f, 4.0f);
        sf.nrm[0] = cr[0] / area2;
        sf.nrm[1] = cr[1] / area2;
        sf.nrm[2] = cr[2] / area2;
        proto.surfels.push_back(sf);
    }

    if (!prb.isSkinned && !prb.isDynamic && !proto.isDynamic) {
        st.poolVertsUsed += vCount;
        st.poolIndicesUsed += triIdxCnt;
        // Backfill bounding centers & triangle totals for instances registered while staging was in flight
        for (auto& inst : st.staticInstances) {
            if (inst.protoId != prb.protoId) continue;
            const float* lc = proto.localCenter;
            const float* m = &inst.mat[0][0];
            inst.center[0] = m[0] * lc[0] + m[1] * lc[1] + m[2] * lc[2] + m[3];
            inst.center[1] = m[4] * lc[0] + m[5] * lc[1] + m[6] * lc[2] + m[7];
            inst.center[2] = m[8] * lc[0] + m[9] * lc[1] + m[10] * lc[2] + m[11];
            inst.radius = proto.localRadius;
            st.staticTriSum += triCount;
        }
    }
    proto.ready = true;
    st.albedoDirty = true;
    g_albedoDirtyAtomic.store(true, std::memory_order_release);
}

void RunQueuedAlbedoProbes(SceneState& st, ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (!dev || !ctx) return;

    // 1. Poll any previously dispatched ring slots (zero stall)
    for (uint32_t i = 0; i < kAlbedoRingSize; ++i) {
        AlbedoRingSlot& slot = st.albedoRing[i];
        if (!slot.pending) continue;
        D3D11_MAPPED_SUBRESOURCE ms{};
        HRESULT hr = ctx->Map(slot.stTex, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            if (++slot.ageFrames > 30u) slot.pending = false;
            continue;
        }
        if (SUCCEEDED(hr) && ms.pData) {
            const uint16_t* p = static_cast<const uint16_t*>(ms.pData);
            const float r = HalfToFloat(p[0]);
            const float g = HalfToFloat(p[1]);
            const float b = HalfToFloat(p[2]);
            const float peakLuma = HalfToFloat(p[3]);
            const float avgAlpha = HalfToFloat(p[4]);
            const float minAlpha = HalfToFloat(p[5]);
            ctx->Unmap(slot.stTex, 0u);
            if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) && std::isfinite(peakLuma)) {
                if (slot.isEmissive) {
                    if (slot.emitterId < st.staticEmitters.size() && peakLuma > 0.025f) {
                        const float avgLuma = (std::max)(0.2126f * r + 0.7152f * g + 0.0722f * b, 0.02f);
                        const float boost = peakLuma / avgLuma;
                        const float er = (std::max)(0.0f, r * (1.0f + (boost - 1.0f) * 0.55f));
                        const float eg = (std::max)(0.0f, g * (1.0f + (boost - 1.0f) * 0.55f));
                        const float eb = (std::max)(0.0f, b * (1.0f + (boost - 1.0f) * 0.55f));
                        const float normPeak = (std::max)(er, (std::max)(eg, eb));
                        if (normPeak > 0.025f) {
                            StaticEmitter& em = st.staticEmitters[slot.emitterId];
                            em.color[0] = (std::min)(er, 4.0f);
                            em.color[1] = (std::min)(eg, 4.0f);
                            em.color[2] = (std::min)(eb, 4.0f);
                            em.peakLuma = (std::min)(peakLuma, 4.0f);
                            em.active = true;
                            if (slot.protoId < st.protos.size()) {
                                MeshProto& pr = st.protos[slot.protoId];
                                if (peakLuma > pr.emissiveBoost) {
                                    pr.emissiveColor[0] = em.color[0];
                                    pr.emissiveColor[1] = em.color[1];
                                    pr.emissiveColor[2] = em.color[2];
                                    pr.emissiveBoost = em.peakLuma;
                                }
                            }
                            if (!st.loggedFirstEmitter) {
                                st.loggedFirstEmitter = true;
                                LOG("RTX Scene: Captured first 3D world static emitter (pos=%.1f,%.1f,%.1f color=%.2f,%.2f,%.2f peak=%.2f)",
                                    em.pos[0], em.pos[1], em.pos[2], em.color[0], em.color[1], em.color[2], em.peakLuma);
                            }
                        }
                    }
                } else if (slot.protoId < st.protos.size()) {
                    MeshProto& pr = st.protos[slot.protoId];
                    pr.baseAlbedo[0] = std::clamp(r, 0.04f, 1.0f);
                    pr.baseAlbedo[1] = std::clamp(g, 0.04f, 1.0f);
                    pr.baseAlbedo[2] = std::clamp(b, 0.04f, 1.0f);
                    pr.baseAlbedo[3] = 1.0f;
                    pr.hasRealAlbedo = true;
                    if (std::isfinite(avgAlpha) && std::isfinite(minAlpha)) {
                        pr.isCutout = pr.canCutout && (minAlpha < 0.45f && avgAlpha < 0.94f);
                    }
                    st.albedoDirty = true;
                    g_albedoDirtyAtomic.store(true, std::memory_order_release);
                }
            }
        }
        slot.isEmissive = false;
        slot.emitterId = 0;
        slot.pending = false;
        slot.ageFrames = 0;
    }

    if (st.queuedAlbedos.empty() || !st.ensureProbeRes(dev)) {
        for (auto& qa : st.queuedAlbedos) SafeRelease(qa.srv);
        st.queuedAlbedos.clear();
        return;
    }

    // Minimal D3D11 state backup (called right before ReplaceToneMap)
    ID3D11RenderTargetView* oldRtvs[1] = {};
    ID3D11DepthStencilView* oldDsv = nullptr;
    ctx->OMGetRenderTargets(1, oldRtvs, &oldDsv);
    UINT numVp = 1;
    D3D11_VIEWPORT oldVp{};
    ctx->RSGetViewports(&numVp, &oldVp);
    ID3D11VertexShader* oldVs = nullptr;
    ID3D11PixelShader* oldPs = nullptr;
    ctx->VSGetShader(&oldVs, nullptr, nullptr);
    ctx->PSGetShader(&oldPs, nullptr, nullptr);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11SamplerState* oldSamp = nullptr;
    ctx->PSGetShaderResources(0, 1, &oldSrv);
    ctx->PSGetSamplers(0, 1, &oldSamp);
    ID3D11InputLayout* oldIl = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    ctx->IAGetInputLayout(&oldIl);
    ctx->IAGetPrimitiveTopology(&oldTopo);
    ID3D11RasterizerState* oldRs = nullptr;
    ID3D11DepthStencilState* oldDss = nullptr;
    UINT oldSref = 0;
    ID3D11BlendState* oldBs = nullptr;
    FLOAT oldBf[4] = {};
    UINT oldSm = 0;
    ctx->RSGetState(&oldRs);
    ctx->OMGetDepthStencilState(&oldDss, &oldSref);
    ctx->OMGetBlendState(&oldBs, oldBf, &oldSm);

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(st.probeVs, nullptr, 0);
    ctx->PSSetShader(st.probePs, nullptr, 0);
    ctx->PSSetSamplers(0, 1, &st.probeSamp);
    ctx->RSSetState(st.probeRs);
    ctx->OMSetDepthStencilState(st.probeDss, 0);
    const FLOAT zeroBf[4] = {};
    ctx->OMSetBlendState(st.probeBs, zeroBf, 0xFFFFFFFFu);
    D3D11_VIEWPORT vp1{ 0.0f, 0.0f, 2.0f, 1.0f, 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp1);

    for (auto& qa : st.queuedAlbedos) {
        if (!qa.srv) continue;
        // Blit diffuse texture into a 64x64 tile of the shared 2048x2048 atlas (zero CPU stall!)
        if (!qa.isEmissive && qa.protoId < st.protos.size() && st.atlasRtv && st.atlasPs && st.atlasSampWrap) {
            ID3D11Resource* texRes = nullptr;
            qa.srv->GetResource(&texRes);
            if (texRes) {
                uint32_t tileId = UINT32_MAX;
                auto ait = st.texToAtlasTile.find(texRes);
                if (ait != st.texToAtlasTile.end()) {
                    tileId = ait->second;
                } else if (st.nextAtlasTile < 1024u) {
                    tileId = st.nextAtlasTile++;
                    st.texToAtlasTile[texRes] = tileId;
                    const float tx = static_cast<float>((tileId & 31u) * 64u);
                    const float ty = static_cast<float>((tileId >> 5u) * 64u);
                    D3D11_VIEWPORT vpTile{ tx, ty, 64.0f, 64.0f, 0.0f, 1.0f };
                    ctx->RSSetViewports(1, &vpTile);
                    ctx->OMSetRenderTargets(1, &st.atlasRtv, nullptr);
                    ctx->PSSetShader(st.atlasPs, nullptr, 0);
                    ctx->PSSetSamplers(0, 1, &st.atlasSampWrap);
                    ctx->PSSetShaderResources(0, 1, &qa.srv);
                    ctx->Draw(3, 0);
                    // Restore 2x1 probe state for the average/alpha pass right below
                    ctx->RSSetViewports(1, &vp1);
                    ctx->PSSetShader(st.probePs, nullptr, 0);
                    ctx->PSSetSamplers(0, 1, &st.probeSamp);
                }
                texRes->Release();
                if (tileId < 1024u) {
                    st.protos[qa.protoId].atlasTile = tileId;
                    st.protos[qa.protoId].hasAtlasTile = true;
                    st.albedoDirty = true;
                    g_albedoDirtyAtomic.store(true, std::memory_order_release);
                }
            }
        }
        // Find free slot in ring
        AlbedoRingSlot* slot = nullptr;
        for (uint32_t k = 0; k < kAlbedoRingSize; ++k) {
            uint32_t idx = (st.albedoCursor + k) % kAlbedoRingSize;
            if (!st.albedoRing[idx].pending) {
                slot = &st.albedoRing[idx];
                st.albedoCursor = (idx + 1u) % kAlbedoRingSize;
                break;
            }
        }
        if (slot) {
            ctx->OMSetRenderTargets(1, &slot->rtv, nullptr);
            ctx->PSSetShaderResources(0, 1, &qa.srv);
            ctx->Draw(3, 0);
            ctx->CopyResource(slot->stTex, slot->rtTex);
            slot->protoId = qa.protoId;
            slot->emitterId = qa.emitterId;
            slot->isEmissive = qa.isEmissive;
            slot->pending = true;
            slot->ageFrames = 0;
        }
        SafeRelease(qa.srv);
    }
    st.queuedAlbedos.clear();

    // Restore D3D11 state cleanly
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, oldRtvs, oldDsv);
    if (numVp > 0) ctx->RSSetViewports(1, &oldVp);
    ctx->VSSetShader(oldVs, nullptr, 0);
    ctx->PSSetShader(oldPs, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &oldSrv);
    ctx->PSSetSamplers(0, 1, &oldSamp);
    ctx->IASetInputLayout(oldIl);
    ctx->IASetPrimitiveTopology(oldTopo);
    ctx->RSSetState(oldRs);
    ctx->OMSetDepthStencilState(oldDss, oldSref);
    ctx->OMSetBlendState(oldBs, oldBf, oldSm);

    SafeRelease(oldRtvs[0]);
    SafeRelease(oldDsv);
    SafeRelease(oldVs);
    SafeRelease(oldPs);
    SafeRelease(oldSrv);
    SafeRelease(oldSamp);
    SafeRelease(oldIl);
    SafeRelease(oldRs);
    SafeRelease(oldDss);
    SafeRelease(oldBs);
}

} // namespace

namespace VRRtxScene {

void OnCreateInputLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* descs, UINT count) {
    if (!il || !descs || count == 0) return;

    InputLayoutInfo info{};
    UINT slotOffsets[16] = {};
    for (UINT i = 0; i < count; ++i) {
        const auto& e = descs[i];
        if (!e.SemanticName || e.InputSlot >= 16u) continue;
        const UINT byteSz = FormatByteSize(e.Format);
        const UINT off = (e.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT)
                             ? slotOffsets[e.InputSlot]
                             : e.AlignedByteOffset;
        if (byteSz > 0) slotOffsets[e.InputSlot] = off + byteSz;

        if (e.InputSlotClass != D3D11_INPUT_PER_VERTEX_DATA) continue;
        if (_stricmp(e.SemanticName, "POSITION") == 0 && e.SemanticIndex == 0) {
            info.valid = (byteSz >= 6u);
            info.posSlot = e.InputSlot;
            info.posOffset = off;
            info.posFmt = e.Format;
        } else if (_stricmp(e.SemanticName, "NORMAL") == 0 && e.SemanticIndex == 0) {
            info.hasNrm = (byteSz >= 3u);
            info.nrmSlot = e.InputSlot;
            info.nrmOffset = off;
            info.nrmFmt = e.Format;
        } else if (_stricmp(e.SemanticName, "TEXCOORD") == 0 && e.SemanticIndex == 0) {
            info.hasUv = (byteSz >= 4u);
            info.uvSlot = e.InputSlot;
            info.uvOffset = off;
            info.uvFmt = e.Format;
        } else if (_stricmp(e.SemanticName, "BLENDINDICES") == 0 && e.SemanticIndex == 0) {
            info.hasBone = (byteSz >= 1u);
            info.boneSlot = e.InputSlot;
            info.boneOffset = off;
            info.boneFmt = e.Format;
        }
    }

    AcquireSRWLockExclusive(&g_metaLock);
    if (info.valid) {
        g_ilMap[il] = info;
    } else {
        g_ilMap.erase(il);
    }
    ReleaseSRWLockExclusive(&g_metaLock);
}

void OnCreateVertexShader(ID3D11VertexShader* vs, const void* bytecode, SIZE_T size) {
    if (!vs || !bytecode || size < 36) return;

    const auto* bytes = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(bytes, "DXBC", 4) != 0) return;

    const uint32_t ver1 = ReadU32(bytes + 20);
    const uint32_t totalSize = ReadU32(bytes + 24);
    const uint32_t chunkCount = ReadU32(bytes + 28);
    if (ver1 != 1 || totalSize < 36 || totalSize > size || chunkCount == 0 || chunkCount > 64) return;
    if (32u + chunkCount * 4u > totalSize) return;

    VertexShaderInfo info{};
    bool parsed = false;

    for (uint32_t ci = 0; ci < chunkCount; ++ci) {
        const uint32_t off = ReadU32(bytes + 32u + ci * 4u);
        if (off > totalSize - 8u) continue;
        if (std::memcmp(bytes + off, "RDEF", 4) != 0) continue;

        const uint32_t rdefSize = ReadU32(bytes + off + 4u);
        if (rdefSize < 28u || rdefSize > totalSize - (off + 8u)) break;

        const uint8_t* rdef = bytes + off + 8u;
        const uint32_t cbCount  = (std::min)(ReadU32(rdef + 0), 64u);
        const uint32_t cbOffset = ReadU32(rdef + 4);
        const uint32_t rbCount  = (std::min)(ReadU32(rdef + 8), 256u);
        const uint32_t rbOffset = ReadU32(rdef + 12);
        const uint16_t version  = ReadU16(rdef + 16);
        const uint16_t progType = ReadU16(rdef + 18);
        if (progType != 0xFFFEu) break; // Vertex Shaders only

        const uint32_t rbStride = (version >= 0x0501u) ? 40u : 32u;
        if (rbOffset <= rdefSize) {
            for (uint32_t j = 0; j < rbCount; ++j) {
                const uint32_t ro = rbOffset + j * rbStride;
                if (ro > rdefSize || rdefSize - ro < 32u) break;
                const uint32_t rnOff = ReadU32(rdef + ro + 0);
                const uint32_t rtype = ReadU32(rdef + ro + 4);
                const uint32_t bindPt = ReadU32(rdef + ro + 20);
                if (rtype == 0u && bindPt < 14u) { // D3D_SIT_CBUFFER
                    if (RdefStrEq(rdef, rdefSize, rnOff, "ObjectV")) {
                        info.objCbSlot = static_cast<uint8_t>(bindPt);
                    } else if (RdefStrEq(rdef, rdefSize, rnOff, "SceneV")) {
                        info.sceneCbSlot = static_cast<uint8_t>(bindPt);
                    }
                } else if ((rtype == 2u || rtype == 1u) && bindPt < 128u) { // D3D_SIT_TEXTURE / TBUFFER
                    if (RdefStrEq(rdef, rdefSize, rnOff, "g_Buf_InstanceTQuats")) {
                        info.instBufSlot = static_cast<uint8_t>(bindPt);
                    }
                }
            }
        }

        if (cbOffset <= rdefSize && info.objCbSlot != 0xFF) {
            const uint32_t varStride = (version >= 0x0500u) ? 40u : 24u;
            for (uint32_t j = 0; j < cbCount; ++j) {
                const uint32_t co = cbOffset + j * 24u;
                if (co > rdefSize || rdefSize - co < 24u) break;
                const uint32_t cbNameOff = ReadU32(rdef + co + 0);
                if (!RdefStrEq(rdef, rdefSize, cbNameOff, "ObjectV")) continue;

                const uint32_t varCnt = (std::min)(ReadU32(rdef + co + 4u), 256u);
                const uint32_t varOffset = ReadU32(rdef + co + 8u);
                if (varOffset > rdefSize) continue;
                for (uint32_t k = 0; k < varCnt; ++k) {
                    const uint32_t vo = varOffset + k * varStride;
                    if (vo > rdefSize || rdefSize - vo < 24u) break;
                    const uint32_t vnOff = ReadU32(rdef + vo + 0);
                    const uint32_t vStart = ReadU32(rdef + vo + 4);
                    const uint32_t vSize = ReadU32(rdef + vo + 8);
                    const uint32_t vFlags = ReadU32(rdef + vo + 12u);
                    if ((vFlags & 2u) == 0u) continue; // D3D_SVF_USED
                    if (RdefStrEq(rdef, rdefSize, vnOff, "GbxVisualToWorld") && vSize >= 48u) {
                        info.worldMatOff = vStart;
                        info.hasWorldMat = true;
                    } else if (RdefStrEq(rdef, rdefSize, vnOff, "g_CBufferV_Draw") && vSize >= 48u) {
                        info.worldMatOff = vStart;
                        info.hasWorldMat = true;
                        info.isZOnly = true;
                    } else if (RdefStrEq(rdef, rdefSize, vnOff, "GbxVisualToCamera") && vSize >= 48u) {
                        info.camMatOff = vStart;
                        info.hasCamMat = true;
                    } else if (RdefStrEq(rdef, rdefSize, vnOff, "GbxInstanceStart") && vSize >= 4u) {
                        info.instStartOff = vStart;
                        info.hasInstStart = true;
                    } else if (RdefStrEq(rdef, rdefSize, vnOff, "GbxBonesToVisuals") && vSize >= 48u) {
                        info.bonesOff = vStart;
                        info.boneCount = std::clamp(vSize / 48u, 1u, 64u);
                        info.isSkinned = true;
                    }
                }
            }
        }
        parsed = true;
        break;
    }

    if (parsed && info.objCbSlot != 0xFF && (info.hasWorldMat || info.hasCamMat || info.instBufSlot != 0xFF)) {
        info.valid = true;
    }

    AcquireSRWLockExclusive(&g_metaLock);
    if (info.valid) {
        g_vsMap[vs] = info;
    } else {
        g_vsMap.erase(vs);
    }
    ReleaseSRWLockExclusive(&g_metaLock);
}

void OnVSSetShader(ID3D11DeviceContext*, ID3D11VertexShader* vs) {
    if (!VRRtx::IsActive()) return;
    VertexShaderInfo found{};
    if (vs) {
        AcquireSRWLockShared(&g_metaLock);
        auto it = g_vsMap.find(vs);
        if (it != g_vsMap.end()) found = it->second;
        ReleaseSRWLockShared(&g_metaLock);
    }
    t_fastVsValid = found.valid;
    t_fastVsSkinned = found.isSkinned;
    t_fastVsZOnly = found.isZOnly;
    t_fastVsHasInst = (found.instBufSlot != 0xFF);
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    st.curVs = vs;
    st.curVsInfo = found;
}

void OnIASetInputLayout(ID3D11DeviceContext*, ID3D11InputLayout* il) {
    if (!VRRtx::IsActive()) return;
    InputLayoutInfo found{};
    if (il) {
        AcquireSRWLockShared(&g_metaLock);
        auto it = g_ilMap.find(il);
        if (it != g_ilMap.end()) found = it->second;
        ReleaseSRWLockShared(&g_metaLock);
    }
    t_fastIlValid = found.valid;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    st.curIl = il;
    st.curIlInfo = found;
}

void OnOMSetBlendState(ID3D11DeviceContext*, ID3D11BlendState* bs) {
    if (!VRRtx::IsActive()) return;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    if (bs == st.lastBs) return;
    st.lastBs = bs;
    if (!bs) {
        st.curBlendEnabled = false;
        t_fastBlendEnabled = false;
        return;
    }
    D3D11_BLEND_DESC bd{};
    bs->GetDesc(&bd);
    st.curBlendEnabled = (bd.RenderTarget[0].BlendEnable != FALSE);
    t_fastBlendEnabled = st.curBlendEnabled;
}

void OnClearState(ID3D11DeviceContext*) {
    t_fastVsValid = false;
    t_fastVsSkinned = false;
    t_fastVsZOnly = false;
    t_fastVsHasInst = false;
    t_fastIlValid = false;
    t_fastBlendEnabled = false;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    st.curVs = nullptr;
    st.curVsInfo = {};
    st.curIl = nullptr;
    st.curIlInfo = {};
    st.lastBs = nullptr;
    st.curBlendEnabled = false;
}

void OnMap(ID3D11DeviceContext*, ID3D11Resource* res, UINT sub, D3D11_MAP mapType,
           const D3D11_MAPPED_SUBRESOURCE* mapped) {
    if (!VRRtx::IsActive() || !res || !mapped || !mapped->pData || sub != 0) return;
    if (mapType != D3D11_MAP_WRITE_DISCARD && mapType != D3D11_MAP_WRITE) {
        return;
    }

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    const BufMeta meta = QueryBufMetaCached(st, res);
    if (!meta.isBuffer) return;

    const bool isCb = (meta.bindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0 && meta.byteWidth > 0 && meta.byteWidth <= kMaxCbShadowBytes;
    const bool isInst = (st.trackedInstBufs.find(res) != st.trackedInstBufs.end()) && meta.byteWidth > 0 && meta.byteWidth <= kMaxInstBufBytes;
    if (!isCb && !isInst) return;

    if (st.shadowBufs.size() > 2048u) return;
    ShadowBuf& sb = st.shadowBufs[res];
    sb.byteWidth = meta.byteWidth;
    sb.isConstBuf = isCb;
    sb.isInstBuf = isInst;
    sb.mappedPtr = mapped->pData;
    g_hasActiveMapped.store(true, std::memory_order_relaxed);
    if (sb.data.size() != meta.byteWidth) sb.data.resize(meta.byteWidth, 0);
}

void OnUnmap(ID3D11DeviceContext*, ID3D11Resource* res, UINT sub) {
    if (!res || sub != 0) return;
    if (!VRRtx::IsActive() && !g_hasActiveMapped.load(std::memory_order_relaxed)) return;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    auto it = st.shadowBufs.find(res);
    if (it == st.shadowBufs.end() || !it->second.mappedPtr) return;
    ShadowBuf& sb = it->second;
    void* const srcPtr = sb.mappedPtr;
    const uint32_t prevLen = sb.byteWidth;
    sb.mappedPtr = nullptr;

    if (!VRRtx::IsActive()) return;
    const BufMeta meta = QueryBufMetaFresh(res);
    const uint32_t maxBytes = sb.isInstBuf ? kMaxInstBufBytes : kMaxCbShadowBytes;
    if (!meta.isBuffer || meta.byteWidth == 0 || meta.byteWidth > maxBytes) {
        st.shadowBufs.erase(it);
        st.bufMetaCache.erase(res);
        return;
    }
    const uint32_t copyLen = (std::min)(prevLen, meta.byteWidth);
    if (copyLen == 0) {
        st.shadowBufs.erase(it);
        return;
    }
    if (sb.data.size() < copyLen) sb.data.resize(meta.byteWidth, 0);
    if (!SafeCopyMem(sb.data.data(), srcPtr, copyLen)) {
        st.shadowBufs.erase(it);
        return;
    }
    sb.byteWidth = copyLen;
    sb.filled = true;
}

void OnUpdateSubresource(ID3D11DeviceContext*, ID3D11Resource* res, UINT sub,
                         const D3D11_BOX* box, const void* srcData) {
    if (!VRRtx::IsActive() || !res || !srcData || sub != 0) return;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    const BufMeta meta = QueryBufMetaCached(st, res);
    if (!meta.isBuffer) return;

    const bool isCb = (meta.bindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0 && meta.byteWidth > 0 && meta.byteWidth <= kMaxCbShadowBytes;
    const bool isInst = (st.trackedInstBufs.find(res) != st.trackedInstBufs.end()) && meta.byteWidth > 0 && meta.byteWidth <= kMaxInstBufBytes;
    if (!isCb && !isInst) return;

    if (st.shadowBufs.size() > 2048u) return;
    ShadowBuf& sb = st.shadowBufs[res];
    sb.byteWidth = meta.byteWidth;
    sb.isConstBuf = isCb;
    sb.isInstBuf = isInst;
    sb.mappedPtr = nullptr;
    if (sb.data.size() != meta.byteWidth) sb.data.resize(meta.byteWidth, 0);

    bool copied = false;
    if (!box) {
        copied = SafeCopyMem(sb.data.data(), srcData, meta.byteWidth);
    } else if (box->right > box->left && box->right <= meta.byteWidth) {
        copied = SafeCopyMem(sb.data.data() + box->left, srcData, box->right - box->left);
    }
    if (copied) {
        sb.filled = true;
    }
}

void OnDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT instanceCount,
                   UINT startIndex, INT baseVertex, UINT startInstance,
                   bool isEye0, bool skipByPsRole,
                   int8_t lightTexSlot, bool isAdditiveLight,
                   bool allowDynamic, bool isMainGbufPass,
                   bool isUnknownPs, bool isDefRead,
                   int8_t diffuseSlot, bool psHasDiscard) {
    if (!VRRtx::IsActive() || !ctx || !isEye0 || skipByPsRole ||
        indexCount < 3u || indexCount > 600000u || instanceCount == 0u) {
        return;
    }

    // Layer 1: Lock-free ~5 ns early exit on non-matching draws
    const bool isEmissiveDraw = (lightTexSlot >= 0 || isAdditiveLight);
    if (isDefRead && !isEmissiveDraw) return;
    if (!t_fastVsValid || !t_fastIlValid) return;
    if (t_fastBlendEnabled && !isAdditiveLight) return;
    if (t_fastVsSkinned && (t_fastVsZOnly || !allowDynamic || !isMainGbufPass)) return;
    if (!t_fastVsSkinned && !allowDynamic && !isEmissiveDraw && t_fastVsHasInst) {
        if (g_fastStaticCapFull.load(std::memory_order_relaxed)) return;
        if (g_fastStaticThrottle.load(std::memory_order_relaxed) &&
            !g_fastStaticScanThisFrame.load(std::memory_order_relaxed)) {
            return;
        }
    }

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    if ((st.curBlendEnabled && !isAdditiveLight) || !st.curVsInfo.valid || !st.curIlInfo.valid) return;
    if (st.curVsInfo.isSkinned && (st.curVsInfo.isZOnly || !allowDynamic || !isMainGbufPass)) return;

    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology(&topo);
    if (topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) return;

    const VertexShaderInfo vs = st.curVsInfo;
    const InputLayoutInfo il = st.curIlInfo;
    const bool isDynDraw = (vs.isSkinned || allowDynamic);

    // Fetch ObjectV CB (+ read SceneV camera strictly from main G-buffer pass!)
    ID3D11Buffer* objCb = nullptr;
    ctx->VSGetConstantBuffers(vs.objCbSlot, 1, &objCb);
    if (!objCb) return;
    auto objIt = st.shadowBufs.find(objCb);
    const bool hasObj = (objIt != st.shadowBufs.end() && objIt->second.filled);
    objCb->Release();
    if (!hasObj) return;
    const ShadowBuf& objSb = objIt->second;

    bool hasDrawCam = false;
    float drawW2C[12] = {}, drawEye[3] = {};
    if (vs.sceneCbSlot != 0xFF || (vs.hasCamMat && isMainGbufPass)) {
        const UINT scnSlot = (vs.sceneCbSlot != 0xFF) ? UINT(vs.sceneCbSlot) : 13u;
        ID3D11Buffer* scnCb = nullptr;
        ctx->VSGetConstantBuffers(scnSlot, 1, &scnCb);
        if (scnCb) {
            auto sIt = st.shadowBufs.find(scnCb);
            if (sIt != st.shadowBufs.end() && sIt->second.filled) {
                hasDrawCam = ExtractSceneCamFromBuffer(sIt->second, drawW2C, drawEye);
                if (hasDrawCam && isMainGbufPass) {
                    std::memcpy(st.lastW2C, drawW2C, sizeof(drawW2C));
                    std::memcpy(st.lastEye, drawEye, sizeof(drawEye));
                    st.hasSceneCam = true;
                }
            }
            scnCb->Release();
        }
    }

    // Resolve world 3x4 transform(s)
    std::array<float, 12> singleMat{};
    std::vector<std::array<float, 12>> instMats;
    bool usedInstArray = false;
    bool usedCamFallback = false;

    if (vs.instBufSlot != 0xFF && vs.hasInstStart && vs.instStartOff + 4u <= objSb.byteWidth) {
        const uint32_t instStart = ReadU32(objSb.data.data() + vs.instStartOff);
        if (instStart != 0xFFFFFFFFu) {
            ID3D11ShaderResourceView* instSrv = nullptr;
            ctx->VSGetShaderResources(vs.instBufSlot, 1, &instSrv);
            if (instSrv) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
                instSrv->GetDesc(&srvd);
                ID3D11Resource* instRes = nullptr;
                instSrv->GetResource(&instRes);
                instSrv->Release();
                if (instRes) {
                    const BufMeta im = QueryBufMetaFresh(instRes);
                    if (im.isBuffer && im.byteWidth > 0 && im.byteWidth <= kMaxInstBufBytes) {
                        st.trackedInstBufs.insert(instRes);
                        auto it = st.shadowBufs.find(instRes);
                        if (it != st.shadowBufs.end() && it->second.filled) {
                            const ShadowBuf& isb = it->second;
                            const uint32_t maxInst = (std::min)(instanceCount, 256u);
                            const uint32_t firstElem = (srvd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER)
                                                           ? srvd.Buffer.FirstElement
                                                           : 0u;
                            instMats.reserve(maxInst);
                            for (uint32_t k = 0; k < maxInst; ++k) {
                                const uint64_t elemBase = uint64_t(firstElem) + (uint64_t(instStart) + startInstance + k) * 2ull;
                                const uint64_t byteOff = elemBase * 16ull;
                                if (byteOff + 32ull > isb.byteWidth) break;
                                float q[4], t[3], mat[12];
                                std::memcpy(q, isb.data.data() + byteOff, 16u);
                                std::memcpy(t, isb.data.data() + byteOff + 16u, 12u);
                                if (QuatTransTo3x4(q, t, mat)) {
                                    std::array<float, 12> am{};
                                    std::memcpy(am.data(), mat, 48u);
                                    instMats.push_back(am);
                                }
                            }
                            usedInstArray = !instMats.empty();
                        } else if (st.pendingInstSet.find(instRes) == st.pendingInstSet.end() &&
                                   st.pendingInstReadbacks.size() < 8u) {
                            ID3D11Device* dev = nullptr;
                            ctx->GetDevice(&dev);
                            if (dev) {
                                ID3D11Buffer* stBuf = CreateStagingSlice(dev, ctx, static_cast<ID3D11Buffer*>(instRes), 0u, im.byteWidth);
                                dev->Release();
                                if (stBuf) {
                                    st.pendingInstSet.insert(instRes);
                                    st.pendingInstReadbacks.push_back({ instRes, stBuf, im.byteWidth, 0u });
                                }
                            }
                        }
                    }
                    instRes->Release();
                }
            }
            if (!usedInstArray) return;
        }
    }

    // Non-instanced ZOnly/shadow/cubemap passes include car shadow casters and reflection passes — skip!
    if (!usedInstArray && (!isMainGbufPass || vs.isZOnly)) return;

    if (!usedInstArray) {
        bool okMat = false;
        if (vs.hasWorldMat && vs.worldMatOff + 48u <= objSb.byteWidth) {
            std::memcpy(singleMat.data(), objSb.data.data() + vs.worldMatOff, 48u);
            okMat = IsValidRigid3x4(singleMat.data());
        }
        if (!okMat && vs.hasCamMat && vs.camMatOff + 48u <= objSb.byteWidth && (hasDrawCam || st.hasSceneCam)) {
            float v2c[12];
            std::memcpy(v2c, objSb.data.data() + vs.camMatOff, 48u);
            if (IsValidRigid3x4(v2c)) {
                ComposeCamToWorld(hasDrawCam ? drawW2C : st.lastW2C,
                                  hasDrawCam ? drawEye : st.lastEye,
                                  v2c, singleMat.data());
                okMat = IsValidRigid3x4(singleMat.data());
                usedCamFallback = okMat;
            }
        }
        if (!okMat) return;
    }

    bool localIsDyn = isDynDraw;
    if (!localIsDyn && isUnknownPs && !usedInstArray && isMainGbufPass && !vs.isZOnly && st.curCarValid) {
        const float cx = singleMat[3] - st.curCarPos[0];
        const float cy = singleMat[7] - st.curCarPos[1];
        const float cz = singleMat[11] - st.curCarPos[2];
        if (cx * cx + cy * cy + cz * cz < 6.5f * 6.5f) {
            localIsDyn = true;
        }
    }

    // DefRead duplicates geometry already captured in DefWrite, but DefReadP1 SelfIllum feeds static emitters.
    if (isDefRead) {
        if (!vs.isSkinned && !vs.isZOnly && !localIsDyn && isEmissiveDraw) {
            if (usedInstArray) {
                for (const auto& am : instMats) {
                    RegisterStaticEmitter(st, ctx, UINT32_MAX, am.data(), lightTexSlot, isAdditiveLight);
                }
            } else {
                RegisterStaticEmitter(st, ctx, UINT32_MAX, singleMat.data(), lightTexSlot, isAdditiveLight);
            }
        }
        return;
    }

    // Fetch Index & Vertex Buffers
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    ctx->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    if (!ib || (ibFmt != DXGI_FORMAT_R16_UINT && ibFmt != DXGI_FORMAT_R32_UINT)) {
        SafeRelease(ib);
        return;
    }

    ID3D11Buffer* vbPos = nullptr;
    UINT vbPosStride = 0, vbPosOff = 0;
    ctx->IAGetVertexBuffers(il.posSlot, 1, &vbPos, &vbPosStride, &vbPosOff);
    if (!vbPos || vbPosStride == 0) {
        SafeRelease(vbPos);
        SafeRelease(ib);
        return;
    }

    ProtoKey key{ vbPos, ib, startIndex, indexCount, baseVertex, st.curIl };
    uint32_t protoId = 0;
    auto pit = st.protoLookup.find(key);

    // Layer 2: Never let dynamic/car protos register static 3D emitters along the road
    const bool protoKnownDyn = (pit != st.protoLookup.end() && st.protos[pit->second].isDynamic);
    if (!vs.isSkinned && !vs.isZOnly && !isDynDraw && !protoKnownDyn && isEmissiveDraw) {
        const uint32_t emProtoId = (pit != st.protoLookup.end()) ? pit->second : UINT32_MAX;
        if (usedInstArray) {
            for (const auto& am : instMats) {
                RegisterStaticEmitter(st, ctx, emProtoId, am.data(), lightTexSlot, isAdditiveLight);
            }
        } else {
            RegisterStaticEmitter(st, ctx, emProtoId, singleMat.data(), lightTexSlot, isAdditiveLight);
        }
    }

    if (pit != st.protoLookup.end()) {
        protoId = pit->second;
        if (isDynDraw && !st.protos[protoId].isDynamic) {
            st.protos[protoId].isDynamic = true;
            const size_t purged = PurgeProtoFromStatic(st, protoId);
            if (purged > 0) {
                LOG("RTX Scene: Reclassified proto=%u as dynamic via PS flag and purged %zu leaked static instances",
                    protoId, purged);
            }
        }
    } else if (st.protos.size() < (isDynDraw ? kMaxStaticProtos : (kMaxStaticProtos - 16u)) && st.newProtosThisFrame < kMaxNewProtosPerFrame) {
        const BufMeta ibMeta = QueryBufMetaFresh(ib);
        const BufMeta vbPosMeta = QueryBufMetaFresh(vbPos);
        const UINT idxStride = (ibFmt == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
        const uint64_t ibStartByte = uint64_t(ibOff) + uint64_t(startIndex) * idxStride;
        const uint64_t ibSliceBytes = uint64_t(indexCount) * idxStride;

        if (ibMeta.isBuffer && vbPosMeta.isBuffer &&
            ibStartByte + ibSliceBytes <= ibMeta.byteWidth &&
            vbPosOff < vbPosMeta.byteWidth &&
            ibSliceBytes <= uint64_t(kMaxProtoIndices) * 4ull) {
            ID3D11Device* dev = nullptr;
            ctx->GetDevice(&dev);
            if (dev) {
                const UINT copyVbPosBytes = (std::min)(vbPosMeta.byteWidth - vbPosOff, 4u * 1024u * 1024u);
                ID3D11Buffer* stIb = CreateStagingSlice(dev, ctx, ib, UINT(ibStartByte), UINT(ibSliceBytes));
                ID3D11Buffer* stVbPos = stIb ? CreateStagingSlice(dev, ctx, vbPos, vbPosOff, copyVbPosBytes) : nullptr;

                ID3D11Buffer* stVbNrm = nullptr;
                UINT vbNrmStride = 0, copyVbNrmBytes = 0;
                if (stVbPos && il.hasNrm && il.nrmSlot != il.posSlot) {
                    ID3D11Buffer* vbNrm = nullptr;
                    UINT vbNrmOff = 0;
                    ctx->IAGetVertexBuffers(il.nrmSlot, 1, &vbNrm, &vbNrmStride, &vbNrmOff);
                    if (vbNrm && vbNrmStride > 0) {
                        const BufMeta nm = QueryBufMetaFresh(vbNrm);
                        if (nm.isBuffer && vbNrmOff < nm.byteWidth) {
                            copyVbNrmBytes = (std::min)(nm.byteWidth - vbNrmOff, 4u * 1024u * 1024u);
                            stVbNrm = CreateStagingSlice(dev, ctx, vbNrm, vbNrmOff, copyVbNrmBytes);
                        }
                    }
                    SafeRelease(vbNrm);
                }

                ID3D11Buffer* stVbUv = nullptr;
                UINT vbUvStride = 0, copyVbUvBytes = 0;
                if (stVbPos && il.hasUv && il.uvSlot != il.posSlot && il.uvSlot != il.nrmSlot) {
                    ID3D11Buffer* vbUv = nullptr;
                    UINT vbUvOff = 0;
                    ctx->IAGetVertexBuffers(il.uvSlot, 1, &vbUv, &vbUvStride, &vbUvOff);
                    if (vbUv && vbUvStride > 0) {
                        const BufMeta um = QueryBufMetaFresh(vbUv);
                        if (um.isBuffer && vbUvOff < um.byteWidth) {
                            copyVbUvBytes = (std::min)(um.byteWidth - vbUvOff, 4u * 1024u * 1024u);
                            stVbUv = CreateStagingSlice(dev, ctx, vbUv, vbUvOff, copyVbUvBytes);
                        }
                    }
                    SafeRelease(vbUv);
                }

                ID3D11Buffer* stVbBone = nullptr;
                UINT vbBoneStride = 0, copyVbBoneBytes = 0;
                if (stVbPos && vs.isSkinned && il.hasBone && il.boneSlot != il.posSlot) {
                    ID3D11Buffer* vbBone = nullptr;
                    UINT vbBoneOff = 0;
                    ctx->IAGetVertexBuffers(il.boneSlot, 1, &vbBone, &vbBoneStride, &vbBoneOff);
                    if (vbBone && vbBoneStride > 0) {
                        const BufMeta bm = QueryBufMetaFresh(vbBone);
                        if (bm.isBuffer && vbBoneOff < bm.byteWidth) {
                            copyVbBoneBytes = (std::min)(bm.byteWidth - vbBoneOff, 2u * 1024u * 1024u);
                            stVbBone = CreateStagingSlice(dev, ctx, vbBone, vbBoneOff, copyVbBoneBytes);
                        }
                    }
                    SafeRelease(vbBone);
                }
                dev->Release();

                if (stIb && stVbPos) {
                    protoId = static_cast<uint32_t>(st.protos.size());
                    MeshProto mp{};
                    mp.id = protoId;
                    mp.isDynamic = isDynDraw;
                    st.protos.push_back(std::move(mp));
                    st.protoLookup[key] = protoId;

                    PendingProtoReadback prb{};
                    prb.protoId = protoId;
                    prb.stIb = stIb;
                    prb.stVbPos = stVbPos;
                    prb.stVbNrm = stVbNrm;
                    prb.stVbUv = stVbUv;
                    prb.stVbBone = stVbBone;
                    prb.ibBytes = UINT(ibSliceBytes);
                    prb.ibFmt = ibFmt;
                    prb.indexCount = indexCount;
                    prb.baseVertex = baseVertex;
                    prb.vbPosBytes = copyVbPosBytes;
                    prb.vbPosStride = vbPosStride;
                    prb.vbNrmBytes = copyVbNrmBytes;
                    prb.vbNrmStride = vbNrmStride;
                    prb.vbUvBytes = copyVbUvBytes;
                    prb.vbUvStride = vbUvStride;
                    prb.vbBoneBytes = copyVbBoneBytes;
                    prb.vbBoneStride = vbBoneStride;
                    prb.il = il;
                    prb.isSkinned = vs.isSkinned;
                    prb.isDynamic = isDynDraw;
                    st.pendingProtos.push_back(prb);
                    ++st.newProtosThisFrame;
                } else {
                    SafeRelease(stIb);
                    SafeRelease(stVbPos);
                    SafeRelease(stVbNrm);
                    SafeRelease(stVbUv);
                    SafeRelease(stVbBone);
                    SafeRelease(vbPos);
                    SafeRelease(ib);
                    return;
                }
            } else {
                SafeRelease(vbPos);
                SafeRelease(ib);
                return;
            }
        } else {
            SafeRelease(vbPos);
            SafeRelease(ib);
            return;
        }
    } else {
        SafeRelease(vbPos);
        SafeRelease(ib);
        return;
    }

    SafeRelease(vbPos);
    SafeRelease(ib);

    MeshProto& proto = st.protos[protoId];
    if (proto.failed) return;

    // Queue 1x1 mip-10 albedo probe from resolved TMapDiffuse / TMapDiffuse_Gbx_Opacity slot on non-ZOnly opaque passes
    if (!st.curBlendEnabled && !vs.isZOnly && diffuseSlot >= 0 && !proto.albedoProbed && st.queuedAlbedos.size() < kMaxAlbedosPerFrame) {
        ID3D11ShaderResourceView* diffSrv = nullptr;
        ctx->PSGetShaderResources(UINT(diffuseSlot), 1, &diffSrv);
        if (diffSrv) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            diffSrv->GetDesc(&sd);
            if (sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                proto.canCutout = psHasDiscard;
                st.queuedAlbedos.push_back({ protoId, 0u, false, diffSrv });
                proto.albedoProbed = true;
            } else {
                diffSrv->Release();
            }
        }
    }

    // Layer 3: Dynamic cars (both skinned bone-animated AND rigid custom car parts/wheels/spoilers)
    // go into the per-frame dynamic BLAS stream — NEVER into staticInstances!
    if (localIsDyn || proto.isDynamic) {
        constexpr size_t kMaxDynFrameIndices = 96000u; // 32K tris cap for CPU skinning/BLAS budget
        if (!isMainGbufPass || vs.isZOnly || usedInstArray || !proto.ready ||
            st.dynDrawsThisFrame >= kMaxDynDrawsPerFrame ||
            st.dynVerts.size() + proto.verts.size() > kMaxDynVerts ||
            st.dynIndices.size() + proto.indices.size() > kMaxDynIndices ||
            (st.dynDrawsThisFrame > 0 && st.dynIndices.size() + proto.indices.size() > kMaxDynFrameIndices)) {
            return;
        }
        const uint64_t qx = static_cast<uint64_t>(static_cast<uint32_t>(std::lround(singleMat[3] * 10.0f)));
        const uint64_t qy = static_cast<uint64_t>(static_cast<uint32_t>(std::lround(singleMat[7] * 10.0f)));
        const uint64_t qz = static_cast<uint64_t>(static_cast<uint32_t>(std::lround(singleMat[11] * 10.0f)));
        const uint64_t dynKey = (uint64_t(protoId) << 44) ^ (qx * 73856093ull) ^ (qy * 19349663ull) ^ (qz * 83492791ull);
        if (!st.dynDrawDedup.insert(dynKey).second) {
            return; // skip duplicate cubemap / extra pass of same car at exact same pose
        }

        const float r0l2 = singleMat[0] * singleMat[0] + singleMat[1] * singleMat[1] + singleMat[2] * singleMat[2];
        const bool isUnitScale = (std::fabs(r0l2 - 1.0f) < 0.08f);
        const uint32_t vStart = static_cast<uint32_t>(st.dynVerts.size());

        if (vs.isSkinned && il.hasBone && !proto.boneIndices.empty()) {
            const uint32_t bCount = vs.boneCount;
            if (bCount == 0 || vs.bonesOff + bCount * 48u > objSb.byteWidth) return;
            float boneToWorld[64][12];
            const uint8_t* boneBase = objSb.data.data() + vs.bonesOff;
            for (uint32_t b = 0; b < bCount; ++b) {
                float bm[12];
                std::memcpy(bm, boneBase + b * 48u, 48u);
                MulAffine3x4(singleMat.data(), bm, boneToWorld[b]);
            }
            st.dynVerts.resize(vStart + proto.verts.size());
            for (size_t i = 0; i < proto.verts.size(); ++i) {
                const auto& sv = proto.verts[i];
                const uint32_t bi = (i < proto.boneIndices.size())
                                        ? (std::min)(uint32_t(proto.boneIndices[i]), bCount - 1u)
                                        : 0u;
                const float* m = boneToWorld[bi];
                VRRtxWorldVert& dv = st.dynVerts[vStart + i];
                dv.pos[0] = m[0] * sv.pos[0] + m[1] * sv.pos[1] + m[2] * sv.pos[2] + m[3];
                dv.pos[1] = m[4] * sv.pos[0] + m[5] * sv.pos[1] + m[6] * sv.pos[2] + m[7];
                dv.pos[2] = m[8] * sv.pos[0] + m[9] * sv.pos[1] + m[10] * sv.pos[2] + m[11];
                dv.u = sv.u;
                float nx = m[0] * sv.nrm[0] + m[1] * sv.nrm[1] + m[2] * sv.nrm[2];
                float ny = m[4] * sv.nrm[0] + m[5] * sv.nrm[1] + m[6] * sv.nrm[2];
                float nz = m[8] * sv.nrm[0] + m[9] * sv.nrm[1] + m[10] * sv.nrm[2];
                if (!isUnitScale) {
                    const float nl2 = nx * nx + ny * ny + nz * nz;
                    if (nl2 > 1e-8f) {
                        const float inv = 1.0f / std::sqrt(nl2);
                        nx *= inv; ny *= inv; nz *= inv;
                    } else {
                        nx = 0.0f; ny = 1.0f; nz = 0.0f;
                    }
                }
                dv.nrm[0] = nx; dv.nrm[1] = ny; dv.nrm[2] = nz; dv.v = sv.v;
            }
            if (!st.loggedFirstCar) {
                st.loggedFirstCar = true;
                LOG("RTX Scene: Captured first live skinned dynamic car mesh (proto=%u, verts=%zu, tris=%zu, bones=%u)",
                    protoId, proto.verts.size(), proto.indices.size() / 3u, bCount);
            }
        } else {
            // Rigid dynamic car part (custom car body/spoiler/wheel/rim without bones)
            const float* m = singleMat.data();
            st.dynVerts.resize(vStart + proto.verts.size());
            for (size_t i = 0; i < proto.verts.size(); ++i) {
                const auto& sv = proto.verts[i];
                VRRtxWorldVert& dv = st.dynVerts[vStart + i];
                dv.pos[0] = m[0] * sv.pos[0] + m[1] * sv.pos[1] + m[2] * sv.pos[2] + m[3];
                dv.pos[1] = m[4] * sv.pos[0] + m[5] * sv.pos[1] + m[6] * sv.pos[2] + m[7];
                dv.pos[2] = m[8] * sv.pos[0] + m[9] * sv.pos[1] + m[10] * sv.pos[2] + m[11];
                dv.u = sv.u;
                float nx = m[0] * sv.nrm[0] + m[1] * sv.nrm[1] + m[2] * sv.nrm[2];
                float ny = m[4] * sv.nrm[0] + m[5] * sv.nrm[1] + m[6] * sv.nrm[2];
                float nz = m[8] * sv.nrm[0] + m[9] * sv.nrm[1] + m[10] * sv.nrm[2];
                if (!isUnitScale) {
                    const float nl2 = nx * nx + ny * ny + nz * nz;
                    if (nl2 > 1e-8f) {
                        const float inv = 1.0f / std::sqrt(nl2);
                        nx *= inv; ny *= inv; nz *= inv;
                    } else {
                        nx = 0.0f; ny = 1.0f; nz = 0.0f;
                    }
                }
                dv.nrm[0] = nx; dv.nrm[1] = ny; dv.nrm[2] = nz; dv.v = sv.v;
            }
        }
        const size_t iStart = st.dynIndices.size();
        st.dynIndices.resize(iStart + proto.indices.size());
        for (size_t i = 0; i < proto.indices.size(); ++i) {
            st.dynIndices[iStart + i] = vStart + proto.indices[i];
        }
        ++st.dynDrawsThisFrame;
        return;
    }

    // Layer 4: Static opaque instanced or world-matrix direct mesh registration
    // (never add additive transparent meshes, camera-relative fallbacks, or non-instanced ZOnly/offscreen draws!)
    if (!st.curBlendEnabled && !isAdditiveLight) {
        if (usedInstArray) {
            for (const auto& am : instMats) {
                RegisterStaticInstance(st, protoId, am.data(), true);
            }
        } else if (!usedCamFallback && isMainGbufPass && !vs.isZOnly) {
            RegisterStaticInstance(st, protoId, singleMat.data(), false);
        }
    }
}

void BeginEye0Frame(bool carValid, const float carPos[3]) {
    if (!VRRtx::IsActive()) return;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    ++st.eye0FrameIndex;
    st.hasSceneCam = false;
    st.curCarValid = (carValid && carPos != nullptr && IsFinite3(carPos));
    if (st.curCarValid) {
        st.curCarPos[0] = carPos[0];
        st.curCarPos[1] = carPos[1];
        st.curCarPos[2] = carPos[2];
    }
    if ((st.eye0FrameIndex % 600u) == 0u) {
        st.bufMetaCache.clear();
    }
    const bool capFull = (st.protos.size() >= (kMaxStaticProtos - 16u) && st.staticInstances.size() >= kMaxStaticInstances);
    const bool throttle = (st.eye0FrameIndex > 90u && (st.eye0FrameIndex - st.lastStaticGrowthFrame) > 30u);
    g_fastStaticCapFull.store(capFull, std::memory_order_relaxed);
    g_fastStaticThrottle.store(throttle, std::memory_order_relaxed);
    g_fastStaticScanThisFrame.store(!throttle || ((st.eye0FrameIndex & 7u) == 0u), std::memory_order_relaxed);
    st.dynVerts.clear();
    st.dynIndices.clear();
    st.dynDrawDedup.clear();
    st.dynDrawsThisFrame = 0;
    st.newProtosThisFrame = 0;
}

void TickFrame(ID3D11Device* dev, ID3D11DeviceContext* ctx, uintptr_t rootMapPtr) {
    if (!dev || !ctx || !VRRtx::IsActive()) return;

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);

    // 1. Clear per-map cache immediately when RootMap pointer changes
    if (rootMapPtr != st.lastRootMapPtr) {
        const bool hadCache = (st.lastRootMapPtr != 0 && !st.protos.empty());
        st.lastRootMapPtr = rootMapPtr;
        if (hadCache || (rootMapPtr == 0 && !st.protos.empty())) {
            st.clearWorldCache(true);
            g_resetEpochAtomic.store(st.resetEpoch, std::memory_order_release);
            LOG("RTX Scene: Map changed (rootMap=0x%llX) -> cleared static 3D world cache (epoch=%llu)",
                static_cast<unsigned long long>(rootMapPtr),
                static_cast<unsigned long long>(st.resetEpoch));
        }
    }

    // 2. Poll pending static t119 instance buffer readbacks (DO_NOT_WAIT -> zero stall)
    for (size_t i = 0; i < st.pendingInstReadbacks.size(); ) {
        auto& pi = st.pendingInstReadbacks[i];
        D3D11_MAPPED_SUBRESOURCE ms{};
        HRESULT hr = ctx->Map(pi.stBuf, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            if (++pi.ageFrames > 30u) {
                st.pendingInstSet.erase(pi.res);
                SafeRelease(pi.stBuf);
                st.pendingInstReadbacks.erase(st.pendingInstReadbacks.begin() + i);
            } else {
                ++i;
            }
            continue;
        }
        if (SUCCEEDED(hr) && ms.pData) {
            ShadowBuf& sb = st.shadowBufs[pi.res];
            sb.byteWidth = pi.byteWidth;
            sb.isInstBuf = true;
            sb.data.resize(pi.byteWidth);
            std::memcpy(sb.data.data(), ms.pData, pi.byteWidth);
            sb.filled = true;
            ctx->Unmap(pi.stBuf, 0u);
        }
        st.pendingInstSet.erase(pi.res);
        SafeRelease(pi.stBuf);
        st.pendingInstReadbacks.erase(st.pendingInstReadbacks.begin() + i);
    }

    // 3. Poll pending prototype VB/IB staging readbacks (DO_NOT_WAIT -> zero stall)
    for (size_t i = 0; i < st.pendingProtos.size(); ) {
        auto& prb = st.pendingProtos[i];
        D3D11_MAPPED_SUBRESOURCE mIb{}, mVbPos{}, mVbNrm{}, mVbUv{}, mVbBone{};
        bool mappedIb = false, mappedPos = false, mappedNrm = false, mappedUv = false, mappedBone = false;

        HRESULT hr = ctx->Map(prb.stIb, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mIb);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            if (++prb.ageFrames > 30u) {
                if (prb.protoId < st.protos.size()) st.protos[prb.protoId].failed = true;
                SafeRelease(prb.stIb); SafeRelease(prb.stVbPos); SafeRelease(prb.stVbNrm); SafeRelease(prb.stVbUv); SafeRelease(prb.stVbBone);
                st.pendingProtos.erase(st.pendingProtos.begin() + i);
            } else { ++i; }
            continue;
        }
        mappedIb = SUCCEEDED(hr) && mIb.pData;

        if (mappedIb) {
            hr = ctx->Map(prb.stVbPos, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mVbPos);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                ctx->Unmap(prb.stIb, 0u);
                ++prb.ageFrames;
                ++i;
                continue;
            }
            mappedPos = SUCCEEDED(hr) && mVbPos.pData;
        }

        if (mappedPos && prb.stVbNrm) {
            hr = ctx->Map(prb.stVbNrm, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mVbNrm);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                ctx->Unmap(prb.stVbPos, 0u);
                ctx->Unmap(prb.stIb, 0u);
                ++prb.ageFrames;
                ++i;
                continue;
            }
            mappedNrm = SUCCEEDED(hr) && mVbNrm.pData;
        }

        if (mappedPos && prb.stVbUv) {
            hr = ctx->Map(prb.stVbUv, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mVbUv);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                if (mappedNrm) ctx->Unmap(prb.stVbNrm, 0u);
                ctx->Unmap(prb.stVbPos, 0u);
                ctx->Unmap(prb.stIb, 0u);
                ++prb.ageFrames;
                ++i;
                continue;
            }
            mappedUv = SUCCEEDED(hr) && mVbUv.pData;
        }

        if (mappedPos && prb.stVbBone) {
            hr = ctx->Map(prb.stVbBone, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mVbBone);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                if (mappedUv) ctx->Unmap(prb.stVbUv, 0u);
                if (mappedNrm) ctx->Unmap(prb.stVbNrm, 0u);
                ctx->Unmap(prb.stVbPos, 0u);
                ctx->Unmap(prb.stIb, 0u);
                ++prb.ageFrames;
                ++i;
                continue;
            }
            mappedBone = SUCCEEDED(hr) && mVbBone.pData;
        }

        if (mappedIb && mappedPos) {
            const uint8_t* nrmPtr = mappedNrm ? static_cast<const uint8_t*>(mVbNrm.pData)
                                              : (prb.il.hasNrm && prb.il.nrmSlot == prb.il.posSlot
                                                     ? static_cast<const uint8_t*>(mVbPos.pData)
                                                     : nullptr);
            const uint8_t* uvPtr = mappedUv ? static_cast<const uint8_t*>(mVbUv.pData)
                                            : (prb.il.hasUv && prb.il.uvSlot == prb.il.posSlot
                                                   ? static_cast<const uint8_t*>(mVbPos.pData)
                                                   : (prb.il.hasUv && prb.il.uvSlot == prb.il.nrmSlot && mappedNrm
                                                          ? static_cast<const uint8_t*>(mVbNrm.pData)
                                                          : nullptr));
            const uint8_t* bonePtr = mappedBone ? static_cast<const uint8_t*>(mVbBone.pData)
                                                : (prb.il.hasBone && prb.il.boneSlot == prb.il.posSlot
                                                       ? static_cast<const uint8_t*>(mVbPos.pData)
                                                       : nullptr);
            PendingProtoReadback eff = prb;
            if (!prb.stVbNrm && prb.il.hasNrm && prb.il.nrmSlot == prb.il.posSlot) {
                eff.vbNrmBytes = prb.vbPosBytes;
                eff.vbNrmStride = prb.vbPosStride;
            }
            if (!prb.stVbUv && prb.il.hasUv) {
                if (prb.il.uvSlot == prb.il.posSlot) {
                    eff.vbUvBytes = prb.vbPosBytes;
                    eff.vbUvStride = prb.vbPosStride;
                } else if (prb.il.uvSlot == prb.il.nrmSlot && mappedNrm) {
                    eff.vbUvBytes = prb.vbNrmBytes;
                    eff.vbUvStride = prb.vbNrmStride;
                }
            }
            if (!prb.stVbBone && prb.il.hasBone && prb.il.boneSlot == prb.il.posSlot) {
                eff.vbBoneBytes = prb.vbPosBytes;
                eff.vbBoneStride = prb.vbPosStride;
            }
            FinalizeProtoFromReadback(st, eff,
                                      static_cast<const uint8_t*>(mIb.pData),
                                      static_cast<const uint8_t*>(mVbPos.pData),
                                      nrmPtr, uvPtr, bonePtr);
        } else if (prb.protoId < st.protos.size()) {
            st.protos[prb.protoId].failed = true;
        }

        if (mappedBone) ctx->Unmap(prb.stVbBone, 0u);
        if (mappedUv)   ctx->Unmap(prb.stVbUv, 0u);
        if (mappedNrm)  ctx->Unmap(prb.stVbNrm, 0u);
        if (mappedPos)  ctx->Unmap(prb.stVbPos, 0u);
        if (mappedIb)   ctx->Unmap(prb.stIb, 0u);
        SafeRelease(prb.stIb);
        SafeRelease(prb.stVbPos);
        SafeRelease(prb.stVbNrm);
        SafeRelease(prb.stVbUv);
        SafeRelease(prb.stVbBone);
        st.pendingProtos.erase(st.pendingProtos.begin() + i);
    }

    // 4. Execute queued 1x1 albedo probes & collect finished probes from previous frame
    RunQueuedAlbedoProbes(st, dev, ctx);

    // 5. Diagnostic milestone log
    uint32_t readyCnt = 0;
    for (const auto& p : st.protos) {
        if (p.ready && !p.isDynamic) ++readyCnt;
    }
    if (!st.logged10Protos && readyCnt >= 10u) {
        st.logged10Protos = true;
        LOG("RTX Scene: Captured %u static protos, %zu instances, %lluK tris, %u dyn car draws",
            readyCnt, st.staticInstances.size(),
            static_cast<unsigned long long>(st.staticTriSum / 1000ull), st.dynDrawsThisFrame);
    } else if (!st.logged50Protos && readyCnt >= 50u) {
        st.logged50Protos = true;
        LOG("RTX Scene: Captured %u static protos, %zu instances, %lluK tris, %u dyn car draws",
            readyCnt, st.staticInstances.size(),
            static_cast<unsigned long long>(st.staticTriSum / 1000ull), st.dynDrawsThisFrame);
    }
}

uint64_t GetResetEpoch() {
    return g_resetEpochAtomic.load(std::memory_order_acquire);
}

VRRtxSceneStats GetStats() {
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    VRRtxSceneStats out{};
    out.protoCount = static_cast<uint32_t>(st.protos.size());
    for (const auto& p : st.protos) {
        if (p.ready && !p.isDynamic) {
            ++out.readyProtoCount;
            if (p.isCutout) ++out.cutoutProtoCount;
        }
    }
    out.staticInstanceCount = static_cast<uint32_t>(st.staticInstances.size());
    out.staticTriCountK = static_cast<uint32_t>(st.staticTriSum / 1000ull);
    out.dynDrawCount = st.dynDrawsThisFrame;
    out.dynTriCountK = static_cast<uint32_t>((st.dynIndices.size() / 3u) / 1000u);
    uint32_t activeEm = 0;
    for (const auto& em : st.staticEmitters) {
        if (em.active) ++activeEm;
    }
    out.staticEmitterCount = activeEm;
    out.atlasTileCount = st.nextAtlasTile;
    out.resetEpoch = st.resetEpoch;
    return out;
}

bool CreateDiffuseAtlasSharedHandle(HANDLE& outHandle, uint64_t& outDevEpoch) {
    outHandle = nullptr;
    outDevEpoch = 0;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    if (!st.atlasTex) return false;
    IDXGIResource1* dxgiRes = nullptr;
    if (FAILED(st.atlasTex->QueryInterface(IID_PPV_ARGS(&dxgiRes))) || !dxgiRes) return false;
    HANDLE h = nullptr;
    const HRESULT hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h);
    dxgiRes->Release();
    if (FAILED(hr) || !h) return false;
    outHandle = h;
    outDevEpoch = st.atlasDevEpoch;
    return true;
}

uint64_t GetDiffuseAtlasDevEpoch() {
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    return st.atlasTex ? st.atlasDevEpoch : 0;
}

bool ConsumeAlbedoDirty() {
    return g_albedoDirtyAtomic.exchange(false, std::memory_order_acq_rel);
}

bool CopyNewPrototypesForDxr(const uint8_t* alreadyUploaded, uint32_t maxProtos,
                             uint32_t maxNewCount, uint32_t maxNewBytes,
                             std::vector<VRRtxProtoUploadItem>& outItems) {
    outItems.clear();
    if (!alreadyUploaded || maxProtos == 0 || maxNewCount == 0) return false;

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    uint32_t bytesUsed = 0;
    const uint32_t n = (std::min)(maxProtos, static_cast<uint32_t>(st.protos.size()));
    for (uint32_t i = 0; i < n && outItems.size() < maxNewCount; ++i) {
        if (alreadyUploaded[i]) continue;
        const MeshProto& pr = st.protos[i];
        if (!pr.ready || pr.failed || pr.isDynamic || pr.verts.empty() || pr.indices.size() < 3u) continue;
        const uint32_t need = static_cast<uint32_t>(pr.verts.size() * sizeof(VRRtxWorldVert) +
                                                    pr.indices.size() * sizeof(uint32_t));
        if (bytesUsed + need > maxNewBytes && !outItems.empty()) break;
        if (need > maxNewBytes) continue;

        VRRtxProtoUploadItem item{};
        item.protoId = pr.id;
        item.flags = 1u | (pr.hasRealAlbedo ? 4u : 0u) | (pr.isCutout ? 8u : 0u) |
                     ((pr.hasAtlasTile && pr.hasValidUv) ? 16u : 0u);
        item.atlasTile = pr.atlasTile;
        std::memcpy(item.baseAlbedo, pr.baseAlbedo, sizeof(item.baseAlbedo));
        item.verts = pr.verts;
        item.indices = pr.indices;
        outItems.push_back(std::move(item));
        bytesUsed += need;
    }
    return !outItems.empty();
}

void CopyAllProtoAlbedos(VRRtxWorldGeoDesc* outDescs, uint32_t maxProtos) {
    if (!outDescs || maxProtos == 0) return;
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    const uint32_t n = (std::min)(maxProtos, static_cast<uint32_t>(st.protos.size()));
    for (uint32_t i = 0; i < n; ++i) {
        const MeshProto& pr = st.protos[i];
        std::memcpy(outDescs[i].baseAlbedo, pr.baseAlbedo, sizeof(pr.baseAlbedo));
        if (pr.ready && !pr.isDynamic) {
            outDescs[i].flags |= 1u;
            if (pr.hasRealAlbedo) outDescs[i].flags |= 4u;
            if (pr.isCutout) outDescs[i].flags |= 8u;
            else outDescs[i].flags &= ~8u;
            if (pr.hasAtlasTile && pr.hasValidUv) {
                outDescs[i].flags |= 16u;
                outDescs[i].atlasTile = pr.atlasTile;
            } else {
                outDescs[i].flags &= ~16u;
                outDescs[i].atlasTile = 0u;
            }
        }
    }
}

void CollectClosestStaticInstances(const float camPos[3], float maxDist, uint32_t maxCount,
                                   const uint8_t* readyMask, uint32_t maskLen,
                                   std::vector<VRRtxStaticInstance>& outInsts) {
    outInsts.clear();
    if (!camPos || maxCount == 0 || !readyMask || maskLen == 0) return;

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    struct Cand {
        float    surfDist;
        float    radius;
        float    dist2;
        uint32_t idx;
    };
    std::vector<Cand> cands;
    cands.reserve(st.staticInstances.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(st.staticInstances.size()); ++i) {
        const auto& inst = st.staticInstances[i];
        if (inst.protoId >= maskLen || !readyMask[inst.protoId]) continue;
        if (inst.protoId >= st.protos.size() || st.protos[inst.protoId].isDynamic) continue;
        const float dx = inst.center[0] - camPos[0];
        const float dy = inst.center[1] - camPos[1];
        const float dz = inst.center[2] - camPos[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float reach = maxDist + inst.radius;
        if (d2 > reach * reach) continue;
        const float d = std::sqrt(d2);
        const float surfDist = (std::max)(0.0f, d - inst.radius);
        cands.push_back({ surfDist, inst.radius, d2, i });
    }
    if (cands.size() > maxCount) {
        std::nth_element(cands.begin(), cands.begin() + maxCount, cands.end(),
                         [](const Cand& a, const Cand& b) {
                             if (a.surfDist <= 1.0f && b.surfDist <= 1.0f) {
                                 if (a.radius != b.radius) return a.radius > b.radius;
                                 return a.dist2 < b.dist2;
                             }
                             return a.surfDist < b.surfDist;
                         });
        cands.resize(maxCount);
    }
    outInsts.reserve(cands.size());
    for (const auto& c : cands) {
        VRRtxStaticInstance inst = st.staticInstances[c.idx];
        if (inst.protoId < st.protos.size() && st.protos[inst.protoId].isCutout) {
            inst.flags |= 8u;
        } else {
            inst.flags &= ~8u;
        }
        outInsts.push_back(inst);
    }
}

uint32_t CollectClosestStaticEmitters(const float camPos[3], float maxRange,
                                      VRRtxWorldLight* outBuf, uint32_t maxCount) {
    if (!camPos || !outBuf || maxCount == 0) return 0;
    const float r2Max = maxRange * maxRange;

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    struct Cand {
        float    score;
        uint32_t idx;
    };
    std::vector<Cand> cands;
    cands.reserve(st.staticEmitters.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(st.staticEmitters.size()); ++i) {
        const StaticEmitter& em = st.staticEmitters[i];
        if (!em.active) continue;
        const float dx = em.pos[0] - camPos[0];
        const float dy = em.pos[1] - camPos[1];
        const float dz = em.pos[2] - camPos[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > r2Max) continue;
        const float pwr = em.peakLuma * em.radius;
        cands.push_back({ pwr / (d2 + 4.0f), i });
    }
    if (cands.size() > maxCount) {
        std::nth_element(cands.begin(), cands.begin() + maxCount, cands.end(),
                         [](const Cand& a, const Cand& b) { return a.score > b.score; });
        cands.resize(maxCount);
    }
    for (uint32_t i = 0; i < static_cast<uint32_t>(cands.size()); ++i) {
        const StaticEmitter& em = st.staticEmitters[cands[i].idx];
        VRRtxWorldLight& wl = outBuf[i];
        wl.posAndRadius[0] = em.pos[0];
        wl.posAndRadius[1] = em.pos[1];
        wl.posAndRadius[2] = em.pos[2];
        wl.posAndRadius[3] = em.radius;
        wl.colorAndRange[0] = em.color[0] * 3.8f;
        wl.colorAndRange[1] = em.color[1] * 3.8f;
        wl.colorAndRange[2] = em.color[2] * 3.8f;
        wl.colorAndRange[3] = std::clamp(em.radius * 9.0f + 10.0f, 12.0f, 38.0f);
        wl.dirAndCosCone[0] = 0.0f;
        wl.dirAndCosCone[1] = -1.0f;
        wl.dirAndCosCone[2] = 0.0f;
        wl.dirAndCosCone[3] = -2.0f; // omnidirectional point light
    }
    return static_cast<uint32_t>(cands.size());
}

void CopyDynamicFrameMesh(std::vector<VRRtxWorldVert>& outVerts, std::vector<uint32_t>& outIndices) {
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    outVerts = st.dynVerts;
    outIndices = st.dynIndices;
}

uint32_t BuildNearbySurfels(const float camPos[3], float maxRange,
                            VRRtxWorldSurfel* outBuf, uint32_t maxSurfels) {
    if (!camPos || !outBuf || maxSurfels == 0) return 0;
    const float r2Max = maxRange * maxRange;

    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    uint32_t written = 0;

    // 1. Live dynamic skinned car surfels first (highest priority so car reflects & blocks shadows)
    if (st.dynIndices.size() >= 3u) {
        const uint32_t triCnt = static_cast<uint32_t>(st.dynIndices.size() / 3u);
        const uint32_t step = (std::max)(1u, triCnt / 384u);
        for (uint32_t t = 0; t < triCnt && written < maxSurfels; t += step) {
            const auto& v0 = st.dynVerts[st.dynIndices[t * 3u + 0u]];
            const auto& v1 = st.dynVerts[st.dynIndices[t * 3u + 1u]];
            const auto& v2 = st.dynVerts[st.dynIndices[t * 3u + 2u]];
            VRRtxWorldSurfel& sf = outBuf[written++];
            sf.posAndRadius[0] = (v0.pos[0] + v1.pos[0] + v2.pos[0]) * (1.0f / 3.0f);
            sf.posAndRadius[1] = (v0.pos[1] + v1.pos[1] + v2.pos[1]) * (1.0f / 3.0f);
            sf.posAndRadius[2] = (v0.pos[2] + v1.pos[2] + v2.pos[2]) * (1.0f / 3.0f);
            sf.posAndRadius[3] = 0.55f;
            sf.nrmAndFlags[0] = v0.nrm[0];
            sf.nrmAndFlags[1] = v0.nrm[1];
            sf.nrmAndFlags[2] = v0.nrm[2];
            sf.nrmAndFlags[3] = 1.0f; // dynamic car
            sf.albedoAndEmissive[0] = 0.42f;
            sf.albedoAndEmissive[1] = 0.42f;
            sf.albedoAndEmissive[2] = 0.46f;
            sf.albedoAndEmissive[3] = 0.0f;
        }
    }

    // 2. Nearby static 3D world surfels (360 degrees around the car!)
    for (const auto& inst : st.staticInstances) {
        if (written >= maxSurfels) break;
        if (inst.protoId >= st.protos.size()) continue;
        const MeshProto& pr = st.protos[inst.protoId];
        if (!pr.ready || pr.isDynamic || pr.surfels.empty()) continue;

        const float dx = inst.center[0] - camPos[0];
        const float dy = inst.center[1] - camPos[1];
        const float dz = inst.center[2] - camPos[2];
        const float reach = maxRange + inst.radius;
        if (dx * dx + dy * dy + dz * dz > reach * reach) continue;

        const float* m = &inst.mat[0][0];
        for (const auto& ls : pr.surfels) {
            if (written >= maxSurfels) break;
            const float wx = m[0] * ls.pos[0] + m[1] * ls.pos[1] + m[2] * ls.pos[2] + m[3];
            const float wy = m[4] * ls.pos[0] + m[5] * ls.pos[1] + m[6] * ls.pos[2] + m[7];
            const float wz = m[8] * ls.pos[0] + m[9] * ls.pos[1] + m[10] * ls.pos[2] + m[11];
            const float sx = wx - camPos[0];
            const float sy = wy - camPos[1];
            const float sz = wz - camPos[2];
            if (sx * sx + sy * sy + sz * sz > r2Max) continue;

            float nx = m[0] * ls.nrm[0] + m[1] * ls.nrm[1] + m[2] * ls.nrm[2];
            float ny = m[4] * ls.nrm[0] + m[5] * ls.nrm[1] + m[6] * ls.nrm[2];
            float nz = m[8] * ls.nrm[0] + m[9] * ls.nrm[1] + m[10] * ls.nrm[2];
            const float nl2 = nx * nx + ny * ny + nz * nz;
            if (nl2 > 1e-8f) {
                const float inv = 1.0f / std::sqrt(nl2);
                nx *= inv; ny *= inv; nz *= inv;
            } else {
                nx = 0.0f; ny = 1.0f; nz = 0.0f;
            }

            VRRtxWorldSurfel& sf = outBuf[written++];
            sf.posAndRadius[0] = wx;
            sf.posAndRadius[1] = wy;
            sf.posAndRadius[2] = wz;
            sf.posAndRadius[3] = ls.radius;
            sf.nrmAndFlags[0] = nx;
            sf.nrmAndFlags[1] = ny;
            sf.nrmAndFlags[2] = nz;
            sf.nrmAndFlags[3] = 0.0f;
            if (pr.emissiveBoost > 0.12f) {
                sf.albedoAndEmissive[0] = pr.emissiveColor[0];
                sf.albedoAndEmissive[1] = pr.emissiveColor[1];
                sf.albedoAndEmissive[2] = pr.emissiveColor[2];
                sf.albedoAndEmissive[3] = pr.emissiveBoost * 1.5f;
            } else {
                sf.albedoAndEmissive[0] = pr.baseAlbedo[0];
                sf.albedoAndEmissive[1] = pr.baseAlbedo[1];
                sf.albedoAndEmissive[2] = pr.baseAlbedo[2];
                sf.albedoAndEmissive[3] = 0.0f;
            }
        }
    }
    return written;
}

void OnResizeBuffers() {
    SceneState& st = GetState();
    std::lock_guard<std::mutex> lk(st.mutex);
    for (auto& qa : st.queuedAlbedos) SafeRelease(qa.srv);
    st.queuedAlbedos.clear();
    for (auto& s : st.albedoRing) {
        s.pending = false;
        s.ageFrames = 0;
    }
    st.dynVerts.clear();
    st.dynIndices.clear();
    st.dynDrawsThisFrame = 0;
    st.bufMetaCache.clear();
}

void Shutdown(bool processTerminating) {
    if (!processTerminating) {
        t_fastVsValid = false;
        t_fastVsSkinned = false;
        t_fastVsZOnly = false;
        t_fastVsHasInst = false;
        t_fastIlValid = false;
        t_fastBlendEnabled = false;
        SceneState& st = GetState();
        std::lock_guard<std::mutex> lk(st.mutex);
        st.clearWorldCache(false);
        st.releaseProbeRes();
        st.lastRootMapPtr = 0;

        AcquireSRWLockExclusive(&g_metaLock);
        g_ilMap.clear();
        g_vsMap.clear();
        ReleaseSRWLockExclusive(&g_metaLock);
    }
}

} // namespace VRRtxScene
