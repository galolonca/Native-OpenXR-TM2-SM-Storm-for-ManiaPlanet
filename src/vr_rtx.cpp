#include "vr_rtx.h"
#include "vr_rtx_scene.h"
#include "log.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

// Embedded precompiled shader bytecodes (compiled at build time by fxc.exe / dxc.exe)
#include "shaders/VS_RtxFull.h"
#include "shaders/CS_RtxDownsampleLit.h"
#include "shaders/CS_VoxelScrollDecay.h"
#include "shaders/CS_VoxelInjectWorld3D.h"
#include "shaders/CS_VoxelInject.h"
#include "shaders/CS_VoxelMipDown.h"
#include "shaders/CS_VoxelConeTrace.h"
#include "shaders/CS_RtxDenoise.h"
#include "shaders/CS_RtxAtrous.h"
#include "shaders/CS_RtxPrepRefl.h"
#include "shaders/CS_VoxelTraceRefl.h"
#include "shaders/CS_RtxDenoiseRefl.h"
#include "shaders/CS_RtxAtrousRefl.h"
#include "shaders/PS_RtxComposite.h"
#include "shaders/CS_DxrExtractLights.h"
#include "shaders/CS_DxrBuildMesh.h"
#include "shaders/CS_DxrTrace.h"
#include "shaders/CS_DxrTraceRefl.h"

namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// =================================================================================
// Constants & CB Layouts (must match src/shaders/rtx_voxel.hlsl & rtx_dxr.hlsl)
// =================================================================================
constexpr UINT kGridX = 96;
constexpr UINT kGridY = 48;
constexpr UINT kGridZ = 96;

constexpr UINT kMaxMeshW          = 320;
constexpr UINT kMaxMeshH          = 180;
constexpr UINT kMaxVerts          = kMaxMeshW * kMaxMeshH;
constexpr UINT kMaxIndices        = (kMaxMeshW - 1) * (kMaxMeshH - 1) * 6;
constexpr UINT kMaxEmissiveLights = 32;
constexpr UINT kMaxWorldLights    = VRRtxScene::kMaxWorldLights;
constexpr UINT kMaxWorldSurfels   = 32768;
constexpr UINT kBlasSlots         = 4; // Slot 0 = live fallback G-Buffer, Slots 1..3 = legacy static history
constexpr UINT kMaxTlasInstances  = VRRtxScene::kMaxTlasInstances;
constexpr UINT kMaxStaticProtos   = VRRtxScene::kMaxStaticProtos;
constexpr UINT64 kWorldUploadCap  = 6ull * 1024ull * 1024ull;
constexpr UINT kFrameSlots        = 4;
constexpr UINT kCbSlice           = 512; // >= max CB size rounded up to 256B alignment
constexpr UINT kDescsPerSlot      = 36;

struct alignas(16) RtxVoxelCBData {
    float proj[4];
    float viewToW0[4];
    float viewToW1[4];
    float viewToW2[4];
    float prevW2C0[4];
    float prevW2C1[4];
    float prevW2C2[4];
    float prevProj[4];
    float sunWorld[4];
    float sunColor[4];
    float skyColor[4];
    float gridOriginSize[4];
    float prevGridOrigin[4];
    float screenParams[4];
    float fullScreen[4];
    float rtxParams[4];
    float rtxControl[4];
    float mipParams[4];
    float rtxExtra[4];
    float carInfo[4];
    float carUpAndNight[4];
    float headlight0[4];
    float headlight1[4];
    float headlight2[4];
    float worldFlags[4];    // x=surfelCount, y=activeLightCount, z=floodlightsScale, w=pad
    float rtxStyle[4];      // x=clearcoat, y=roadSheen, z=localSpec, w=foliageGlow
    float rtxStyle2[4];     // x=wetAsphalt, y=specOcclusion, z=atmoGlow, w=stylePreset
    float proj2AndRefl[4];  // x=P22, y=P32, z=fullDepthNormalBits, w=reflectQuality
    float reflScreen[4];    // x=reflW, y=reflH, z=1/reflW, w=1/reflH
};
static_assert(sizeof(RtxVoxelCBData) == 464, "RtxVoxelCBData size mismatch");

struct alignas(16) DxrCBData {
    float proj[4];
    float viewToW0[4];
    float viewToW1[4];
    float viewToW2[4];
    float sunWorld[4];
    float sunColor[4];
    float skyColor[4];
    float halfParams[4];
    float meshParams[4];
    float rtxParams[4];
    float rtxControl[4];
    float carInfo[4];
    float carUpAndNight[4];
    float headlight0[4];
    float headlight1[4];
    float headlight2[4];
    float worldFlags[4];
    float bhParams[4];
    float rtxStyle[4];      // x=clearcoat, y=roadSheen, z=localSpec, w=foliageGlow
    float rtxStyle2[4];     // x=wetAsphalt, y=specOcclusion, z=atmoGlow, w=stylePreset
    float reflParams[4];    // x=reflW, y=reflH, z=1/reflW, w=1/reflH
    float reflControl[4];   // x=reflectQuality (0=Low, 1=Medium, 2=High), yzw=pad
};
static_assert(sizeof(DxrCBData) == 352, "DxrCBData size mismatch");

struct Tex2D {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    bool create(ID3D11Device* dev, UINT width, UINT height, DXGI_FORMAT f) {
        if (tex && w == width && h == height && fmt == f) return true;
        release();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = (std::max)(1u, width);
        d.Height = (std::max)(1u, height);
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex)) ||
            FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv)) ||
            FAILED(dev->CreateUnorderedAccessView(tex, nullptr, &uav))) {
            release();
            return false;
        }
        w = d.Width;
        h = d.Height;
        fmt = f;
        return true;
    }

    void release() {
        SafeRelease(uav);
        SafeRelease(srv);
        SafeRelease(tex);
        w = h = 0;
        fmt = DXGI_FORMAT_UNKNOWN;
    }
};

struct Tex3D {
    ID3D11Texture3D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    UINT w = 0, h = 0, d = 0;

    bool create(ID3D11Device* dev, UINT width, UINT height, UINT depth) {
        if (tex && w == width && h == height && d == depth) return true;
        release();
        D3D11_TEXTURE3D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.Depth = depth;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture3D(&td, nullptr, &tex)) ||
            FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv)) ||
            FAILED(dev->CreateUnorderedAccessView(tex, nullptr, &uav))) {
            release();
            return false;
        }
        w = width;
        h = height;
        d = depth;
        return true;
    }

    void release() {
        SafeRelease(uav);
        SafeRelease(srv);
        SafeRelease(tex);
        w = h = d = 0;
    }
};

// Dynamic d3d12.dll function pointers (ZERO static import on d3d12.dll!)
using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_D3D12SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

// =================================================================================
// Thread-safe settings & status (NEVER locks GetVRConfigMutex()!)
// =================================================================================
std::mutex g_rtxSettingsMutex;
VRRtxSettings g_settings{};
std::atomic<int> g_activeModeAtomic{ 0 };
std::atomic<bool> g_forceSelfTestLog{ false };

std::mutex g_rtxStatusMutex;
VRRtxStatus g_status{};

VRRtxSettings ReadSettings() {
    std::lock_guard<std::mutex> lk(g_rtxSettingsMutex);
    return g_settings;
}

void UpdateStatusFields(int reqMode, int actMode, bool dxrSup, bool dxrInit, bool voxInit,
                        int blasCount, int triCountK, const char* gpuName, const char* text) {
    std::lock_guard<std::mutex> lk(g_rtxStatusMutex);
    g_status.requestedMode = reqMode;
    g_status.activeMode = actMode;
    if (dxrSup) {
        g_status.dxrProbed = true;
        g_status.dxrSupported = true;
    } else if (!g_status.dxrProbed) {
        g_status.dxrSupported = false;
    }
    g_status.dxrInitialized = dxrInit;
    g_status.voxelInitialized = voxInit;
    g_status.activeBlasCount = blasCount;
    g_status.activeTriCountK = triCountK;
    if (gpuName && gpuName[0] != '\0') snprintf(g_status.gpuName, sizeof(g_status.gpuName), "%s", gpuName);
    if (text) snprintf(g_status.statusText, sizeof(g_status.statusText), "%s", text);
}

// =================================================================================
// Engine State
// =================================================================================
struct RtxEngine {
    std::mutex mutex;
    ID3D11Device* d11Dev = nullptr;

    // Shared D3D11 shaders & states (for Voxel GI + Denoiser + Composite)
    bool baseReady = false;
    bool baseFailed = false;
    ID3D11VertexShader* vsFull = nullptr;
    ID3D11ComputeShader* csDownsampleLit = nullptr;
    ID3D11ComputeShader* csScroll = nullptr;
    ID3D11ComputeShader* csInjectWorld3D = nullptr;
    ID3D11ComputeShader* csInject = nullptr;
    ID3D11ComputeShader* csMipDown = nullptr;
    ID3D11ComputeShader* csConeTrace = nullptr;
    ID3D11ComputeShader* csDenoise = nullptr;
    ID3D11ComputeShader* csAtrous = nullptr;
    ID3D11ComputeShader* csPrepRefl = nullptr;
    ID3D11ComputeShader* csVoxelTraceRefl = nullptr;
    ID3D11ComputeShader* csDenoiseRefl = nullptr;
    ID3D11ComputeShader* csAtrousRefl = nullptr;
    ID3D11PixelShader* psComposite = nullptr;
    ID3D11Buffer* cbVoxel = nullptr;
    ID3D11SamplerState* sLinearWrap = nullptr;
    ID3D11SamplerState* sLinearClamp = nullptr;
    ID3D11SamplerState* sPointClamp = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11BlendState* bs = nullptr;

    // Voxel 3D clipmap resources + Real 3D World Surfel Buffer (Non-RT GPUs!)
    bool voxReady = false;
    Tex3D vox0[2];
    Tex3D vox1;
    Tex3D vox2;
    int voxIdx = 0;
    float prevGridOrigin[3] = {};
    bool voxHistValid = false;
    ID3D11Buffer* worldSurfelBuf = nullptr;
    ID3D11ShaderResourceView* worldSurfelSrv = nullptr;
    std::vector<VRRtxWorldSurfel> hostSurfels;
    ID3D11Buffer* worldLightBuf11 = nullptr;
    ID3D11ShaderResourceView* worldLightSrv11 = nullptr;
    VRRtxWorldLight hostLights[kMaxWorldLights] = {};
    UINT lastLightCount = 0;

    // Shared half-res intermediate + per-eye SVGF denoiser history + À-Trous ping-pong
    UINT curHalfW = 0, curHalfH = 0;
    Tex2D ndRtx;
    Tex2D litHalf;
    Tex2D matHalf;
    Tex2D giRaw;
    Tex2D reflRaw;
    Tex2D headVisHalf;
    Tex2D giHist[2][2];
    Tex2D reflHist[2][2];
    Tex2D visHist[2][2];
    Tex2D prevNdHalf[2];
    Tex2D giPing[2];
    Tex2D reflPing[2];
    Tex2D visPing[2];
    int histIdx[2] = {};
    bool histValid[2] = {};
    bool prevNdValid[2] = {};
    bool hasPrevCarPos = false;
    float prevCarPos[3] = {};
    float carMoveFactor = 0.0f;

    // Dedicated high-res reflection targets (Medium 1280p / High up to 1920p native)
    UINT curReflW = 0, curReflH = 0;
    Tex2D ndRefl;
    Tex2D matRefl;
    Tex2D colRefl;
    Tex2D reflHiRaw;
    Tex2D reflHiHist[2][2];
    Tex2D prevNdRefl[2];
    Tex2D reflHiPing[2];
    int reflHistIdx[2] = {};
    bool reflHistValid[2] = {};
    bool prevNdReflValid[2] = {};

    // One-time GPU self-test readback state
    int diagLastMode = 0;
    int diagFramesInMode = 0;
    bool diagLogged = false;

    // Mode 2: Hardware DXR Tier 1.1 via dynamic D3D12 interop
    HMODULE hD3D12 = nullptr;
    bool capProbed = false;
    ID3D11Device* capProbedDev = nullptr;
    bool dxrAttempted = false;
    bool dxrSupported = false;
    bool dxrReady = false;
    bool dxrFailed = false;
    char gpuName[64] = {};

    ID3D11Device5* d11Dev5 = nullptr;
    ID3D11DeviceContext4* d11Ctx4 = nullptr;
    ID3D11Fence* d11Fence = nullptr;

    ID3D12Device5* d12Dev = nullptr;
    ID3D12CommandQueue* d12Queue = nullptr;
    ID3D12CommandAllocator* cmdAlloc[kFrameSlots] = {};
    ID3D12GraphicsCommandList4* cmdList = nullptr;
    ID3D12Fence* d12Fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceVal = 0;
    UINT64 slotFence[kFrameSlots] = {};
    UINT frameSlot = 0;

    ID3D12RootSignature* rsExtract = nullptr;
    ID3D12RootSignature* rsBuild = nullptr;
    ID3D12RootSignature* rsTrace = nullptr;
    ID3D12RootSignature* rsTraceRefl = nullptr;
    ID3D12PipelineState* psoExtract = nullptr;
    ID3D12PipelineState* psoBuild = nullptr;
    ID3D12PipelineState* psoTrace = nullptr;
    ID3D12PipelineState* psoTraceRefl = nullptr;
    ID3D12DescriptorHeap* srvUavHeap = nullptr;
    UINT heapInc = 0;

    ID3D12Resource* cbUpload = nullptr;
    UINT8* cbMapped = nullptr;
    ID3D12Resource* instUpload[kFrameSlots] = {};
    UINT8* instMapped[kFrameSlots] = {};

    // Slot 0 = always-live dynamic scene, Slots 1..3 = static-world history ring + 32 emissive lights
    ID3D12Resource* allPos = nullptr;
    ID3D12Resource* allAttr = nullptr;
    ID3D12Resource* allIndices = nullptr;
    ID3D12Resource* lightListBuf = nullptr;
    ID3D12Resource* blasBuf[kBlasSlots] = {};
    ID3D12Resource* tlasBuf = nullptr;
    ID3D12Resource* scratchBuf = nullptr;
    UINT64 blasSize = 0;
    UINT64 tlasSize = 0;
    UINT64 scratchSize = 0;
    UINT validBlasMask = 0;
    UINT histCursor = 0; // cycles 0..(kBlasSlots-2) -> slot = 1 + histCursor
    double slotBirthTime[kBlasSlots] = {};
    UINT meshW = 0, meshH = 0;
    bool hasSnapCam = false;
    bool hasSeenEye1 = false;
    UINT64 runSeq = 0;
    UINT64 lastEye1Seq = 0;
    uint32_t eye0FrameSync = 0;
    bool hasEye0FrameSync = false;
    UINT loggedCfgKey = 0;
    float lastSnapPos[3] = {};
    float lastSnapFwd[3] = {};

    // Real 3D World persistent static prototype pool + live skinned dynamic car BLAS
    ID3D12Resource* worldVertsBuf = nullptr;
    ID3D12Resource* worldIndicesBuf = nullptr;
    ID3D12Resource* worldGeoDescBuf = nullptr;
    ID3D12Resource* worldUploadBuf[kFrameSlots] = {};
    UINT8* worldUploadMapped[kFrameSlots] = {};
    ID3D12Resource* worldGeoUpload[kFrameSlots] = {};
    UINT8* worldGeoUploadMapped[kFrameSlots] = {};
    ID3D12Resource* worldLightBuf = nullptr;
    ID3D12Resource* worldLightUpload[kFrameSlots] = {};
    UINT8* worldLightMapped[kFrameSlots] = {};
    ID3D12Resource* dynVertsBuf = nullptr;
    ID3D12Resource* dynIndicesBuf = nullptr;
    ID3D12Resource* dynVertsUpload[kFrameSlots] = {};
    UINT8* dynVertsMapped[kFrameSlots] = {};
    ID3D12Resource* dynIndicesUpload[kFrameSlots] = {};
    UINT8* dynIndicesMapped[kFrameSlots] = {};
    ID3D12Resource* dynBlasBuf = nullptr;
    UINT64 dynBlasSize = 0;
    ID3D12Resource* protoBlas[kMaxStaticProtos] = {};
    uint8_t protoUploaded[kMaxStaticProtos] = {};
    VRRtxWorldGeoDesc protoGeoHost[kMaxStaticProtos] = {};
    uint32_t worldVtxCursor = 0;
    uint32_t worldIdxCursor = 0;
    uint64_t lastResetEpoch = 0;
    std::vector<VRRtxProtoUploadItem> tmpProtoUploads;
    std::vector<VRRtxStaticInstance> tmpClosestInsts;
    std::vector<VRRtxWorldVert> tmpDynVerts;
    std::vector<uint32_t> tmpDynIndices;
    bool dynHasGeometry = false;
    UINT dynTriCount = 0;

    // Shared NT-Handle textures (D3D11 <-> D3D12)
    UINT sharedW = 0, sharedH = 0;
    DXGI_FORMAT sharedColFmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* s11Nd = nullptr;
    ID3D11Texture2D* s11Col = nullptr;
    ID3D11Texture2D* s11Mat = nullptr;
    ID3D11Texture2D* s11GiOut = nullptr;
    ID3D11Texture2D* s11ReflOut = nullptr;
    ID3D11Texture2D* s11HeadVis = nullptr;
    ID3D11Texture2D* s11Sky360 = nullptr;
    ID3D11ShaderResourceView* s11GiSrv = nullptr;
    ID3D11ShaderResourceView* s11ReflSrv = nullptr;
    ID3D11ShaderResourceView* s11HeadVisSrv = nullptr;
    ID3D12Resource* s12Nd = nullptr;
    ID3D12Resource* s12Col = nullptr;
    ID3D12Resource* s12Mat = nullptr;
    ID3D12Resource* s12GiOut = nullptr;
    ID3D12Resource* s12ReflOut = nullptr;
    ID3D12Resource* s12HeadVis = nullptr;
    ID3D12Resource* s12Sky360 = nullptr;
    bool hasSkyEnv360 = false;

    // Shared NT-Handle high-res reflection textures (D3D11 <-> D3D12)
    UINT sharedReflW = 0, sharedReflH = 0;
    ID3D11Texture2D* s11NdRefl = nullptr;
    ID3D11Texture2D* s11ColRefl = nullptr;
    ID3D11Texture2D* s11MatRefl = nullptr;
    ID3D11Texture2D* s11ReflHiOut = nullptr;
    ID3D11ShaderResourceView* s11ReflHiSrv = nullptr;
    ID3D12Resource* s12NdRefl = nullptr;
    ID3D12Resource* s12ColRefl = nullptr;
    ID3D12Resource* s12MatRefl = nullptr;
    ID3D12Resource* s12ReflHiOut = nullptr;

    void waitDxrIdle() {
        if (!d12Queue || !d12Fence || !fenceEvent) return;
        const UINT64 val = ++fenceVal;
        if (SUCCEEDED(d12Queue->Signal(d12Fence, val))) {
            if (d12Fence->GetCompletedValue() < val) {
                if (SUCCEEDED(d12Fence->SetEventOnCompletion(val, fenceEvent))) {
                    WaitForSingleObject(fenceEvent, 2000);
                }
            }
        }
    }

    void releaseSharedReflTargets() {
        waitDxrIdle();
        SafeRelease(s12ReflHiOut);
        SafeRelease(s12MatRefl);
        SafeRelease(s12ColRefl);
        SafeRelease(s12NdRefl);
        SafeRelease(s11ReflHiSrv);
        SafeRelease(s11ReflHiOut);
        SafeRelease(s11MatRefl);
        SafeRelease(s11ColRefl);
        SafeRelease(s11NdRefl);
        sharedReflW = sharedReflH = 0;
    }

    void releaseReflTargets() {
        releaseSharedReflTargets();
        ndRefl.release();
        matRefl.release();
        colRefl.release();
        reflHiRaw.release();
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 2; ++k) {
                reflHiHist[e][k].release();
            }
            prevNdRefl[e].release();
            reflHiPing[e].release();
            reflHistIdx[e] = 0;
            reflHistValid[e] = false;
            prevNdReflValid[e] = false;
        }
        curReflW = curReflH = 0;
    }

    void releaseSharedTargets() {
        releaseSharedReflTargets();
        waitDxrIdle();
        SafeRelease(s12Sky360);
        SafeRelease(s12HeadVis);
        SafeRelease(s12ReflOut);
        SafeRelease(s12GiOut);
        SafeRelease(s12Mat);
        SafeRelease(s12Col);
        SafeRelease(s12Nd);
        SafeRelease(s11HeadVisSrv);
        SafeRelease(s11ReflSrv);
        SafeRelease(s11GiSrv);
        SafeRelease(s11Sky360);
        SafeRelease(s11HeadVis);
        SafeRelease(s11ReflOut);
        SafeRelease(s11GiOut);
        SafeRelease(s11Mat);
        SafeRelease(s11Col);
        SafeRelease(s11Nd);
        sharedW = sharedH = 0;
        sharedColFmt = DXGI_FORMAT_UNKNOWN;
        hasSkyEnv360 = false;
    }

    void releaseTargets() {
        releaseReflTargets();
        releaseSharedTargets();
        ndRtx.release();
        litHalf.release();
        matHalf.release();
        giRaw.release();
        reflRaw.release();
        headVisHalf.release();
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 2; ++k) {
                giHist[e][k].release();
                reflHist[e][k].release();
                visHist[e][k].release();
            }
            prevNdHalf[e].release();
            giPing[e].release();
            reflPing[e].release();
            visPing[e].release();
            histValid[e] = false;
            prevNdValid[e] = false;
        }
        curHalfW = curHalfH = 0;
        hasPrevCarPos = false;
        carMoveFactor = 0.0f;
        voxHistValid = false;
        validBlasMask = 0;
        histCursor = 0;
        std::memset(slotBirthTime, 0, sizeof(slotBirthTime));
        hasSnapCam = false;
        loggedCfgKey = 0;
    }

    void resetDxrWorldProtos() {
        waitDxrIdle();
        for (UINT i = 0; i < kMaxStaticProtos; ++i) {
            SafeRelease(protoBlas[i]);
            protoUploaded[i] = 0;
            std::memset(&protoGeoHost[i], 0, sizeof(VRRtxWorldGeoDesc));
        }
        worldVtxCursor = 0;
        worldIdxCursor = 0;
        dynHasGeometry = false;
        dynTriCount = 0;
    }

    void releaseVoxel() {
        SafeRelease(worldLightSrv11);
        SafeRelease(worldLightBuf11);
        SafeRelease(worldSurfelSrv);
        SafeRelease(worldSurfelBuf);
        hostSurfels.clear();
        lastLightCount = 0;
        vox0[0].release();
        vox0[1].release();
        vox1.release();
        vox2.release();
        voxReady = false;
        voxHistValid = false;
    }

    void releaseDxr(bool unloadDll) {
        waitDxrIdle();
        resetDxrWorldProtos();
        releaseSharedTargets();
        SafeRelease(dynBlasBuf);
        for (UINT i = 0; i < kFrameSlots; ++i) {
            if (dynIndicesUpload[i] && dynIndicesMapped[i]) dynIndicesUpload[i]->Unmap(0, nullptr);
            dynIndicesMapped[i] = nullptr;
            SafeRelease(dynIndicesUpload[i]);
            if (dynVertsUpload[i] && dynVertsMapped[i]) dynVertsUpload[i]->Unmap(0, nullptr);
            dynVertsMapped[i] = nullptr;
            SafeRelease(dynVertsUpload[i]);
            if (worldGeoUpload[i] && worldGeoUploadMapped[i]) worldGeoUpload[i]->Unmap(0, nullptr);
            worldGeoUploadMapped[i] = nullptr;
            SafeRelease(worldGeoUpload[i]);
            if (worldLightUpload[i] && worldLightMapped[i]) worldLightUpload[i]->Unmap(0, nullptr);
            worldLightMapped[i] = nullptr;
            SafeRelease(worldLightUpload[i]);
            if (worldUploadBuf[i] && worldUploadMapped[i]) worldUploadBuf[i]->Unmap(0, nullptr);
            worldUploadMapped[i] = nullptr;
            SafeRelease(worldUploadBuf[i]);
        }
        SafeRelease(dynIndicesBuf);
        SafeRelease(dynVertsBuf);
        SafeRelease(worldLightBuf);
        SafeRelease(worldGeoDescBuf);
        SafeRelease(worldIndicesBuf);
        SafeRelease(worldVertsBuf);
        dynBlasSize = 0;
        lastResetEpoch = 0;
        SafeRelease(scratchBuf);
        SafeRelease(tlasBuf);
        for (auto& b : blasBuf) SafeRelease(b);
        SafeRelease(lightListBuf);
        SafeRelease(allIndices);
        SafeRelease(allAttr);
        SafeRelease(allPos);
        for (UINT i = 0; i < kFrameSlots; ++i) {
            if (instUpload[i] && instMapped[i]) instUpload[i]->Unmap(0, nullptr);
            instMapped[i] = nullptr;
            SafeRelease(instUpload[i]);
        }
        if (cbUpload && cbMapped) cbUpload->Unmap(0, nullptr);
        cbMapped = nullptr;
        SafeRelease(cbUpload);
        SafeRelease(srvUavHeap);
        SafeRelease(psoTraceRefl);
        SafeRelease(psoTrace);
        SafeRelease(psoBuild);
        SafeRelease(psoExtract);
        SafeRelease(rsTraceRefl);
        SafeRelease(rsTrace);
        SafeRelease(rsBuild);
        SafeRelease(rsExtract);
        SafeRelease(cmdList);
        for (auto& a : cmdAlloc) SafeRelease(a);
        SafeRelease(d12Fence);
        SafeRelease(d12Queue);
        SafeRelease(d12Dev);
        SafeRelease(d11Fence);
        SafeRelease(d11Ctx4);
        SafeRelease(d11Dev5);
        if (fenceEvent) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
        if (unloadDll && hD3D12) {
            FreeLibrary(hD3D12);
            hD3D12 = nullptr;
        }
        dxrReady = false;
        dxrAttempted = false;
        dxrFailed = false;
        validBlasMask = 0;
        histCursor = 0;
        std::memset(slotBirthTime, 0, sizeof(slotBirthTime));
        hasSnapCam = false;
        meshW = meshH = 0;
        for (auto& s : slotFence) s = 0;
        fenceVal = 0;
        frameSlot = 0;
    }

    void releaseAll(bool processTerminating) {
        if (!processTerminating) {
            releaseTargets();
            releaseVoxel();
            releaseDxr(true);
            SafeRelease(bs);
            SafeRelease(dss);
            SafeRelease(rs);
            SafeRelease(sPointClamp);
            SafeRelease(sLinearClamp);
            SafeRelease(sLinearWrap);
            SafeRelease(cbVoxel);
            SafeRelease(psComposite);
            SafeRelease(csAtrousRefl);
            SafeRelease(csDenoiseRefl);
            SafeRelease(csVoxelTraceRefl);
            SafeRelease(csPrepRefl);
            SafeRelease(csAtrous);
            SafeRelease(csDenoise);
            SafeRelease(csConeTrace);
            SafeRelease(csMipDown);
            SafeRelease(csInject);
            SafeRelease(csInjectWorld3D);
            SafeRelease(csScroll);
            SafeRelease(csDownsampleLit);
            SafeRelease(vsFull);
            SafeRelease(d11Dev);
            hasSeenEye1 = false;
            runSeq = 0;
            lastEye1Seq = 0;
            eye0FrameSync = 0;
            hasEye0FrameSync = false;
            baseReady = false;
            baseFailed = false;
        }
    }

    void probeCapabilities(ID3D11Device* dev) {
        if (!dev || (capProbed && capProbedDev == dev)) return;

        IDXGIDevice* dxgiDev = nullptr;
        IDXGIAdapter* adp = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev) {
            if (SUCCEEDED(dxgiDev->GetAdapter(&adp)) && adp) {
                DXGI_ADAPTER_DESC ad{};
                if (SUCCEEDED(adp->GetDesc(&ad))) {
                    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, gpuName, sizeof(gpuName), nullptr, nullptr);
                }
            }
        }

        bool hasDxr = false;
        HMODULE hProbe = LoadLibraryA("d3d12.dll");
        if (hProbe) {
            auto pfnCreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(hProbe, "D3D12CreateDevice"));
            if (pfnCreateDevice) {
                ID3D12Device* tmpDev = nullptr;
                if (SUCCEEDED(pfnCreateDevice(adp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&tmpDev))) && tmpDev) {
                    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
                    if (SUCCEEDED(tmpDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) &&
                        opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1) {
                        hasDxr = true;
                    }
                    tmpDev->Release();
                }
            }
            FreeLibrary(hProbe);
        }

        SafeRelease(adp);
        SafeRelease(dxgiDev);

        dxrSupported = hasDxr;
        capProbed = true;
        capProbedDev = dev;

        {
            std::lock_guard<std::mutex> lk(g_rtxStatusMutex);
            g_status.dxrProbed = true;
            g_status.dxrSupported = hasDxr;
            if (gpuName[0] != '\0') {
                snprintf(g_status.gpuName, sizeof(g_status.gpuName), "%s", gpuName);
            }
        }
        LOG("RTX Probe: GPU='%s', DXR_1_1=%d (Standard TMVS & 3D Voxel GI available on all GPUs)",
            gpuName, hasDxr ? 1 : 0);
    }

    bool ensureBase(ID3D11Device* dev) {
        if (d11Dev != dev) {
            releaseAll(false);
            d11Dev = dev;
            d11Dev->AddRef();
            // Capture GPU adapter name safely
            IDXGIDevice* dxgiDev = nullptr;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev) {
                IDXGIAdapter* adp = nullptr;
                if (SUCCEEDED(dxgiDev->GetAdapter(&adp)) && adp) {
                    DXGI_ADAPTER_DESC ad{};
                    if (SUCCEEDED(adp->GetDesc(&ad))) {
                        WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, gpuName, sizeof(gpuName), nullptr, nullptr);
                    }
                    adp->Release();
                }
                dxgiDev->Release();
            }
        }
        if (baseReady) return true;
        if (baseFailed) return false;

        bool ok = true;
        ok &= SUCCEEDED(dev->CreateVertexShader(g_VS_RtxFull, sizeof(g_VS_RtxFull), nullptr, &vsFull));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxDownsampleLit, sizeof(g_CS_RtxDownsampleLit), nullptr, &csDownsampleLit));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelScrollDecay, sizeof(g_CS_VoxelScrollDecay), nullptr, &csScroll));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelInjectWorld3D, sizeof(g_CS_VoxelInjectWorld3D), nullptr, &csInjectWorld3D));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelInject, sizeof(g_CS_VoxelInject), nullptr, &csInject));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelMipDown, sizeof(g_CS_VoxelMipDown), nullptr, &csMipDown));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelConeTrace, sizeof(g_CS_VoxelConeTrace), nullptr, &csConeTrace));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxDenoise, sizeof(g_CS_RtxDenoise), nullptr, &csDenoise));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxAtrous, sizeof(g_CS_RtxAtrous), nullptr, &csAtrous));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxPrepRefl, sizeof(g_CS_RtxPrepRefl), nullptr, &csPrepRefl));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_VoxelTraceRefl, sizeof(g_CS_VoxelTraceRefl), nullptr, &csVoxelTraceRefl));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxDenoiseRefl, sizeof(g_CS_RtxDenoiseRefl), nullptr, &csDenoiseRefl));
        ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxAtrousRefl, sizeof(g_CS_RtxAtrousRefl), nullptr, &csAtrousRefl));
        ok &= SUCCEEDED(dev->CreatePixelShader(g_PS_RtxComposite, sizeof(g_PS_RtxComposite), nullptr, &psComposite));

        D3D11_BUFFER_DESC cbd{};
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.ByteWidth = sizeof(RtxVoxelCBData);
        ok &= SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &cbVoxel));

        D3D11_SAMPLER_DESC sd{};
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        ok &= SUCCEEDED(dev->CreateSamplerState(&sd, &sLinearWrap));
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        ok &= SUCCEEDED(dev->CreateSamplerState(&sd, &sLinearClamp));
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        ok &= SUCCEEDED(dev->CreateSamplerState(&sd, &sPointClamp));

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        ok &= SUCCEEDED(dev->CreateRasterizerState(&rd, &rs));

        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ok &= SUCCEEDED(dev->CreateDepthStencilState(&dd, &dss));

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ok &= SUCCEEDED(dev->CreateBlendState(&bd, &bs));

        if (!ok) {
            LOG("RTX: Base D3D11 shader/state creation failed");
            baseFailed = true;
            return false;
        }
        baseReady = true;
        return true;
    }

    bool ensureHalfTargets(UINT hw, UINT hh) {
        if (curHalfW == hw && curHalfH == hh && ndRtx.tex && litHalf.tex && matHalf.tex && giRaw.tex && reflRaw.tex &&
            headVisHalf.tex && prevNdHalf[0].tex && giPing[0].tex && reflPing[0].tex && visPing[0].tex) {
            return true;
        }
        ndRtx.release();
        litHalf.release();
        matHalf.release();
        giRaw.release();
        reflRaw.release();
        headVisHalf.release();
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 2; ++k) {
                giHist[e][k].release();
                reflHist[e][k].release();
                visHist[e][k].release();
            }
            prevNdHalf[e].release();
            giPing[e].release();
            reflPing[e].release();
            visPing[e].release();
            histValid[e] = false;
            prevNdValid[e] = false;
        }
        bool ok = ndRtx.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= litHalf.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= matHalf.create(d11Dev, hw, hh, DXGI_FORMAT_R8G8B8A8_UNORM);
        ok &= giRaw.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= reflRaw.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= headVisHalf.create(d11Dev, hw, hh, DXGI_FORMAT_R8G8B8A8_UNORM);
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 2; ++k) {
                ok &= giHist[e][k].create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
                ok &= reflHist[e][k].create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
                ok &= visHist[e][k].create(d11Dev, hw, hh, DXGI_FORMAT_R8G8B8A8_UNORM);
            }
            ok &= prevNdHalf[e].create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            ok &= giPing[e].create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            ok &= reflPing[e].create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            ok &= visPing[e].create(d11Dev, hw, hh, DXGI_FORMAT_R8G8B8A8_UNORM);
        }
        if (!ok) {
            LOG("RTX: Failed to allocate half-res targets (%ux%u)", hw, hh);
            return false;
        }
        curHalfW = hw;
        curHalfH = hh;
        return true;
    }

    bool ensureReflTargets(UINT rw, UINT rh) {
        if (curReflW == rw && curReflH == rh && ndRefl.tex && matRefl.tex && colRefl.tex && reflHiRaw.tex &&
            prevNdRefl[0].tex && reflHiPing[0].tex && reflHiPing[1].tex && reflHiHist[0][0].tex) {
            return true;
        }
        releaseReflTargets();
        bool ok = ndRefl.create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= matRefl.create(d11Dev, rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM);
        ok &= colRefl.create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ok &= reflHiRaw.create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 2; ++k) {
                ok &= reflHiHist[e][k].create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            }
            ok &= prevNdRefl[e].create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
            ok &= reflHiPing[e].create(d11Dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        if (!ok) {
            LOG("RTX: Failed to allocate high-res reflection targets (%ux%u)", rw, rh);
            releaseReflTargets();
            return false;
        }
        curReflW = rw;
        curReflH = rh;
        return true;
    }

    bool ensureVoxelTargets() {
        if (voxReady) return true;
        bool ok = vox0[0].create(d11Dev, kGridX, kGridY, kGridZ);
        ok &= vox0[1].create(d11Dev, kGridX, kGridY, kGridZ);
        ok &= vox1.create(d11Dev, kGridX / 2, kGridY / 2, kGridZ / 2);
        ok &= vox2.create(d11Dev, kGridX / 4, kGridY / 4, kGridZ / 4);
        if (ok) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = kMaxWorldSurfels * sizeof(VRRtxWorldSurfel);
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = sizeof(VRRtxWorldSurfel);
            ok &= SUCCEEDED(d11Dev->CreateBuffer(&bd, nullptr, &worldSurfelBuf)) && worldSurfelBuf != nullptr;
            if (ok) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                sd.Buffer.NumElements = kMaxWorldSurfels;
                ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(worldSurfelBuf, &sd, &worldSurfelSrv)) && worldSurfelSrv != nullptr;
            }
            if (ok) {
                D3D11_BUFFER_DESC lbd{};
                lbd.ByteWidth = kMaxWorldLights * sizeof(VRRtxWorldLight);
                lbd.Usage = D3D11_USAGE_DYNAMIC;
                lbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                lbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                lbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                lbd.StructureByteStride = sizeof(VRRtxWorldLight);
                ok &= SUCCEEDED(d11Dev->CreateBuffer(&lbd, nullptr, &worldLightBuf11)) && worldLightBuf11 != nullptr;
            }
            if (ok) {
                D3D11_SHADER_RESOURCE_VIEW_DESC lsd{};
                lsd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                lsd.Buffer.NumElements = kMaxWorldLights;
                ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(worldLightBuf11, &lsd, &worldLightSrv11)) && worldLightSrv11 != nullptr;
            }
            if (ok) hostSurfels.resize(kMaxWorldSurfels);
        }
        if (!ok) {
            LOG("RTX: Failed to allocate 3D voxel clipmap textures");
            releaseVoxel();
            return false;
        }
        voxReady = true;
        voxHistValid = false;
        LOG("RTX: 3D Voxel Radiance Clipmap ready (%ux%ux%u + 2 mips)", kGridX, kGridY, kGridZ);
        return true;
    }

    bool initDxr() {
        if (dxrReady) return true;
        if (dxrFailed || dxrAttempted) return false;
        dxrAttempted = true;

        // 1. D3D11.4 Fence interop capability
        if (FAILED(d11Dev->QueryInterface(IID_PPV_ARGS(&d11Dev5))) || !d11Dev5) {
            LOG("RTX DXR: ID3D11Device5 unavailable — falling back to Voxel GI");
            dxrFailed = true;
            return false;
        }
        ID3D11DeviceContext* imm = nullptr;
        d11Dev->GetImmediateContext(&imm);
        if (!imm || FAILED(imm->QueryInterface(IID_PPV_ARGS(&d11Ctx4))) || !d11Ctx4) {
            SafeRelease(imm);
            LOG("RTX DXR: ID3D11DeviceContext4 unavailable — falling back to Voxel GI");
            dxrFailed = true;
            return false;
        }
        SafeRelease(imm);

        // 2. Dynamically load d3d12.dll (ZERO static import!)
        hD3D12 = LoadLibraryA("d3d12.dll");
        if (!hD3D12) {
            LOG("RTX DXR: d3d12.dll missing — falling back to Voxel GI");
            dxrFailed = true;
            return false;
        }
        auto pfnCreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(hD3D12, "D3D12CreateDevice"));
        auto pfnSerializeRS = reinterpret_cast<PFN_D3D12SerializeRootSignature>(GetProcAddress(hD3D12, "D3D12SerializeRootSignature"));
        if (!pfnCreateDevice || !pfnSerializeRS) {
            LOG("RTX DXR: d3d12.dll exports missing — falling back to Voxel GI");
            dxrFailed = true;
            return false;
        }

        // Match the exact adapter LUID that D3D11 runs on
        IDXGIAdapter* matchAdp = nullptr;
        IDXGIDevice* dxgiDev = nullptr;
        if (SUCCEEDED(d11Dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) && dxgiDev) {
            dxgiDev->GetAdapter(&matchAdp);
            dxgiDev->Release();
        }

        HRESULT hr = pfnCreateDevice(matchAdp, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d12Dev));
        SafeRelease(matchAdp);
        if (FAILED(hr) || !d12Dev) {
            LOG("RTX DXR: D3D12CreateDevice failed (hr=0x%08X) — falling back to Voxel GI", hr);
            dxrFailed = true;
            return false;
        }

        // Check DXR Tier 1.1 (inline RayQuery) support
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
        if (FAILED(d12Dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) ||
            opts5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
            LOG("RTX DXR: GPU does not support D3D12_RAYTRACING_TIER_1_1 (tier=%d) — falling back to Voxel GI",
                static_cast<int>(opts5.RaytracingTier));
            dxrSupported = false;
            dxrFailed = true;
            return false;
        }
        dxrSupported = true;

        // 3. Direct queue, command allocators, command list, shared fence
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(d12Dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&d12Queue)))) {
            LOG("RTX DXR: CreateCommandQueue failed");
            dxrFailed = true;
            return false;
        }
        for (UINT i = 0; i < kFrameSlots; ++i) {
            if (FAILED(d12Dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAlloc[i])))) {
                dxrFailed = true;
                return false;
            }
        }
        if (FAILED(d12Dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAlloc[0], nullptr, IID_PPV_ARGS(&cmdList)))) {
            dxrFailed = true;
            return false;
        }
        cmdList->Close();

        if (FAILED(d11Dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d11Fence)))) {
            LOG("RTX DXR: CreateFence (D3D11) failed");
            dxrFailed = true;
            return false;
        }
        HANDLE hFence = nullptr;
        if (FAILED(d11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hFence)) || !hFence) {
            LOG("RTX DXR: Fence CreateSharedHandle failed");
            dxrFailed = true;
            return false;
        }
        hr = d12Dev->OpenSharedHandle(hFence, IID_PPV_ARGS(&d12Fence));
        CloseHandle(hFence);
        if (FAILED(hr) || !d12Fence) {
            LOG("RTX DXR: OpenSharedHandle (Fence) failed (hr=0x%08X)", hr);
            dxrFailed = true;
            return false;
        }
        fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        // 4. Root signatures (BuildMesh & Trace)
        auto makeRS = [&](const D3D12_ROOT_SIGNATURE_DESC& rsd, ID3D12RootSignature** outRs) -> bool {
            ID3DBlob* blob = nullptr;
            ID3DBlob* err = nullptr;
            HRESULT rhr = pfnSerializeRS(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
            if (FAILED(rhr) || !blob) {
                LOG("RTX DXR: D3D12SerializeRootSignature failed: %s",
                    err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown");
                SafeRelease(err);
                return false;
            }
            SafeRelease(err);
            rhr = d12Dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(outRs));
            blob->Release();
            return SUCCEEDED(rhr) && *outRs;
        };

        // ExtractLights RS: [0] CBV b0, [1] SRV table t0..t1, [2] UAV table u0
        {
            D3D12_DESCRIPTOR_RANGE rSrv{};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 2;
            rSrv.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE rUav{};
            rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rUav.NumDescriptors = 1;
            rUav.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[3] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0 };
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &rSrv };
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &rUav };

            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 3;
            rsd.pParameters = params;
            if (!makeRS(rsd, &rsExtract)) {
                dxrFailed = true;
                return false;
            }
        }

        // BuildMesh RS: [0] CBV b0, [1] SRV table t0..t1, [2] UAV table u0..u2
        {
            D3D12_DESCRIPTOR_RANGE rSrv{};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 2;
            rSrv.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE rUav{};
            rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rUav.NumDescriptors = 3;
            rUav.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[3] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0 };
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable = { 1, &rSrv };
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &rUav };

            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 3;
            rsd.pParameters = params;
            if (!makeRS(rsd, &rsBuild)) {
                dxrFailed = true;
                return false;
            }
        }

        // Trace RS: [0] CBV b0, [1] Root SRV t0 (TLAS), [2] SRV table t1..t12, [3] UAV table u0..u2, static sampler s0
        {
            D3D12_DESCRIPTOR_RANGE rSrv{};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 12;
            rSrv.BaseShaderRegister = 1;

            D3D12_DESCRIPTOR_RANGE rUav{};
            rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rUav.NumDescriptors = 3;
            rUav.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[4] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0 };
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1].Descriptor = { 0, 0 };
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &rSrv };
            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable = { 1, &rUav };

            D3D12_STATIC_SAMPLER_DESC skySamp{};
            skySamp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            skySamp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            skySamp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            skySamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            skySamp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            skySamp.MaxLOD = D3D12_FLOAT32_MAX;
            skySamp.ShaderRegister = 0;
            skySamp.RegisterSpace = 0;
            skySamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 4;
            rsd.pParameters = params;
            rsd.NumStaticSamplers = 1;
            rsd.pStaticSamplers = &skySamp;
            if (!makeRS(rsd, &rsTrace)) {
                dxrFailed = true;
                return false;
            }
        }

        // TraceRefl RS: [0] CBV b0, [1] Root SRV t0 (TLAS), [2] SRV table t1..t12, [3] UAV table u0, static sampler s0
        {
            D3D12_DESCRIPTOR_RANGE rSrv{};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 12;
            rSrv.BaseShaderRegister = 1;

            D3D12_DESCRIPTOR_RANGE rUav{};
            rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rUav.NumDescriptors = 1;
            rUav.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER params[4] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[0].Descriptor = { 0, 0 };
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            params[1].Descriptor = { 0, 0 };
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable = { 1, &rSrv };
            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable = { 1, &rUav };

            D3D12_STATIC_SAMPLER_DESC skySamp{};
            skySamp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            skySamp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            skySamp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            skySamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            skySamp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            skySamp.MaxLOD = D3D12_FLOAT32_MAX;
            skySamp.ShaderRegister = 0;
            skySamp.RegisterSpace = 0;
            skySamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 4;
            rsd.pParameters = params;
            rsd.NumStaticSamplers = 1;
            rsd.pStaticSamplers = &skySamp;
            if (!makeRS(rsd, &rsTraceRefl)) {
                dxrFailed = true;
                return false;
            }
        }

        // 5. Compute PSOs from embedded DXIL SM 6.5 bytecodes
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rsExtract;
        pd.CS = { g_CS_DxrExtractLights, sizeof(g_CS_DxrExtractLights) };
        if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoExtract)))) {
            LOG("RTX DXR: CreateComputePipelineState (ExtractLights) failed");
            dxrFailed = true;
            return false;
        }
        pd.pRootSignature = rsBuild;
        pd.CS = { g_CS_DxrBuildMesh, sizeof(g_CS_DxrBuildMesh) };
        if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoBuild)))) {
            LOG("RTX DXR: CreateComputePipelineState (BuildMesh) failed");
            dxrFailed = true;
            return false;
        }
        pd.pRootSignature = rsTrace;
        pd.CS = { g_CS_DxrTrace, sizeof(g_CS_DxrTrace) };
        if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoTrace)))) {
            LOG("RTX DXR: CreateComputePipelineState (Trace) failed");
            dxrFailed = true;
            return false;
        }
        pd.pRootSignature = rsTraceRefl;
        pd.CS = { g_CS_DxrTraceRefl, sizeof(g_CS_DxrTraceRefl) };
        if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoTraceRefl)))) {
            LOG("RTX DXR: CreateComputePipelineState (TraceRefl) failed");
            dxrFailed = true;
            return false;
        }

        // 6. Descriptor heap (3 frame slots x kDescsPerSlot descriptors)
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kFrameSlots * kDescsPerSlot;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d12Dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvUavHeap)))) {
            dxrFailed = true;
            return false;
        }
        heapInc = d12Dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        // 7. Helper to create D3D12 buffers
        auto makeBuf = [&](UINT64 bytes, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES initState, ID3D12Resource** outBuf) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = heapType;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = (std::max)(bytes, UINT64(256));
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags = flags;
            return SUCCEEDED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr, IID_PPV_ARGS(outBuf)));
        };

        // Upload CBs (3 slots x 2 dispatches x 256 bytes) & Instance Descs
        if (!makeBuf(kFrameSlots * 2 * kCbSlice, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_GENERIC_READ, &cbUpload)) {
            dxrFailed = true;
            return false;
        }
        D3D12_RANGE zeroRange{ 0, 0 };
        if (FAILED(cbUpload->Map(0, &zeroRange, reinterpret_cast<void**>(&cbMapped)))) {
            dxrFailed = true;
            return false;
        }
        for (UINT i = 0; i < kFrameSlots; ++i) {
            if (!makeBuf(UINT64(kMaxTlasInstances) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_UPLOAD,
                         D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &instUpload[i]) ||
                FAILED(instUpload[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&instMapped[i])))) {
                dxrFailed = true;
                return false;
            }
            if (!makeBuf(kWorldUploadCap, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &worldUploadBuf[i]) ||
                FAILED(worldUploadBuf[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&worldUploadMapped[i]))) ||
                !makeBuf(UINT64(kMaxStaticProtos) * sizeof(VRRtxWorldGeoDesc), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &worldGeoUpload[i]) ||
                FAILED(worldGeoUpload[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&worldGeoUploadMapped[i]))) ||
                !makeBuf(UINT64(kMaxWorldLights) * sizeof(VRRtxWorldLight), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &worldLightUpload[i]) ||
                FAILED(worldLightUpload[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&worldLightMapped[i]))) ||
                !makeBuf(UINT64(VRRtxScene::kMaxDynVerts) * sizeof(VRRtxWorldVert), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &dynVertsUpload[i]) ||
                FAILED(dynVertsUpload[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&dynVertsMapped[i]))) ||
                !makeBuf(UINT64(VRRtxScene::kMaxDynIndices) * sizeof(uint32_t), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, &dynIndicesUpload[i]) ||
                FAILED(dynIndicesUpload[i]->Map(0, &zeroRange, reinterpret_cast<void**>(&dynIndicesMapped[i])))) {
                LOG("RTX DXR: Real 3D upload buffer allocation failed");
                dxrFailed = true;
                return false;
            }
        }

        // 8. Live Slot 0 fallback + Real 3D World static pool + Dynamic skinned car pool + Acceleration Structures + Scratch
        const UINT64 posBytes      = UINT64(kBlasSlots) * kMaxVerts * 12ull;
        const UINT64 attrBytes     = UINT64(kBlasSlots) * kMaxVerts * 32ull;
        const UINT64 idxBytes      = UINT64(kBlasSlots) * kMaxIndices * 4ull;
        const UINT64 lightBytes    = UINT64(kMaxEmissiveLights) * 32ull;
        const UINT64 wVertsBytes   = UINT64(VRRtxScene::kMaxTotalPoolVerts) * sizeof(VRRtxWorldVert);
        const UINT64 wIdxBytes     = UINT64(VRRtxScene::kMaxTotalPoolIndices) * sizeof(uint32_t);
        const UINT64 wGeoBytes     = UINT64(kMaxStaticProtos) * sizeof(VRRtxWorldGeoDesc);
        const UINT64 wLightBytes   = UINT64(kMaxWorldLights) * sizeof(VRRtxWorldLight);
        const UINT64 dVertsBytes   = UINT64(VRRtxScene::kMaxDynVerts) * sizeof(VRRtxWorldVert);
        const UINT64 dIdxBytes     = UINT64(VRRtxScene::kMaxDynIndices) * sizeof(uint32_t);
        if (!makeBuf(posBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &allPos) ||
            !makeBuf(attrBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &allAttr) ||
            !makeBuf(idxBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &allIndices) ||
            !makeBuf(lightBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &lightListBuf) ||
            !makeBuf(wVertsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &worldVertsBuf) ||
            !makeBuf(wIdxBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &worldIndicesBuf) ||
            !makeBuf(wGeoBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &worldGeoDescBuf) ||
            !makeBuf(wLightBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &worldLightBuf) ||
            !makeBuf(dVertsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dynVertsBuf) ||
            !makeBuf(dIdxBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dynIndicesBuf)) {
            LOG("RTX DXR: Geometry buffer allocation failed");
            dxrFailed = true;
            return false;
        }

        D3D12_RAYTRACING_GEOMETRY_DESC gDesc{};
        gDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        gDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        gDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        gDesc.Triangles.VertexCount = kMaxVerts;
        gDesc.Triangles.VertexBuffer.StrideInBytes = 12;
        gDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        gDesc.Triangles.IndexCount = kMaxIndices;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
        blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        blasInputs.NumDescs = 1;
        blasInputs.pGeometryDescs = &gDesc;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
        d12Dev->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);

        D3D12_RAYTRACING_GEOMETRY_DESC dynGDesc{};
        dynGDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        dynGDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        dynGDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        dynGDesc.Triangles.VertexCount = VRRtxScene::kMaxDynVerts;
        dynGDesc.Triangles.VertexBuffer.StrideInBytes = sizeof(VRRtxWorldVert);
        dynGDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        dynGDesc.Triangles.IndexCount = VRRtxScene::kMaxDynIndices;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS dynBlasInputs{};
        dynBlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        dynBlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        dynBlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        dynBlasInputs.NumDescs = 1;
        dynBlasInputs.pGeometryDescs = &dynGDesc;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO dynBlasInfo{};
        d12Dev->GetRaytracingAccelerationStructurePrebuildInfo(&dynBlasInputs, &dynBlasInfo);

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
        tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        tlasInputs.NumDescs = kMaxTlasInstances;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
        d12Dev->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);

        blasSize = (blasInfo.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
        dynBlasSize = (dynBlasInfo.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
        tlasSize = (tlasInfo.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
        UINT64 maxScr = (std::max)((std::max)(blasInfo.ScratchDataSizeInBytes, dynBlasInfo.ScratchDataSizeInBytes),
                                   tlasInfo.ScratchDataSizeInBytes);
        maxScr = (std::max)(maxScr, UINT64(16ull * 1024ull * 1024ull));
        scratchSize = (maxScr + 255ull) & ~255ull;

        for (UINT i = 0; i < kBlasSlots; ++i) {
            if (!makeBuf(blasSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &blasBuf[i])) {
                dxrFailed = true;
                return false;
            }
        }
        if (!makeBuf(dynBlasSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &dynBlasBuf) ||
            !makeBuf(tlasSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &tlasBuf) ||
            !makeBuf(scratchSize, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &scratchBuf)) {
            dxrFailed = true;
            return false;
        }

        dxrReady = true;
        LOG("RTX DXR: Hardware DXR Tier 1.1 (RayQuery + Real 3D World) initialized on '%s' (TLAS=%u insts %.2f MB, worldPool=%.1f MB, dynBLAS=%.2f MB, scratch=%.2f MB)",
            gpuName, kMaxTlasInstances, double(tlasSize) / (1024.0 * 1024.0),
            double(wVertsBytes + wIdxBytes) / (1024.0 * 1024.0),
            double(dynBlasSize) / (1024.0 * 1024.0), double(scratchSize) / (1024.0 * 1024.0));
        return true;
    }

    bool ensureSharedTargets(UINT hw, UINT hh, DXGI_FORMAT ndFmt, DXGI_FORMAT colFmt) {
        if (sharedW == hw && sharedH == hh && sharedColFmt == colFmt &&
            s11Nd && s11Col && s11Mat && s11GiOut && s11ReflOut && s11HeadVis && s11Sky360 &&
            s12Nd && s12Col && s12Mat && s12GiOut && s12ReflOut && s12HeadVis && s12Sky360) {
            return true;
        }
        releaseSharedTargets();

        auto createSharedPairSized = [&](UINT tw, UINT th, DXGI_FORMAT fmt, UINT bindFlags, D3D12_RESOURCE_FLAGS d12Flags,
                                         ID3D11Texture2D** out11, ID3D12Resource** out12) -> bool {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = tw;
            td.Height = th;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = bindFlags;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            if (FAILED(d11Dev->CreateTexture2D(&td, nullptr, out11)) || !*out11) return false;

            IDXGIResource1* dxgiRes = nullptr;
            if (FAILED((*out11)->QueryInterface(IID_PPV_ARGS(&dxgiRes))) || !dxgiRes) return false;
            HANDLE hTex = nullptr;
            HRESULT hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hTex);
            dxgiRes->Release();
            if (FAILED(hr) || !hTex) return false;

            hr = d12Dev->OpenSharedHandle(hTex, IID_PPV_ARGS(out12));
            CloseHandle(hTex);
            (void)d12Flags;
            return SUCCEEDED(hr) && *out12;
        };
        auto createSharedPair = [&](DXGI_FORMAT fmt, UINT bindFlags, D3D12_RESOURCE_FLAGS d12Flags,
                                    ID3D11Texture2D** out11, ID3D12Resource** out12) -> bool {
            return createSharedPairSized(hw, hh, fmt, bindFlags, d12Flags, out11, out12);
        };

        bool ok = true;
        ok &= createSharedPair(ndFmt, D3D11_BIND_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE, &s11Nd, &s12Nd);
        ok &= createSharedPair(colFmt, D3D11_BIND_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE, &s11Col, &s12Col);
        ok &= createSharedPair(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE, &s11Mat, &s12Mat);
        ok &= createSharedPairSized(256u, 128u, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                    D3D11_BIND_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE, &s11Sky360, &s12Sky360);
        ok &= createSharedPair(DXGI_FORMAT_R16G16B16A16_FLOAT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &s11GiOut, &s12GiOut);
        ok &= createSharedPair(DXGI_FORMAT_R16G16B16A16_FLOAT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &s11ReflOut, &s12ReflOut);
        ok &= createSharedPair(DXGI_FORMAT_R8G8B8A8_UNORM,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &s11HeadVis, &s12HeadVis);
        if (ok) {
            ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(s11GiOut, nullptr, &s11GiSrv));
            ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(s11ReflOut, nullptr, &s11ReflSrv));
            ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(s11HeadVis, nullptr, &s11HeadVisSrv));
        }
        if (!ok) {
            LOG("RTX DXR: Shared D3D11<->D3D12 texture allocation failed (%ux%u)", hw, hh);
            releaseSharedTargets();
            return false;
        }
        sharedW = hw;
        sharedH = hh;
        sharedColFmt = colFmt;

        // Compute mesh dims fitting within MAX_MESH_W x MAX_MESH_H preserving aspect ratio
        const float aspect = static_cast<float>(hw) / static_cast<float>(hh);
        if (aspect >= static_cast<float>(kMaxMeshW) / static_cast<float>(kMaxMeshH)) {
            meshW = kMaxMeshW;
            meshH = std::clamp(static_cast<UINT>(std::lround(static_cast<float>(meshW) / aspect)), 32u, kMaxMeshH);
        } else {
            meshH = kMaxMeshH;
            meshW = std::clamp(static_cast<UINT>(std::lround(static_cast<float>(meshH) * aspect)), 32u, kMaxMeshW);
        }
        return true;
    }

    bool ensureSharedReflTargets(UINT rw, UINT rh) {
        if (sharedReflW == rw && sharedReflH == rh &&
            s11NdRefl && s11ColRefl && s11MatRefl && s11ReflHiOut && s11ReflHiSrv &&
            s12NdRefl && s12ColRefl && s12MatRefl && s12ReflHiOut) {
            return true;
        }
        releaseSharedReflTargets();

        auto createSharedPair = [&](DXGI_FORMAT fmt, UINT bindFlags,
                                    ID3D11Texture2D** out11, ID3D12Resource** out12) -> bool {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = rw;
            td.Height = rh;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = bindFlags;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            if (FAILED(d11Dev->CreateTexture2D(&td, nullptr, out11)) || !*out11) return false;

            IDXGIResource1* dxgiRes = nullptr;
            if (FAILED((*out11)->QueryInterface(IID_PPV_ARGS(&dxgiRes))) || !dxgiRes) return false;
            HANDLE hTex = nullptr;
            HRESULT hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hTex);
            dxgiRes->Release();
            if (FAILED(hr) || !hTex) return false;

            hr = d12Dev->OpenSharedHandle(hTex, IID_PPV_ARGS(out12));
            CloseHandle(hTex);
            return SUCCEEDED(hr) && *out12;
        };

        bool ok = true;
        ok &= createSharedPair(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, &s11NdRefl, &s12NdRefl);
        ok &= createSharedPair(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, &s11ColRefl, &s12ColRefl);
        ok &= createSharedPair(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, &s11MatRefl, &s12MatRefl);
        ok &= createSharedPair(DXGI_FORMAT_R16G16B16A16_FLOAT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                               &s11ReflHiOut, &s12ReflHiOut);
        if (ok) {
            ok &= SUCCEEDED(d11Dev->CreateShaderResourceView(s11ReflHiOut, nullptr, &s11ReflHiSrv));
        }
        if (!ok) {
            LOG("RTX DXR: Shared high-res reflection allocation failed (%ux%u)", rw, rh);
            releaseSharedReflTargets();
            return false;
        }
        sharedReflW = rw;
        sharedReflH = rh;
        return true;
    }

    static float computeBlackHoleStrength(const float* fc) {
        if (!fc) return 0.0f;
        const int skyMode = static_cast<int>(std::lround(fc[20 * 4 + 0]));
        const float bhSize = fc[40 * 4 + 3];
        if (bhSize <= 0.0f) return 0.0f;
        const float sz = std::clamp(bhSize, 0.0f, 1.5f);
        if (skyMode == 3) return std::clamp(0.50f + 0.55f * sz, 0.50f, 1.35f);
        if (skyMode == 5) return std::clamp(0.35f + 0.35f * sz, 0.35f, 0.85f);
        return 0.0f;
    }

    void fillVoxelCB(RtxVoxelCBData& cb, const VRRtxFrameInput& in, const VRRtxSettings& s,
                     float voxelSize, const float origin[3], bool histValid,
                     UINT dstW, UINT dstH, UINT dstD, UINT flags) {
        std::memset(&cb, 0, sizeof(cb));
        const float* fc = in.frameConstants;
        auto row = [&](int r) { return fc + r * 4; };
        std::memcpy(cb.proj, row(1), 16);
        std::memcpy(cb.viewToW0, row(3), 16);
        std::memcpy(cb.viewToW1, row(4), 16);
        std::memcpy(cb.viewToW2, row(5), 16);
        std::memcpy(cb.prevW2C0, row(28), 16);
        std::memcpy(cb.prevW2C1, row(29), 16);
        std::memcpy(cb.prevW2C2, row(30), 16);
        std::memcpy(cb.prevProj, row(31), 16);
        std::memcpy(cb.sunWorld, row(7), 16);
        cb.sunWorld[3] = (fc[6 * 4 + 3] > 0.5f) ? fc[7 * 4 + 3] : 0.0f;
        std::memcpy(cb.sunColor, row(9), 16);
        cb.skyColor[0] = row(10)[0];
        cb.skyColor[1] = row(10)[1];
        cb.skyColor[2] = row(10)[2];
        cb.skyColor[3] = row(47)[2]; // tmnfScale
        cb.gridOriginSize[0] = origin[0];
        cb.gridOriginSize[1] = origin[1];
        cb.gridOriginSize[2] = origin[2];
        cb.gridOriginSize[3] = voxelSize;
        cb.prevGridOrigin[0] = prevGridOrigin[0];
        cb.prevGridOrigin[1] = prevGridOrigin[1];
        cb.prevGridOrigin[2] = prevGridOrigin[2];
        cb.prevGridOrigin[3] = histValid ? 1.0f : 0.0f;
        cb.screenParams[0] = static_cast<float>(in.halfW);
        cb.screenParams[1] = static_cast<float>(in.halfH);
        cb.screenParams[2] = 1.0f / static_cast<float>(in.halfW);
        cb.screenParams[3] = 1.0f / static_cast<float>(in.halfH);
        cb.fullScreen[0] = static_cast<float>(in.fullW);
        cb.fullScreen[1] = static_cast<float>(in.fullH);
        cb.fullScreen[2] = 1.0f / static_cast<float>(in.fullW);
        cb.fullScreen[3] = 1.0f / static_cast<float>(in.fullH);
        cb.rtxParams[0] = s.giStrength;
        cb.rtxParams[1] = s.reflectStrength;
        cb.rtxParams[2] = s.shadowStrength;
        cb.rtxParams[3] = s.maxRange;
        cb.rtxControl[0] = static_cast<float>(s.quality);
        cb.rtxControl[1] = static_cast<float>(in.frameIndex % 64u);
        cb.rtxControl[2] = static_cast<float>(in.eye);
        cb.rtxControl[3] = static_cast<float>(s.mode);
        cb.mipParams[0] = static_cast<float>(dstW);
        cb.mipParams[1] = static_cast<float>(dstH);
        cb.mipParams[2] = static_cast<float>(dstD);
        cb.mipParams[3] = static_cast<float>(flags);
        cb.rtxExtra[0] = static_cast<float>(s.debugView);
        cb.rtxExtra[1] = fc[23 * 4 + 0]; // TMVS wetness
        cb.rtxExtra[2] = fc[23 * 4 + 2]; // TMVS puddles
        cb.rtxExtra[3] = fc[25 * 4 + 3]; // TMVS dry polish reflections
        cb.carInfo[0] = in.carPos[0];
        cb.carInfo[1] = in.carPos[1];
        cb.carInfo[2] = in.carPos[2];
        cb.carInfo[3] = in.carValid ? 1.0f : 0.0f;
        cb.carUpAndNight[0] = in.carUp[0];
        cb.carUpAndNight[1] = in.carUp[1];
        cb.carUpAndNight[2] = in.carUp[2];
        cb.carUpAndNight[3] = std::clamp(fc[20 * 4 + 1], 0.0f, 1.0f);
        cb.headlight0[0] = in.headlightLeft[0];
        cb.headlight0[1] = in.headlightLeft[1];
        cb.headlight0[2] = in.headlightLeft[2];
        cb.headlight0[3] = in.headlightRange;
        cb.headlight1[0] = in.headlightRight[0];
        cb.headlight1[1] = in.headlightRight[1];
        cb.headlight1[2] = in.headlightRight[2];
        cb.headlight1[3] = in.headlightsValid ? in.headlightStrength : 0.0f;
        cb.headlight2[0] = in.headlightDir[0];
        cb.headlight2[1] = in.headlightDir[1];
        cb.headlight2[2] = in.headlightDir[2];
        cb.headlight2[3] = in.headlightCosOuter;
        cb.worldFlags[0] = 0.0f;
        cb.worldFlags[1] = static_cast<float>(lastLightCount);
        cb.worldFlags[2] = std::clamp(fc[49 * 4 + 0], 0.0f, 3.0f);
        cb.worldFlags[3] = carMoveFactor;
        const bool anyStyle = (s.stylePreset != 0) ||
                              (s.clearcoat > 0.01f || s.roadSheen > 0.01f || s.wetAsphalt > 0.01f ||
                               s.localSpec > 0.01f || s.foliageGlow > 0.01f || s.atmoGlow > 0.01f);
        const float specOcc = !anyStyle ? 0.0f : ((s.stylePreset == 2) ? 0.95f : 0.85f);
        cb.rtxStyle[0] = std::clamp(s.clearcoat, 0.0f, 1.5f);
        cb.rtxStyle[1] = std::clamp(s.roadSheen, 0.0f, 1.5f);
        cb.rtxStyle[2] = std::clamp(s.localSpec, 0.0f, 2.0f);
        cb.rtxStyle[3] = std::clamp(s.foliageGlow, 0.0f, 1.5f);
        cb.rtxStyle2[0] = std::clamp(s.wetAsphalt, 0.0f, 1.5f);
        cb.rtxStyle2[1] = specOcc;
        cb.rtxStyle2[2] = std::clamp(s.atmoGlow, 0.0f, 1.5f);
        cb.rtxStyle2[3] = static_cast<float>(std::clamp(s.stylePreset, 0, 3));
        cb.proj2AndRefl[0] = fc[2 * 4 + 0];
        cb.proj2AndRefl[1] = fc[2 * 4 + 1];
        cb.proj2AndRefl[2] = static_cast<float>((in.depth ? 1u : 0u) | (in.normal ? 2u : 0u));
        cb.proj2AndRefl[3] = static_cast<float>(std::clamp(s.reflectQuality, 0, 2));
        cb.reflScreen[0] = static_cast<float>(in.halfW);
        cb.reflScreen[1] = static_cast<float>(in.halfH);
        cb.reflScreen[2] = 1.0f / static_cast<float>(in.halfW);
        cb.reflScreen[3] = 1.0f / static_cast<float>(in.halfH);
    }

    UINT buildFrameWorldLights(const VRRtxFrameInput& in, const VRRtxSettings& s,
                               const float camPos[3], VRRtxWorldLight* outLights, UINT maxLights) {
        if (!outLights || maxLights == 0 || !in.frameConstants) return 0;
        const float* fc = in.frameConstants;
        const float nightFactor = std::clamp(fc[20 * 4 + 1], 0.0f, 1.0f);
        const float floodlights = std::clamp(fc[49 * 4 + 0], 0.0f, 3.0f);
        const float tmnfScale = (std::max)(fc[47 * 4 + 2] * 0.5f, 0.45f);
        const float nightBoost = (0.45f + 0.90f * nightFactor) * tmnfScale;

        UINT count = 0;
        if (in.carValid) {
            const float rearOff = std::clamp(in.carRearZ - 0.45f, -3.2f, -2.35f);
            const float rearX = in.carPos[0] + in.carFwd[0] * rearOff + in.carUp[0] * (in.carWheelH + 0.34f);
            const float rearY = in.carPos[1] + in.carFwd[1] * rearOff + in.carUp[1] * (in.carWheelH + 0.34f);
            const float rearZ = in.carPos[2] + in.carFwd[2] * rearOff + in.carUp[2] * (in.carWheelH + 0.34f);
            const float halfOff = in.carHalfTrack * 0.68f;
            if (in.carBraking) {
                const float tailPower = 2.6f * nightBoost;
                const float tailR = 1.0f;
                const float tailG = 0.07f;
                const float tailB = 0.02f;
                const float tailRange = 7.5f;

                // Negative radius encodes car-attached light (skip car pixels + static-only shadow ray!)
                for (int side = -1; side <= 1 && count < maxLights; side += 2) {
                    VRRtxWorldLight& L = outLights[count++];
                    L.posAndRadius[0] = rearX + in.carRight[0] * (halfOff * float(side));
                    L.posAndRadius[1] = rearY + in.carRight[1] * (halfOff * float(side));
                    L.posAndRadius[2] = rearZ + in.carRight[2] * (halfOff * float(side));
                    L.posAndRadius[3] = -0.18f;
                    L.colorAndRange[0] = tailR * tailPower;
                    L.colorAndRange[1] = tailG * tailPower;
                    L.colorAndRange[2] = tailB * tailPower;
                    L.colorAndRange[3] = tailRange;
                    L.dirAndCosCone[0] = -in.carFwd[0];
                    L.dirAndCosCone[1] = -in.carFwd[1];
                    L.dirAndCosCone[2] = -in.carFwd[2];
                    L.dirAndCosCone[3] = 0.35f;
                }
            }

            if (in.carTurbo && count < maxLights) {
                VRRtxWorldLight& L = outLights[count++];
                const float exDist = rearOff - 0.15f;
                const float exH = in.carWheelH + 0.18f;
                const float turboPower = 3.8f * nightBoost;
                L.posAndRadius[0] = in.carPos[0] + in.carFwd[0] * exDist + in.carUp[0] * exH;
                L.posAndRadius[1] = in.carPos[1] + in.carFwd[1] * exDist + in.carUp[1] * exH;
                L.posAndRadius[2] = in.carPos[2] + in.carFwd[2] * exDist + in.carUp[2] * exH;
                L.posAndRadius[3] = -0.28f;
                L.colorAndRange[0] = 1.0f * turboPower;
                L.colorAndRange[1] = 0.42f * turboPower;
                L.colorAndRange[2] = 0.08f * turboPower;
                L.colorAndRange[3] = 10.5f;
                L.dirAndCosCone[0] = -in.carFwd[0];
                L.dirAndCosCone[1] = -in.carFwd[1];
                L.dirAndCosCone[2] = -in.carFwd[2];
                L.dirAndCosCone[3] = -0.15f;
            }
        }

        if (count < maxLights) {
            const uint32_t added = VRRtxScene::CollectClosestStaticEmitters(
                camPos, s.maxRange * 1.35f, outLights + count, maxLights - count);
            const float emitScale = floodlights * nightBoost;
            for (uint32_t i = 0; i < added; ++i) {
                outLights[count + i].colorAndRange[0] *= emitScale;
                outLights[count + i].colorAndRange[1] *= emitScale;
                outLights[count + i].colorAndRange[2] *= emitScale;
            }
            count += added;
        }
        return count;
    }

    static float halfToFloat(uint16_t h) {
        const uint32_t sign = (uint32_t(h >> 15) & 1u) << 31;
        const uint32_t exp = (uint32_t(h >> 10) & 0x1Fu);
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

    void runSelfTest(ID3D11DeviceContext* ctx, int activeMode, UINT halfW, UINT halfH,
                     ID3D11ShaderResourceView* ndHalfSrv, ID3D11Texture2D* litHalfTex,
                     ID3D11ShaderResourceView* specSrv, bool carValid,
                     const float* frameConstants,
                     ID3D11ShaderResourceView* giRawSrv,
                     UINT reflW, UINT reflH, ID3D11ShaderResourceView* reflSrv) {
        if (!ctx || !ndHalfSrv || !litHalfTex || !frameConstants || !giRawSrv || !reflSrv ||
            halfW < 32 || halfH < 32 || reflW < 32 || reflH < 32) {
            return;
        }
        ID3D11Resource* ndRes = nullptr;
        ID3D11Resource* giRes = nullptr;
        ID3D11Resource* rfRes = nullptr;
        ndHalfSrv->GetResource(&ndRes);
        giRawSrv->GetResource(&giRes);
        reflSrv->GetResource(&rfRes);
        if (!ndRes || !giRes || !rfRes) {
            SafeRelease(ndRes);
            SafeRelease(giRes);
            SafeRelease(rfRes);
            return;
        }

        // Sample optional MSpecular buffer across matching viewport quadrants
        int specHas = specSrv ? 1 : 0;
        int specFmt = 0;
        double specAvg[4] = {};
        if (specSrv) {
            ID3D11Resource* spRes = nullptr;
            specSrv->GetResource(&spRes);
            if (spRes) {
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                spRes->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    auto* spTex = static_cast<ID3D11Texture2D*>(spRes);
                    D3D11_TEXTURE2D_DESC spDesc{};
                    spTex->GetDesc(&spDesc);
                    specFmt = static_cast<int>(spDesc.Format);
                    if (spDesc.Width >= 16 && spDesc.Height >= 16 && spDesc.SampleDesc.Count == 1) {
                        const DXGI_FORMAT f = spDesc.Format;
                        const bool isF16 = (f == DXGI_FORMAT_R16G16B16A16_FLOAT);
                        const bool isRgba8 = (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_TYPELESS);
                        const bool isBgra8 = (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS);
                        const bool isRgb10 = (f == DXGI_FORMAT_R10G10B10A2_UNORM);
                        if (isF16 || isRgba8 || isBgra8 || isRgb10) {
                            D3D11_TEXTURE2D_DESC ssd{};
                            ssd.Width = 16;
                            ssd.Height = 16;
                            ssd.MipLevels = 1;
                            ssd.ArraySize = 1;
                            ssd.Format = f;
                            ssd.SampleDesc.Count = 1;
                            ssd.Usage = D3D11_USAGE_STAGING;
                            ssd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                            ID3D11Texture2D* stSp = nullptr;
                            if (SUCCEEDED(d11Dev->CreateTexture2D(&ssd, nullptr, &stSp)) && stSp) {
                                const float uq[4] = { 0.25f, 0.50f, 0.75f, 0.50f };
                                const float vq[4] = { 0.65f, 0.65f, 0.65f, 0.82f };
                                const UINT dstX[4] = { 0u, 8u, 0u, 8u };
                                const UINT dstY[4] = { 0u, 0u, 8u, 8u };
                                for (int q = 0; q < 4; ++q) {
                                    UINT cx = static_cast<UINT>(uq[q] * static_cast<float>(spDesc.Width));
                                    UINT cy = static_cast<UINT>(vq[q] * static_cast<float>(spDesc.Height));
                                    UINT lx = (cx >= 4u) ? (cx - 4u) : 0u;
                                    UINT ly = (cy >= 4u) ? (cy - 4u) : 0u;
                                    if (lx + 8u > spDesc.Width) lx = spDesc.Width - 8u;
                                    if (ly + 8u > spDesc.Height) ly = spDesc.Height - 8u;
                                    D3D11_BOX box{ lx, ly, 0u, lx + 8u, ly + 8u, 1u };
                                    ctx->CopySubresourceRegion(stSp, 0, dstX[q], dstY[q], 0, spRes, 0, &box);
                                }
                                D3D11_MAPPED_SUBRESOURCE ms{};
                                if (SUCCEEDED(ctx->Map(stSp, 0, D3D11_MAP_READ, 0, &ms))) {
                                    for (UINT y = 0; y < 16; ++y) {
                                        const uint8_t* rowPtr = static_cast<const uint8_t*>(ms.pData) + size_t(y) * ms.RowPitch;
                                        for (UINT x = 0; x < 16; ++x) {
                                            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                                            if (isF16) {
                                                const uint16_t* p = reinterpret_cast<const uint16_t*>(rowPtr) + x * 4u;
                                                r = halfToFloat(p[0]);
                                                g = halfToFloat(p[1]);
                                                b = halfToFloat(p[2]);
                                                a = halfToFloat(p[3]);
                                            } else if (isRgba8) {
                                                const uint8_t* p = rowPtr + x * 4u;
                                                r = p[0] / 255.0f;
                                                g = p[1] / 255.0f;
                                                b = p[2] / 255.0f;
                                                a = p[3] / 255.0f;
                                            } else if (isBgra8) {
                                                const uint8_t* p = rowPtr + x * 4u;
                                                r = p[2] / 255.0f;
                                                g = p[1] / 255.0f;
                                                b = p[0] / 255.0f;
                                                a = p[3] / 255.0f;
                                            } else if (isRgb10) {
                                                const uint32_t v = reinterpret_cast<const uint32_t*>(rowPtr)[x];
                                                r = (v & 0x3FFu) / 1023.0f;
                                                g = ((v >> 10) & 0x3FFu) / 1023.0f;
                                                b = ((v >> 20) & 0x3FFu) / 1023.0f;
                                                a = ((v >> 30) & 0x3u) / 3.0f;
                                            }
                                            if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) && std::isfinite(a)) {
                                                specAvg[0] += r;
                                                specAvg[1] += g;
                                                specAvg[2] += b;
                                                specAvg[3] += a;
                                            }
                                        }
                                    }
                                    ctx->Unmap(stSp, 0);
                                    for (int c = 0; c < 4; ++c) specAvg[c] /= 256.0;
                                }
                                SafeRelease(stSp);
                            }
                        }
                    }
                }
                SafeRelease(spRes);
            }
        }

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = 16;
        sd.Height = 16;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        ID3D11Texture2D* stNd = nullptr;
        ID3D11Texture2D* stLit = nullptr;
        ID3D11Texture2D* stGi = nullptr;
        ID3D11Texture2D* stRf = nullptr;
        if (SUCCEEDED(d11Dev->CreateTexture2D(&sd, nullptr, &stNd)) &&
            SUCCEEDED(d11Dev->CreateTexture2D(&sd, nullptr, &stLit)) &&
            SUCCEEDED(d11Dev->CreateTexture2D(&sd, nullptr, &stGi)) &&
            SUCCEEDED(d11Dev->CreateTexture2D(&sd, nullptr, &stRf))) {
            // Sample four 8x8 regions across lower-center viewport: left road, center, right road, near car/road
            const float uq[4] = { 0.25f, 0.50f, 0.75f, 0.50f };
            const float vq[4] = { 0.65f, 0.65f, 0.65f, 0.82f };
            const UINT dstX[4] = { 0u, 8u, 0u, 8u };
            const UINT dstY[4] = { 0u, 0u, 8u, 8u };
            for (int q = 0; q < 4; ++q) {
                UINT cx = static_cast<UINT>(uq[q] * static_cast<float>(halfW));
                UINT cy = static_cast<UINT>(vq[q] * static_cast<float>(halfH));
                UINT lx = (cx >= 4u) ? (cx - 4u) : 0u;
                UINT ly = (cy >= 4u) ? (cy - 4u) : 0u;
                if (lx + 8u > halfW) lx = halfW - 8u;
                if (ly + 8u > halfH) ly = halfH - 8u;
                D3D11_BOX box{ lx, ly, 0u, lx + 8u, ly + 8u, 1u };
                ctx->CopySubresourceRegion(stNd,  0, dstX[q], dstY[q], 0, ndRes,      0, &box);
                ctx->CopySubresourceRegion(stLit, 0, dstX[q], dstY[q], 0, litHalfTex, 0, &box);
                ctx->CopySubresourceRegion(stGi,  0, dstX[q], dstY[q], 0, giRes,      0, &box);
                UINT rcx = static_cast<UINT>(uq[q] * static_cast<float>(reflW));
                UINT rcy = static_cast<UINT>(vq[q] * static_cast<float>(reflH));
                UINT rlx = (rcx >= 4u) ? (rcx - 4u) : 0u;
                UINT rly = (rcy >= 4u) ? (rcy - 4u) : 0u;
                if (rlx + 8u > reflW) rlx = reflW - 8u;
                if (rly + 8u > reflH) rly = reflH - 8u;
                D3D11_BOX rbox{ rlx, rly, 0u, rlx + 8u, rly + 8u, 1u };
                ctx->CopySubresourceRegion(stRf,  0, dstX[q], dstY[q], 0, rfRes,      0, &rbox);
            }

            auto sampleStats = [&](ID3D11Texture2D* st, double avg[4], int& nonZero) {
                avg[0] = avg[1] = avg[2] = avg[3] = 0.0;
                nonZero = 0;
                D3D11_MAPPED_SUBRESOURCE ms{};
                if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &ms))) return false;
                for (UINT y = 0; y < 16; ++y) {
                    const uint16_t* row = reinterpret_cast<const uint16_t*>(
                        static_cast<const uint8_t*>(ms.pData) + size_t(y) * ms.RowPitch);
                    for (UINT x = 0; x < 16; ++x) {
                        const float r = halfToFloat(row[x * 4u + 0u]);
                        const float g = halfToFloat(row[x * 4u + 1u]);
                        const float b = halfToFloat(row[x * 4u + 2u]);
                        const float a = halfToFloat(row[x * 4u + 3u]);
                        if (std::isfinite(r) && std::isfinite(g) && std::isfinite(b) && std::isfinite(a)) {
                            avg[0] += r;
                            avg[1] += g;
                            avg[2] += b;
                            avg[3] += a;
                            if (r + g + b > 1e-4f) ++nonZero;
                        }
                    }
                }
                ctx->Unmap(st, 0);
                for (int c = 0; c < 4; ++c) avg[c] /= 256.0;
                return true;
            };

            bool ndOk = false;
            int ndValid = 0;
            double zMin = 1e30, zMax = -1e30, zSumValid = 0.0, zSumRaw = 0.0;
            {
                D3D11_MAPPED_SUBRESOURCE ms{};
                if (SUCCEEDED(ctx->Map(stNd, 0, D3D11_MAP_READ, 0, &ms))) {
                    ndOk = true;
                    for (UINT y = 0; y < 16; ++y) {
                        const uint16_t* row = reinterpret_cast<const uint16_t*>(
                            static_cast<const uint8_t*>(ms.pData) + size_t(y) * ms.RowPitch);
                        for (UINT x = 0; x < 16; ++x) {
                            const float z = halfToFloat(row[x * 4u + 3u]);
                            if (std::isfinite(z)) {
                                zSumRaw += z;
                                if (z > 0.05f && z < 50000.0f) {
                                    ++ndValid;
                                    zSumValid += z;
                                    if (z < zMin) zMin = z;
                                    if (z > zMax) zMax = z;
                                }
                            }
                        }
                    }
                    ctx->Unmap(stNd, 0);
                }
            }
            const double dispZMin = (ndValid > 0) ? zMin : (zSumRaw / 256.0);
            const double dispZMax = (ndValid > 0) ? zMax : (zSumRaw / 256.0);
            const double dispZAvg = (ndValid > 0) ? (zSumValid / ndValid) : (zSumRaw / 256.0);

            double litAvg[4] = {}, giAvg[4] = {}, rfAvg[4] = {};
            int litNz = 0, giNz = 0, rfNz = 0;
            if (ndOk && sampleStats(stLit, litAvg, litNz) && sampleStats(stGi, giAvg, giNz) && sampleStats(stRf, rfAvg, rfNz)) {
                const VRRtxSceneStats ss = VRRtxScene::GetStats();
                LOG("RTX SelfTest (mode=%d %s, %ux%u, R%ux%u): ND_valid=%d/256 z=(%.2f..%.2f avg=%.2f) proj2=(%.6f,%.4f) | LIT=(%.2f,%.2f,%.2f) | GI=(%.3f,%.3f,%.3f) vis=%.3f nz=%d | REFL=(%.3f,%.3f,%.3f) conf=%.3f nz=%d | SPEC(has=%d fmt=%d avg=%.3f,%.3f,%.3f,%.3f) car=%d bhStr=%.2f | Real3D(protos=%u/%u cutout=%u inst=%u tris=%uK dyn=%u draws/%uK lights=%u emitters=%u)",
                    activeMode, (activeMode == 2) ? "DXR" : "Voxel", halfW, halfH, reflW, reflH,
                    ndValid, dispZMin, dispZMax, dispZAvg,
                    frameConstants[8], frameConstants[9],
                    litAvg[0], litAvg[1], litAvg[2],
                    giAvg[0], giAvg[1], giAvg[2], giAvg[3], giNz,
                    rfAvg[0], rfAvg[1], rfAvg[2], rfAvg[3], rfNz,
                    specHas, specFmt, specAvg[0], specAvg[1], specAvg[2], specAvg[3], carValid ? 1 : 0,
                    computeBlackHoleStrength(frameConstants),
                    ss.readyProtoCount, ss.protoCount, ss.cutoutProtoCount, ss.staticInstanceCount, ss.staticTriCountK,
                    ss.dynDrawCount, ss.dynTriCountK, lastLightCount, ss.staticEmitterCount);
            }
        }
        SafeRelease(stRf);
        SafeRelease(stGi);
        SafeRelease(stLit);
        SafeRelease(stNd);
        SafeRelease(rfRes);
        SafeRelease(giRes);
        SafeRelease(ndRes);
    }

    void unbindCompute(ID3D11DeviceContext* ctx) {
        ID3D11ShaderResourceView* nullSrvs[12] = {};
        ID3D11UnorderedAccessView* nullUavs[4] = {};
        ctx->CSSetShaderResources(0, 12, nullSrvs);
        ctx->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    bool runVoxelMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
                      float voxelSize, const float curOrigin[3],
                      bool useHiRefl, UINT reflW, UINT reflH,
                      ID3D11ShaderResourceView*& outGiRawSrv,
                      ID3D11ShaderResourceView*& outReflRawSrv,
                      ID3D11ShaderResourceView*& outVisRawSrv,
                      ID3D11ShaderResourceView*& outReflHiRawSrv) {
        outReflHiRawSrv = nullptr;
        if (!ensureVoxelTargets()) return false;
        ID3D11DeviceContext* ctx = in.ctx;
        RtxVoxelCBData cb{};

        // Eye 0 updates toroidal 3D voxel clipmap + 2 mips once per stereo frame
        if (in.eye == 0 || !voxHistValid) {
            const int prevIdx = voxIdx;
            const int curIdx = 1 - voxIdx;
            const bool validScroll = voxHistValid && in.temporalValid;

            // Clear RTVs so no SRV/UAV hazard
            ID3D11RenderTargetView* noRtv = nullptr;
            ctx->OMSetRenderTargets(1, &noRtv, nullptr);
            ID3D11ShaderResourceView* noPs[8] = {};
            ctx->PSSetShaderResources(0, 8, noPs);

            fillVoxelCB(cb, in, s, voxelSize, curOrigin, validScroll, kGridX, kGridY, kGridZ, 0);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);

            // 1. Scroll & decay prev -> cur
            ctx->CSSetShader(csScroll, nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &vox0[prevIdx].srv);
            ctx->CSSetUnorderedAccessViews(0, 1, &vox0[curIdx].uav, nullptr);
            ctx->Dispatch(kGridX / 4, kGridY / 4, kGridZ / 4);
            unbindCompute(ctx);

            // 1b. Inject Real 3D World + live skinned car surfels (360 degrees, Non-RT GPUs!)
            if (worldSurfelBuf && worldSurfelSrv && !hostSurfels.empty()) {
                const float* fc = in.frameConstants;
                const float camEye[3] = { fc[3 * 4 + 3], fc[4 * 4 + 3], fc[5 * 4 + 3] };
                const uint32_t sfCount = VRRtxScene::BuildNearbySurfels(
                    camEye, s.maxRange * 1.15f, hostSurfels.data(), kMaxWorldSurfels);
                if (sfCount > 0) {
                    D3D11_MAPPED_SUBRESOURCE ms{};
                    if (SUCCEEDED(ctx->Map(worldSurfelBuf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &ms)) && ms.pData) {
                        std::memcpy(ms.pData, hostSurfels.data(), size_t(sfCount) * sizeof(VRRtxWorldSurfel));
                        ctx->Unmap(worldSurfelBuf, 0u);
                        fillVoxelCB(cb, in, s, voxelSize, curOrigin, validScroll, sfCount, 1u, 1u, 0);
                        cb.worldFlags[2] = computeBlackHoleStrength(in.frameConstants);
                        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
                        ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
                        ctx->CSSetShader(csInjectWorld3D, nullptr, 0);
                        ctx->CSSetShaderResources(0, 1, &worldSurfelSrv);
                        ctx->CSSetUnorderedAccessViews(0, 1, &vox0[curIdx].uav, nullptr);
                        ctx->Dispatch((sfCount + 63u) / 64u, 1u, 1u);
                        unbindCompute(ctx);
                    }
                }
            }

            // 1c. Build & upload 3D World Lights once per stereo frame (Eye 0)
            if (worldLightBuf11 && worldLightSrv11) {
                const float* fc = in.frameConstants;
                const float camEye[3] = { fc[3 * 4 + 3], fc[4 * 4 + 3], fc[5 * 4 + 3] };
                lastLightCount = buildFrameWorldLights(in, s, camEye, hostLights, kMaxWorldLights);
                D3D11_MAPPED_SUBRESOURCE ms{};
                if (SUCCEEDED(ctx->Map(worldLightBuf11, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &ms)) && ms.pData) {
                    const size_t copyBytes = size_t((std::max)(1u, lastLightCount)) * sizeof(VRRtxWorldLight);
                    if (lastLightCount == 0) {
                        std::memset(ms.pData, 0, sizeof(VRRtxWorldLight));
                    } else {
                        std::memcpy(ms.pData, hostLights, copyBytes);
                    }
                    ctx->Unmap(worldLightBuf11, 0u);
                }
            }

            // 2. Inject quarter-res G-buffer radiance into cur (from post-lighting HDR)
            ID3D11ShaderResourceView* injSrvs[2] = { in.ndHalf, litHalf.srv };
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetShader(csInject, nullptr, 0);
            ctx->CSSetShaderResources(0, 2, injSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, &vox0[curIdx].uav, nullptr);
            const UINT qx = (in.halfW + 1u) / 2u;
            const UINT qy = (in.halfH + 1u) / 2u;
            ctx->Dispatch((qx + 7u) / 8u, (qy + 7u) / 8u, 1);
            unbindCompute(ctx);

            // 3. Mip0 -> Mip1
            fillVoxelCB(cb, in, s, voxelSize, curOrigin, validScroll, kGridX / 2, kGridY / 2, kGridZ / 2, 0);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetShader(csMipDown, nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &vox0[curIdx].srv);
            ctx->CSSetUnorderedAccessViews(0, 1, &vox1.uav, nullptr);
            ctx->Dispatch((kGridX / 2) / 4, (kGridY / 2) / 4, (kGridZ / 2) / 4);
            unbindCompute(ctx);

            // 4. Mip1 -> Mip2
            fillVoxelCB(cb, in, s, voxelSize, curOrigin, validScroll, kGridX / 4, kGridY / 4, kGridZ / 4, 0);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetShader(csMipDown, nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &vox1.srv);
            ctx->CSSetUnorderedAccessViews(0, 1, &vox2.uav, nullptr);
            ctx->Dispatch((kGridX / 4) / 4, (kGridY / 4) / 4, (kGridZ / 4) / 4);
            unbindCompute(ctx);

            voxIdx = curIdx;
            prevGridOrigin[0] = curOrigin[0];
            prevGridOrigin[1] = curOrigin[1];
            prevGridOrigin[2] = curOrigin[2];
            voxHistValid = true;
        }

        // 5. Cone Trace half-res GI + AO + Soft Sun Shadow + (Low) material-aware Reflections + 3D World Lights + headlight visibility (u2)
        fillVoxelCB(cb, in, s, voxelSize, curOrigin, in.temporalValid, in.halfW, in.halfH, 1, 0);
        cb.worldFlags[0] = in.skyEnv360 ? 1.0f : 0.0f;
        cb.worldFlags[1] = static_cast<float>(lastLightCount);
        cb.worldFlags[2] = std::clamp(in.frameConstants[49 * 4 + 0], 0.0f, 3.0f);
        cb.proj2AndRefl[3] = useHiRefl ? static_cast<float>(std::clamp(s.reflectQuality, 1, 2)) : 0.0f;
        if (useHiRefl) {
            cb.reflScreen[0] = static_cast<float>(reflW);
            cb.reflScreen[1] = static_cast<float>(reflH);
            cb.reflScreen[2] = 1.0f / static_cast<float>(reflW);
            cb.reflScreen[3] = 1.0f / static_cast<float>(reflH);
        }
        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
        ID3D11ShaderResourceView* ctSrvs[8] = {
            in.ndHalf, vox0[voxIdx].srv, vox1.srv, vox2.srv, litHalf.srv, matHalf.srv, worldLightSrv11,
            in.skyEnv360 ? in.skyEnv360 : litHalf.srv
        };
        ID3D11UnorderedAccessView* ctUavs[3] = { giRaw.uav, reflRaw.uav, headVisHalf.uav };
        ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
        ctx->CSSetSamplers(0, 1, &sLinearWrap);
        ctx->CSSetShader(csConeTrace, nullptr, 0);
        ctx->CSSetShaderResources(0, 8, ctSrvs);
        ctx->CSSetUnorderedAccessViews(0, 3, ctUavs, nullptr);
        ctx->Dispatch((in.halfW + 7u) / 8u, (in.halfH + 7u) / 8u, 1);
        unbindCompute(ctx);

        // 5b. High-res Voxel + SSR reflection pass (Medium 1280p / High up to 1920p native)
        if (useHiRefl) {
            ID3D11SamplerState* rSamps[3] = { sLinearWrap, sLinearClamp, sPointClamp };
            ID3D11ShaderResourceView* rSrvs[8] = {
                ndRefl.srv, vox0[voxIdx].srv, vox1.srv, vox2.srv, colRefl.srv, matRefl.srv, worldLightSrv11,
                in.skyEnv360 ? in.skyEnv360 : colRefl.srv
            };
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetSamplers(0, 3, rSamps);
            ctx->CSSetShader(csVoxelTraceRefl, nullptr, 0);
            ctx->CSSetShaderResources(0, 8, rSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, &reflHiRaw.uav, nullptr);
            ctx->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);
            unbindCompute(ctx);
            outReflHiRawSrv = reflHiRaw.srv;
        }

        outGiRawSrv = giRaw.srv;
        outReflRawSrv = reflRaw.srv;
        outVisRawSrv = headVisHalf.srv;
        return true;
    }

    bool runDxrMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
                    bool useHiRefl, UINT reflW, UINT reflH,
                    ID3D11ShaderResourceView*& outGiRawSrv,
                    ID3D11ShaderResourceView*& outReflRawSrv,
                    ID3D11ShaderResourceView*& outVisRawSrv,
                    ID3D11ShaderResourceView*& outReflHiRawSrv,
                    int& outBlasCount, int& outTriCountK, bool& outReal3dActive,
                    int& outStaticInstCount, int& outDynTriCountK) {
        outReflHiRawSrv = nullptr;
        outReal3dActive = false;
        outStaticInstCount = 0;
        outDynTriCountK = 0;
        if (!initDxr()) return false;

        // Inspect format of ndHalf; col is always uniform post-lighting R16G16B16A16_FLOAT litHalf
        ID3D11Resource* ndRes = nullptr;
        in.ndHalf->GetResource(&ndRes);
        if (!ndRes || !litHalf.tex) {
            SafeRelease(ndRes);
            return false;
        }
        D3D11_TEXTURE2D_DESC ndDesc{};
        static_cast<ID3D11Texture2D*>(ndRes)->GetDesc(&ndDesc);
        const DXGI_FORMAT colFmt = litHalf.fmt;

        if (!ensureSharedTargets(in.halfW, in.halfH, ndDesc.Format, colFmt)) {
            SafeRelease(ndRes);
            return false;
        }
        const bool doHiRefl = useHiRefl && ensureSharedReflTargets(reflW, reflH);

        // Wait for this command allocator slot to finish on GPU
        const UINT slot = frameSlot;
        frameSlot = (frameSlot + 1u) % kFrameSlots;
        if (slotFence[slot] > 0 && d12Fence->GetCompletedValue() < slotFence[slot]) {
            if (SUCCEEDED(d12Fence->SetEventOnCompletion(slotFence[slot], fenceEvent))) {
                WaitForSingleObject(fenceEvent, 2000);
            }
        }

        // Reset persistent static prototype BLAS cache on map change
        const uint64_t curEpoch = VRRtxScene::GetResetEpoch();
        if (curEpoch != lastResetEpoch) {
            resetDxrWorldProtos();
            lastResetEpoch = curEpoch;
        }

        // Copy half-res G-buffer + post-lighting HDR + decoded PBR material (+ high-res refl inputs) into shared NT textures (D3D11 side)
        ID3D11DeviceContext* ctx = in.ctx;
        ctx->CopyResource(s11Nd, ndRes);
        ctx->CopyResource(s11Col, litHalf.tex);
        ctx->CopyResource(s11Mat, matHalf.tex);
        if (doHiRefl) {
            ctx->CopyResource(s11NdRefl, ndRefl.tex);
            ctx->CopyResource(s11ColRefl, colRefl.tex);
            ctx->CopyResource(s11MatRefl, matRefl.tex);
        }
        if (in.skyEnv360 && (in.eye == 0 || !hasSkyEnv360)) {
            ID3D11Resource* skyRes = nullptr;
            in.skyEnv360->GetResource(&skyRes);
            if (skyRes) {
                D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
                skyRes->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                    D3D11_TEXTURE2D_DESC sd{};
                    static_cast<ID3D11Texture2D*>(skyRes)->GetDesc(&sd);
                    if (sd.Width == 256u && sd.Height == 128u && sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                        ctx->CopyResource(s11Sky360, skyRes);
                        hasSkyEnv360 = true;
                    }
                }
                skyRes->Release();
            }
        } else if (!in.skyEnv360 && in.eye == 0) {
            hasSkyEnv360 = false;
        }
        SafeRelease(ndRes);

        const UINT64 d11Val = ++fenceVal;
        if (FAILED(d11Ctx4->Signal(d11Fence, d11Val))) return false;
        d11Ctx4->Flush();

        const float* fc = in.frameConstants;
        const float camPos[3] = { fc[3 * 4 + 3], fc[4 * 4 + 3], fc[5 * 4 + 3] };

        // On Eye 0: upload up to 12 new static prototypes, refresh albedos, upload live skinned car, select closest instances
        bool updateWorldGeo = false;
        bool updateWorldLights = false;
        bool updateDynCar = false;
        bool uploadProtos = false;
        bool buildTlas = false;
        bool buildFallbackGbuf = false;
        UINT64 geoDescBytes = UINT64(kMaxStaticProtos) * sizeof(VRRtxWorldGeoDesc);
        UINT64 lightBytes = UINT64(kMaxWorldLights) * sizeof(VRRtxWorldLight);

        struct ProtoCopyJob {
            UINT protoId;
            UINT vtxOffset;
            UINT idxOffset;
            UINT vtxCount;
            UINT idxCount;
            UINT64 upVtxOff;
            UINT64 upIdxOff;
        };
        std::vector<ProtoCopyJob> protoJobs;

        if (in.eye == 0 || validBlasMask == 0) {
            buildTlas = true;
            // 1. Copy newly ready static prototypes (rate-limited to 12/frame & 6 MB/frame)
            if (VRRtxScene::CopyNewPrototypesForDxr(protoUploaded, kMaxStaticProtos, 12u,
                                                    6u * 1024u * 1024u, tmpProtoUploads)) {
                UINT64 upCur = 0;
                for (const auto& item : tmpProtoUploads) {
                    if (item.protoId >= kMaxStaticProtos || protoUploaded[item.protoId]) continue;
                    const UINT vCnt = static_cast<UINT>(item.verts.size());
                    const UINT iCnt = static_cast<UINT>(item.indices.size());
                    if (vCnt < 3u || iCnt < 3u) continue;
                    if (worldVtxCursor + vCnt > VRRtxScene::kMaxTotalPoolVerts ||
                        worldIdxCursor + iCnt > VRRtxScene::kMaxTotalPoolIndices) {
                        continue;
                    }
                    const UINT64 vBytes = UINT64(vCnt) * sizeof(VRRtxWorldVert);
                    const UINT64 iBytes = UINT64(iCnt) * sizeof(uint32_t);
                    const UINT64 alignedVOff = (upCur + 31ull) & ~31ull;
                    const UINT64 alignedIOff = (alignedVOff + vBytes + 31ull) & ~31ull;
                    if (alignedIOff + iBytes > kWorldUploadCap) break;

                    // Prebuild BLAS sized to this prototype
                    D3D12_RAYTRACING_GEOMETRY_DESC pgd{};
                    pgd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                    pgd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                    pgd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                    pgd.Triangles.VertexCount = vCnt;
                    pgd.Triangles.VertexBuffer.StrideInBytes = sizeof(VRRtxWorldVert);
                    pgd.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                    pgd.Triangles.IndexCount = iCnt;

                    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS pIn{};
                    pIn.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                    pIn.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
                    pIn.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                    pIn.NumDescs = 1;
                    pIn.pGeometryDescs = &pgd;

                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pInfo{};
                    d12Dev->GetRaytracingAccelerationStructurePrebuildInfo(&pIn, &pInfo);
                    if (pInfo.ScratchDataSizeInBytes > scratchSize || pInfo.ResultDataMaxSizeInBytes == 0) continue;

                    const UINT64 pBlasSz = (pInfo.ResultDataMaxSizeInBytes + 255ull) & ~255ull;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC rd{};
                    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    rd.Width = pBlasSz;
                    rd.Height = 1;
                    rd.DepthOrArraySize = 1;
                    rd.MipLevels = 1;
                    rd.SampleDesc.Count = 1;
                    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    ID3D12Resource* newBlas = nullptr;
                    if (FAILED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, IID_PPV_ARGS(&newBlas))) || !newBlas) {
                        continue;
                    }

                    std::memcpy(worldUploadMapped[slot] + alignedVOff, item.verts.data(), size_t(vBytes));
                    std::memcpy(worldUploadMapped[slot] + alignedIOff, item.indices.data(), size_t(iBytes));
                    upCur = alignedIOff + iBytes;

                    protoBlas[item.protoId] = newBlas;
                    protoUploaded[item.protoId] = 1;
                    protoGeoHost[item.protoId].vtxOffset = worldVtxCursor;
                    protoGeoHost[item.protoId].idxOffset = worldIdxCursor;
                    protoGeoHost[item.protoId].flags = item.flags;
                    std::memcpy(protoGeoHost[item.protoId].baseAlbedo, item.baseAlbedo, 16);

                    protoJobs.push_back({ item.protoId, worldVtxCursor, worldIdxCursor, vCnt, iCnt, alignedVOff, alignedIOff });
                    worldVtxCursor += vCnt;
                    worldIdxCursor += iCnt;
                }
                uploadProtos = !protoJobs.empty();
            }

            // 2. Sync probed linear albedos into worldGeoDescBuf only when dirty or prototypes uploaded
            if (uploadProtos || validBlasMask == 0 || VRRtxScene::ConsumeAlbedoDirty()) {
                VRRtxScene::CopyAllProtoAlbedos(protoGeoHost, kMaxStaticProtos);
                std::memcpy(worldGeoUploadMapped[slot], protoGeoHost, size_t(geoDescBytes));
                updateWorldGeo = true;
            }

            // 2b. Build & stage up to 32 CPU 3D World Lights into slots [0..31] (GPU ExtractLights writes [32..63])
            lastLightCount = buildFrameWorldLights(in, s, camPos, hostLights, 32u);
            if (worldLightMapped[slot]) {
                std::memset(worldLightMapped[slot], 0, 32u * sizeof(VRRtxWorldLight));
                if (lastLightCount > 0) {
                    std::memcpy(worldLightMapped[slot], hostLights, size_t(lastLightCount) * sizeof(VRRtxWorldLight));
                }
                lightBytes = UINT64(32u) * sizeof(VRRtxWorldLight);
                updateWorldLights = true;
            }

            // 3. Copy live skinned dynamic car frame mesh
            VRRtxScene::CopyDynamicFrameMesh(tmpDynVerts, tmpDynIndices);
            if (tmpDynVerts.size() >= 3u && tmpDynIndices.size() >= 3u &&
                tmpDynVerts.size() <= VRRtxScene::kMaxDynVerts &&
                tmpDynIndices.size() <= VRRtxScene::kMaxDynIndices) {
                std::memcpy(dynVertsMapped[slot], tmpDynVerts.data(), tmpDynVerts.size() * sizeof(VRRtxWorldVert));
                std::memcpy(dynIndicesMapped[slot], tmpDynIndices.data(), tmpDynIndices.size() * sizeof(uint32_t));
                updateDynCar = true;
                dynHasGeometry = true;
                dynTriCount = static_cast<UINT>(tmpDynIndices.size() / 3u);
            } else {
                dynHasGeometry = false;
                dynTriCount = 0;
            }

            // 4. Distance-cull & cap closest uploaded static instances for VR FPS
            const uint32_t maxInst = (s.quality == 0) ? 384u : ((s.quality == 1) ? 768u : 1408u);
            const float cullRange = (std::min)(s.maxRange, 128.0f) + 32.0f;
            VRRtxScene::CollectClosestStaticInstances(camPos, cullRange, maxInst,
                                                      protoUploaded, kMaxStaticProtos, tmpClosestInsts);
            outReal3dActive = (tmpClosestInsts.size() >= 8u);
            buildFallbackGbuf = !outReal3dActive;
        } else {
            outReal3dActive = (tmpClosestInsts.size() >= 8u);
        }

        // Write descriptors for this frame slot (kDescsPerSlot descriptors per slot)
        const UINT baseDesc = slot * kDescsPerSlot;
        auto cpuHandle = [&](UINT i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(baseDesc + i) * heapInc;
            return h;
        };
        auto gpuHandle = [&](UINT i) {
            D3D12_GPU_DESCRIPTOR_HANDLE h = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64(baseDesc + i) * heapInc;
            return h;
        };

        auto writeTexSRV = [&](UINT i, ID3D12Resource* res, DXGI_FORMAT fmt) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = fmt;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            d12Dev->CreateShaderResourceView(res, &d, cpuHandle(i));
        };
        auto writeTexUAV = [&](UINT i, ID3D12Resource* res, DXGI_FORMAT fmt) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = fmt;
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d12Dev->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(i));
        };
        auto writeBufUAV = [&](UINT i, ID3D12Resource* res, UINT count, UINT stride) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            d.Buffer.NumElements = count;
            d.Buffer.StructureByteStride = stride;
            d12Dev->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(i));
        };
        auto writeBufSRV = [&](UINT i, ID3D12Resource* res, UINT count, UINT stride) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Buffer.NumElements = count;
            d.Buffer.StructureByteStride = stride;
            d12Dev->CreateShaderResourceView(res, &d, cpuHandle(i));
        };

        // ExtractLights (t0..t1, u0=slot5) & BuildMesh (t0..t1, u0..u2=slots2..4)
        writeTexSRV(0, s12Nd, ndDesc.Format);
        writeTexSRV(1, s12Col, colFmt);
        writeBufUAV(2, allPos, kBlasSlots * kMaxVerts * 3u, 4u);
        writeBufUAV(3, allAttr, kBlasSlots * kMaxVerts, 32u);
        writeBufUAV(4, allIndices, kBlasSlots * kMaxIndices, 4u);
        writeBufUAV(5, worldLightBuf, kMaxWorldLights, sizeof(VRRtxWorldLight));

        // Trace table (t1..t12 = slots 6..17, u0..u2 = slots 18..20)
        writeTexSRV(6, s12Nd, ndDesc.Format);
        writeTexSRV(7, s12Col, colFmt);
        writeBufSRV(8, allAttr, kBlasSlots * kMaxVerts, 32u);
        writeBufSRV(9, allIndices, kBlasSlots * kMaxIndices, 4u);
        writeTexSRV(10, s12Mat, DXGI_FORMAT_R8G8B8A8_UNORM);
        writeBufSRV(11, worldLightBuf, kMaxWorldLights, sizeof(VRRtxWorldLight));
        writeBufSRV(12, worldVertsBuf, VRRtxScene::kMaxTotalPoolVerts, sizeof(VRRtxWorldVert));
        writeBufSRV(13, worldIndicesBuf, VRRtxScene::kMaxTotalPoolIndices, sizeof(uint32_t));
        writeBufSRV(14, worldGeoDescBuf, kMaxStaticProtos, sizeof(VRRtxWorldGeoDesc));
        writeBufSRV(15, dynVertsBuf, VRRtxScene::kMaxDynVerts, sizeof(VRRtxWorldVert));
        writeBufSRV(16, dynIndicesBuf, VRRtxScene::kMaxDynIndices, sizeof(uint32_t));
        writeTexSRV(17, s12Sky360, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexUAV(18, s12GiOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexUAV(19, s12ReflOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexUAV(20, s12HeadVis, DXGI_FORMAT_R8G8B8A8_UNORM);

        // High-res TraceRefl table (t1..t12 = slots 21..32, u0 = slot 33)
        if (doHiRefl) {
            writeTexSRV(21, s12NdRefl, DXGI_FORMAT_R16G16B16A16_FLOAT);
            writeTexSRV(22, s12ColRefl, DXGI_FORMAT_R16G16B16A16_FLOAT);
            writeBufSRV(23, allAttr, kBlasSlots * kMaxVerts, 32u);
            writeBufSRV(24, allIndices, kBlasSlots * kMaxIndices, 4u);
            writeTexSRV(25, s12MatRefl, DXGI_FORMAT_R8G8B8A8_UNORM);
            writeBufSRV(26, worldLightBuf, kMaxWorldLights, sizeof(VRRtxWorldLight));
            writeBufSRV(27, worldVertsBuf, VRRtxScene::kMaxTotalPoolVerts, sizeof(VRRtxWorldVert));
            writeBufSRV(28, worldIndicesBuf, VRRtxScene::kMaxTotalPoolIndices, sizeof(uint32_t));
            writeBufSRV(29, worldGeoDescBuf, kMaxStaticProtos, sizeof(VRRtxWorldGeoDesc));
            writeBufSRV(30, dynVertsBuf, VRRtxScene::kMaxDynVerts, sizeof(VRRtxWorldVert));
            writeBufSRV(31, dynIndicesBuf, VRRtxScene::kMaxDynIndices, sizeof(uint32_t));
            writeTexSRV(32, s12Sky360, DXGI_FORMAT_R16G16B16A16_FLOAT);
            writeTexUAV(33, s12ReflHiOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
        }

        // Populate DxrCB
        DxrCBData cb{};
        std::memcpy(cb.proj, fc + 1 * 4, 16);
        std::memcpy(cb.viewToW0, fc + 3 * 4, 16);
        std::memcpy(cb.viewToW1, fc + 4 * 4, 16);
        std::memcpy(cb.viewToW2, fc + 5 * 4, 16);
        std::memcpy(cb.sunWorld, fc + 7 * 4, 16);
        cb.sunWorld[3] = (fc[6 * 4 + 3] > 0.5f) ? fc[7 * 4 + 3] : 0.0f;
        std::memcpy(cb.sunColor, fc + 9 * 4, 16);
        cb.skyColor[0] = fc[10 * 4 + 0];
        cb.skyColor[1] = fc[10 * 4 + 1];
        cb.skyColor[2] = fc[10 * 4 + 2];
        cb.skyColor[3] = fc[47 * 4 + 2];
        cb.halfParams[0] = static_cast<float>(in.halfW);
        cb.halfParams[1] = static_cast<float>(in.halfH);
        cb.halfParams[2] = 1.0f / static_cast<float>(in.halfW);
        cb.halfParams[3] = 1.0f / static_cast<float>(in.halfH);
        cb.meshParams[0] = static_cast<float>(meshW);
        cb.meshParams[1] = static_cast<float>(meshH);
        cb.meshParams[2] = 0.0f;
        cb.meshParams[3] = static_cast<float>(tmpClosestInsts.size() + (dynHasGeometry ? 1u : 0u) + (buildFallbackGbuf ? 1u : 0u));
        cb.rtxParams[0] = s.giStrength;
        cb.rtxParams[1] = s.reflectStrength;
        cb.rtxParams[2] = s.shadowStrength;
        cb.rtxParams[3] = s.maxRange;
        cb.rtxControl[0] = static_cast<float>(s.quality);
        cb.rtxControl[1] = static_cast<float>(in.frameIndex % 64u);
        cb.rtxControl[2] = static_cast<float>(in.eye);
        cb.rtxControl[3] = hasSkyEnv360 ? 1.0f : 0.0f;
        cb.carInfo[0] = in.carPos[0];
        cb.carInfo[1] = in.carPos[1];
        cb.carInfo[2] = in.carPos[2];
        cb.carInfo[3] = 0.0f;
        cb.carUpAndNight[0] = in.carUp[0];
        cb.carUpAndNight[1] = in.carUp[1];
        cb.carUpAndNight[2] = in.carUp[2];
        cb.carUpAndNight[3] = std::clamp(fc[20 * 4 + 1], 0.0f, 1.0f);
        cb.headlight0[0] = in.headlightLeft[0];
        cb.headlight0[1] = in.headlightLeft[1];
        cb.headlight0[2] = in.headlightLeft[2];
        cb.headlight0[3] = in.headlightRange;
        cb.headlight1[0] = in.headlightRight[0];
        cb.headlight1[1] = in.headlightRight[1];
        cb.headlight1[2] = in.headlightRight[2];
        cb.headlight1[3] = in.headlightsValid ? in.headlightStrength : 0.0f;
        cb.headlight2[0] = in.headlightDir[0];
        cb.headlight2[1] = in.headlightDir[1];
        cb.headlight2[2] = in.headlightDir[2];
        cb.headlight2[3] = in.headlightCosOuter;
        cb.worldFlags[0] = outReal3dActive ? 1.0f : 0.0f;
        cb.worldFlags[1] = static_cast<float>(tmpClosestInsts.size());
        cb.worldFlags[2] = static_cast<float>(dynTriCount);
        cb.worldFlags[3] = static_cast<float>(kMaxWorldLights);
        cb.bhParams[0] = computeBlackHoleStrength(fc);
        cb.bhParams[1] = std::clamp(fc[49 * 4 + 0], 0.0f, 3.0f);
        cb.bhParams[2] = in.carValid ? 1.0f : 0.0f;
        cb.bhParams[3] = static_cast<float>(lastLightCount);
        const bool anyStyleDxr = (s.stylePreset != 0) ||
                                 (s.clearcoat > 0.01f || s.roadSheen > 0.01f || s.wetAsphalt > 0.01f ||
                                  s.localSpec > 0.01f || s.foliageGlow > 0.01f || s.atmoGlow > 0.01f);
        const float specOccDxr = !anyStyleDxr ? 0.0f : ((s.stylePreset == 2) ? 0.95f : 0.85f);
        cb.rtxStyle[0] = std::clamp(s.clearcoat, 0.0f, 1.5f);
        cb.rtxStyle[1] = std::clamp(s.roadSheen, 0.0f, 1.5f);
        cb.rtxStyle[2] = std::clamp(s.localSpec, 0.0f, 2.0f);
        cb.rtxStyle[3] = std::clamp(s.foliageGlow, 0.0f, 1.5f);
        cb.rtxStyle2[0] = std::clamp(s.wetAsphalt, 0.0f, 1.5f);
        cb.rtxStyle2[1] = specOccDxr;
        cb.rtxStyle2[2] = std::clamp(s.atmoGlow, 0.0f, 1.5f);
        cb.rtxStyle2[3] = static_cast<float>(std::clamp(s.stylePreset, 0, 3));
        cb.reflParams[0] = static_cast<float>(doHiRefl ? reflW : in.halfW);
        cb.reflParams[1] = static_cast<float>(doHiRefl ? reflH : in.halfH);
        cb.reflParams[2] = 1.0f / static_cast<float>(doHiRefl ? reflW : in.halfW);
        cb.reflParams[3] = 1.0f / static_cast<float>(doHiRefl ? reflH : in.halfH);
        cb.reflControl[0] = doHiRefl ? static_cast<float>(std::clamp(s.reflectQuality, 1, 2)) : 0.0f;

        const UINT64 cbOffset0 = UINT64(slot) * 2ull * kCbSlice;
        std::memcpy(cbMapped + cbOffset0, &cb, sizeof(cb));
        const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr0 = cbUpload->GetGPUVirtualAddress() + cbOffset0;

        // Record D3D12 command list
        if (FAILED(cmdAlloc[slot]->Reset()) || FAILED(cmdList->Reset(cmdAlloc[slot], nullptr))) {
            return false;
        }
        ID3D12DescriptorHeap* heaps[1] = { srvUavHeap };
        cmdList->SetDescriptorHeaps(1, heaps);

        auto trans = [](ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
            return b;
        };
        auto uavBar = [](ID3D12Resource* r) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = r;
            return b;
        };

        // Transition shared NT textures from COMMON -> SRV / UAV
        D3D12_RESOURCE_BARRIER enterBars[11];
        UINT nEnter = 0;
        enterBars[nEnter++] = trans(s12Nd, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enterBars[nEnter++] = trans(s12Col, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enterBars[nEnter++] = trans(s12Mat, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enterBars[nEnter++] = trans(s12Sky360, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        enterBars[nEnter++] = trans(s12GiOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enterBars[nEnter++] = trans(s12ReflOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        enterBars[nEnter++] = trans(s12HeadVis, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (doHiRefl) {
            enterBars[nEnter++] = trans(s12NdRefl, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            enterBars[nEnter++] = trans(s12ColRefl, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            enterBars[nEnter++] = trans(s12MatRefl, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            enterBars[nEnter++] = trans(s12ReflHiOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        cmdList->ResourceBarrier(nEnter, enterBars);

        // Copy Real 3D World static prototypes / albedo descriptors / 3D world lights / live skinned car buffers
        if (uploadProtos || updateWorldGeo || updateWorldLights || updateDynCar) {
            D3D12_RESOURCE_BARRIER toCopy[6];
            UINT nCopy = 0;
            if (uploadProtos) {
                toCopy[nCopy++] = trans(worldVertsBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                toCopy[nCopy++] = trans(worldIndicesBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (updateWorldGeo) {
                toCopy[nCopy++] = trans(worldGeoDescBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (updateWorldLights) {
                toCopy[nCopy++] = trans(worldLightBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (updateDynCar) {
                toCopy[nCopy++] = trans(dynVertsBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                toCopy[nCopy++] = trans(dynIndicesBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            cmdList->ResourceBarrier(nCopy, toCopy);

            if (uploadProtos) {
                for (const auto& j : protoJobs) {
                    cmdList->CopyBufferRegion(worldVertsBuf, UINT64(j.vtxOffset) * sizeof(VRRtxWorldVert),
                                              worldUploadBuf[slot], j.upVtxOff, UINT64(j.vtxCount) * sizeof(VRRtxWorldVert));
                    cmdList->CopyBufferRegion(worldIndicesBuf, UINT64(j.idxOffset) * sizeof(uint32_t),
                                              worldUploadBuf[slot], j.upIdxOff, UINT64(j.idxCount) * sizeof(uint32_t));
                }
            }
            if (updateWorldGeo) {
                cmdList->CopyBufferRegion(worldGeoDescBuf, 0, worldGeoUpload[slot], 0, geoDescBytes);
            }
            if (updateWorldLights) {
                cmdList->CopyBufferRegion(worldLightBuf, 0, worldLightUpload[slot], 0, lightBytes);
            }
            if (updateDynCar) {
                cmdList->CopyBufferRegion(dynVertsBuf, 0, dynVertsUpload[slot], 0,
                                          UINT64(tmpDynVerts.size()) * sizeof(VRRtxWorldVert));
                cmdList->CopyBufferRegion(dynIndicesBuf, 0, dynIndicesUpload[slot], 0,
                                          UINT64(tmpDynIndices.size()) * sizeof(uint32_t));
            }

            D3D12_RESOURCE_BARRIER fromCopy[6];
            UINT nBack = 0;
            if (uploadProtos) {
                fromCopy[nBack++] = trans(worldVertsBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                fromCopy[nBack++] = trans(worldIndicesBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (updateWorldGeo) {
                fromCopy[nBack++] = trans(worldGeoDescBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (updateWorldLights) {
                fromCopy[nBack++] = trans(worldLightBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (updateDynCar) {
                fromCopy[nBack++] = trans(dynVertsBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                fromCopy[nBack++] = trans(dynIndicesBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            cmdList->ResourceBarrier(nBack, fromCopy);
        }

        // Dispatch live 8x4 tile emissive light extractor into worldLightBuf[32..63] once per frame on Eye 0
        if (in.eye == 0) {
            D3D12_RESOURCE_BARRIER lbToUav = trans(worldLightBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmdList->ResourceBarrier(1, &lbToUav);
            cmdList->SetComputeRootSignature(rsExtract);
            cmdList->SetPipelineState(psoExtract);
            cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
            cmdList->SetComputeRootDescriptorTable(1, gpuHandle(0));
            cmdList->SetComputeRootDescriptorTable(2, gpuHandle(5));
            cmdList->Dispatch(8, 4, 1);
            D3D12_RESOURCE_BARRIER lbToSrv = trans(worldLightBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmdList->ResourceBarrier(1, &lbToSrv);
        }

        // Build newly uploaded static prototype BLASes (PREFER_FAST_TRACE)
        for (const auto& j : protoJobs) {
            D3D12_RAYTRACING_GEOMETRY_DESC pgd{};
            pgd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            pgd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            pgd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            pgd.Triangles.VertexCount = j.vtxCount;
            pgd.Triangles.VertexBuffer.StartAddress = worldVertsBuf->GetGPUVirtualAddress() + UINT64(j.vtxOffset) * sizeof(VRRtxWorldVert);
            pgd.Triangles.VertexBuffer.StrideInBytes = sizeof(VRRtxWorldVert);
            pgd.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            pgd.Triangles.IndexCount = j.idxCount;
            pgd.Triangles.IndexBuffer = worldIndicesBuf->GetGPUVirtualAddress() + UINT64(j.idxOffset) * sizeof(uint32_t);

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC pb{};
            pb.DestAccelerationStructureData = protoBlas[j.protoId]->GetGPUVirtualAddress();
            pb.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
            pb.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            pb.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            pb.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            pb.Inputs.NumDescs = 1;
            pb.Inputs.pGeometryDescs = &pgd;
            cmdList->BuildRaytracingAccelerationStructure(&pb, 0, nullptr);

            D3D12_RESOURCE_BARRIER bb[2] = { uavBar(protoBlas[j.protoId]), uavBar(scratchBuf) };
            cmdList->ResourceBarrier(2, bb);
        }

        // Rebuild live skinned dynamic car BLAS (PREFER_FAST_BUILD)
        if (updateDynCar) {
            D3D12_RAYTRACING_GEOMETRY_DESC dgd{};
            dgd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            dgd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            dgd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            dgd.Triangles.VertexCount = static_cast<UINT>(tmpDynVerts.size());
            dgd.Triangles.VertexBuffer.StartAddress = dynVertsBuf->GetGPUVirtualAddress();
            dgd.Triangles.VertexBuffer.StrideInBytes = sizeof(VRRtxWorldVert);
            dgd.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
            dgd.Triangles.IndexCount = static_cast<UINT>(tmpDynIndices.size());
            dgd.Triangles.IndexBuffer = dynIndicesBuf->GetGPUVirtualAddress();

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC db{};
            db.DestAccelerationStructureData = dynBlasBuf->GetGPUVirtualAddress();
            db.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
            db.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            db.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            db.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            db.Inputs.NumDescs = 1;
            db.Inputs.pGeometryDescs = &dgd;
            cmdList->BuildRaytracingAccelerationStructure(&db, 0, nullptr);

            D3D12_RESOURCE_BARRIER bb[2] = { uavBar(dynBlasBuf), uavBar(scratchBuf) };
            cmdList->ResourceBarrier(2, bb);
        }

        // On Eye 0: optional Slot 0 fallback G-Buffer BLAS only when real3d < 8 instances (CS_DxrExtractLights skipped!)
        UINT tlasInstCount = 0;
        if (buildTlas) {
            if (buildFallbackGbuf) {
                cmdList->SetComputeRootSignature(rsBuild);
                cmdList->SetPipelineState(psoBuild);
                cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
                cmdList->SetComputeRootDescriptorTable(1, gpuHandle(0));
                cmdList->SetComputeRootDescriptorTable(2, gpuHandle(2));
                cmdList->Dispatch((meshW + 7u) / 8u, (meshH + 7u) / 8u, 1);

                D3D12_RESOURCE_BARRIER preBlas[3] = {
                    trans(allPos, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    trans(allAttr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    trans(allIndices, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                };
                cmdList->ResourceBarrier(3, preBlas);

                D3D12_RAYTRACING_GEOMETRY_DESC gDesc{};
                gDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                gDesc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                gDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                gDesc.Triangles.VertexCount = meshW * meshH;
                gDesc.Triangles.VertexBuffer.StartAddress = allPos->GetGPUVirtualAddress();
                gDesc.Triangles.VertexBuffer.StrideInBytes = 12;
                gDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                gDesc.Triangles.IndexCount = (meshW - 1u) * (meshH - 1u) * 6u;
                gDesc.Triangles.IndexBuffer = allIndices->GetGPUVirtualAddress();

                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild{};
                blasBuild.DestAccelerationStructureData = blasBuf[0]->GetGPUVirtualAddress();
                blasBuild.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
                blasBuild.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                blasBuild.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
                blasBuild.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                blasBuild.Inputs.NumDescs = 1;
                blasBuild.Inputs.pGeometryDescs = &gDesc;
                cmdList->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);

                D3D12_RESOURCE_BARRIER bBlas[2] = { uavBar(blasBuf[0]), uavBar(scratchBuf) };
                cmdList->ResourceBarrier(2, bBlas);
            } else {
                D3D12_RESOURCE_BARRIER readBars[2] = {
                    trans(allAttr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    trans(allIndices, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                };
                cmdList->ResourceBarrier(2, readBars);
            }

            // Populate unified 360-degree TLAS (mask 0x01 = Real 3D World + live car; mask 0x02 = Slot 0 fallback)
            auto* insts = reinterpret_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instMapped[slot]);
            for (const auto& si : tmpClosestInsts) {
                if (tlasInstCount >= kMaxTlasInstances - 2u) break;
                if (si.protoId >= kMaxStaticProtos || !protoBlas[si.protoId]) continue;
                D3D12_RAYTRACING_INSTANCE_DESC& id = insts[tlasInstCount++];
                std::memcpy(id.Transform, si.mat, sizeof(id.Transform));
                id.InstanceID = 0x10000u + si.protoId;
                id.InstanceMask = ((si.flags & 8u) != 0u) ? 0x08u : 0x01u;
                id.InstanceContributionToHitGroupIndex = 0u;
                id.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                id.AccelerationStructure = protoBlas[si.protoId]->GetGPUVirtualAddress();
            }
            if (dynHasGeometry && dynBlasBuf) {
                D3D12_RAYTRACING_INSTANCE_DESC& id = insts[tlasInstCount++];
                std::memset(&id, 0, sizeof(id));
                id.Transform[0][0] = 1.0f;
                id.Transform[1][1] = 1.0f;
                id.Transform[2][2] = 1.0f;
                id.InstanceID = 0x20000u;
                id.InstanceMask = 0x04u;
                id.InstanceContributionToHitGroupIndex = 0u;
                id.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                id.AccelerationStructure = dynBlasBuf->GetGPUVirtualAddress();
            }
            if (buildFallbackGbuf) {
                D3D12_RAYTRACING_INSTANCE_DESC& id = insts[tlasInstCount++];
                std::memset(&id, 0, sizeof(id));
                id.Transform[0][0] = 1.0f;
                id.Transform[1][1] = 1.0f;
                id.Transform[2][2] = 1.0f;
                id.InstanceID = 0u;
                id.InstanceMask = 0x02u;
                id.InstanceContributionToHitGroupIndex = 0u;
                id.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
                id.AccelerationStructure = blasBuf[0]->GetGPUVirtualAddress();
            }

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
            tlasBuild.DestAccelerationStructureData = tlasBuf->GetGPUVirtualAddress();
            tlasBuild.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
            tlasBuild.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            tlasBuild.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
            tlasBuild.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            tlasBuild.Inputs.NumDescs = tlasInstCount;
            tlasBuild.Inputs.InstanceDescs = instUpload[slot]->GetGPUVirtualAddress();
            cmdList->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);

            D3D12_RESOURCE_BARRIER bTlas = uavBar(tlasBuf);
            cmdList->ResourceBarrier(1, &bTlas);
            validBlasMask = 1u;
        } else {
            D3D12_RESOURCE_BARRIER readBars[2] = {
                trans(allAttr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                trans(allIndices, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            };
            cmdList->ResourceBarrier(2, readBars);
        }

        // 4. Hardware DXR Tier 1.1 Inline RayQuery Dispatch
        cmdList->SetComputeRootSignature(rsTrace);
        cmdList->SetPipelineState(psoTrace);
        cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
        cmdList->SetComputeRootShaderResourceView(1, tlasBuf->GetGPUVirtualAddress());
        cmdList->SetComputeRootDescriptorTable(2, gpuHandle(6));
        cmdList->SetComputeRootDescriptorTable(3, gpuHandle(18));
        cmdList->Dispatch((in.halfW + 7u) / 8u, (in.halfH + 7u) / 8u, 1);

        // 4b. Dedicated High-Res Deterministic-Mirror + GGX Reflection Dispatch (Medium/High)
        if (doHiRefl) {
            cmdList->SetComputeRootSignature(rsTraceRefl);
            cmdList->SetPipelineState(psoTraceRefl);
            cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
            cmdList->SetComputeRootShaderResourceView(1, tlasBuf->GetGPUVirtualAddress());
            cmdList->SetComputeRootDescriptorTable(2, gpuHandle(21));
            cmdList->SetComputeRootDescriptorTable(3, gpuHandle(33));
            cmdList->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);
        }

        // Restore resource states (shared textures MUST return to COMMON before D3D12 Signal!)
        D3D12_RESOURCE_BARRIER exitBars[14];
        UINT nExit = 0;
        exitBars[nExit++] = trans(s12Nd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12Col, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12Mat, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12Sky360, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12GiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12ReflOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        exitBars[nExit++] = trans(s12HeadVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (doHiRefl) {
            exitBars[nExit++] = trans(s12NdRefl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            exitBars[nExit++] = trans(s12ColRefl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            exitBars[nExit++] = trans(s12MatRefl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            exitBars[nExit++] = trans(s12ReflHiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        }
        if (buildFallbackGbuf) {
            exitBars[nExit++] = trans(allPos, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        exitBars[nExit++] = trans(allAttr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        exitBars[nExit++] = trans(allIndices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmdList->ResourceBarrier(nExit, exitBars);

        if (FAILED(cmdList->Close())) return false;

        // GPU-side Fence Handshake (zero CPU stall!)
        if (FAILED(d12Queue->Wait(d12Fence, d11Val))) return false;
        ID3D12CommandList* lists[1] = { cmdList };
        d12Queue->ExecuteCommandLists(1, lists);
        const UINT64 d12Val = ++fenceVal;
        if (FAILED(d12Queue->Signal(d12Fence, d12Val))) return false;
        slotFence[slot] = d12Val;
        if (FAILED(d11Ctx4->Wait(d11Fence, d12Val))) return false;

        outGiRawSrv = s11GiSrv;
        outReflRawSrv = s11ReflSrv;
        outVisRawSrv = s11HeadVisSrv;
        outReflHiRawSrv = doHiRefl ? s11ReflHiSrv : nullptr;
        const VRRtxSceneStats scStats = VRRtxScene::GetStats();
        outStaticInstCount = static_cast<int>(tmpClosestInsts.size());
        outDynTriCountK = static_cast<int>(dynTriCount / 1000u);
        outBlasCount = static_cast<int>(scStats.readyProtoCount + (dynHasGeometry ? 1u : 0u));
        outTriCountK = outReal3dActive
                           ? static_cast<int>(scStats.staticTriCountK + (dynTriCount / 1000u))
                           : static_cast<int>((uint64_t(meshW - 1u) * (meshH - 1u) * 2ull) / 1000ull);
        return true;
    }

    bool run(const VRRtxFrameInput& in) {
        const VRRtxSettings s = ReadSettings();
        if (s.mode == 0) {
            if (curHalfW > 0 || curReflW > 0 || voxReady) {
                releaseTargets();
                releaseVoxel();
            }
            return false;
        }
        if (!in.device || !in.ctx || !in.hdrIn || !in.hdrOutRtv ||
            !in.ndHalf || !in.colHalf || !in.frameConstants ||
            in.fullW < 64 || in.fullH < 64 || in.halfW < 32 || in.halfH < 32) {
            return false;
        }
        if (in.eye == 1) {
            hasSeenEye1 = true;
        }
        ++runSeq;
        if (in.eye == 1) {
            lastEye1Seq = runSeq;
        }
        const bool isDualEyeVr = (in.eye == 1) ||
                                 (hasSeenEye1 && (runSeq - lastEye1Seq) <= 6ull);
        if (in.eye == 0) {
            eye0FrameSync = in.frameIndex;
            hasEye0FrameSync = true;
        }
        const uint32_t syncFrameIndex = (in.eye == 1 && hasEye0FrameSync) ? eye0FrameSync : in.frameIndex;

        // Compute dedicated RTX trace/denoise resolution (scaled for dual-eye VR vs flat 1-eye)
        const UINT maxRtxW = isDualEyeVr
            ? ((s.quality == 0) ? 480u : ((s.quality == 1) ? 640u : 800u))
            : ((s.quality == 0) ? 576u : ((s.quality == 1) ? 768u : 960u));
        UINT rtxW = in.halfW;
        UINT rtxH = in.halfH;
        if (rtxW > maxRtxW) {
            rtxW = maxRtxW;
            rtxH = (std::max)(64u, static_cast<UINT>(std::lround(double(in.halfH) * double(maxRtxW) / double(in.halfW))));
            rtxW = (rtxW + 7u) & ~7u;
            rtxH = (rtxH + 7u) & ~7u;
        }
        if (!ensureBase(in.device) || !ensureHalfTargets(rtxW, rtxH)) return false;

        VRRtxFrameInput rtxIn = in;
        rtxIn.frameIndex = syncFrameIndex;
        rtxIn.halfW = rtxW;
        rtxIn.halfH = rtxH;
        rtxIn.ndHalf = ndRtx.srv;

        const int eye = (in.eye == 1) ? 1 : 0;
        if (eye == 0) {
            if (in.carValid) {
                if (hasPrevCarPos) {
                    const float dx = in.carPos[0] - prevCarPos[0];
                    const float dy = in.carPos[1] - prevCarPos[1];
                    const float dz = in.carPos[2] - prevCarPos[2];
                    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const float rawMove = std::clamp((dist - 0.006f) / 0.28f, 0.0f, 1.0f);
                    carMoveFactor = (std::max)(rawMove, carMoveFactor * 0.65f);
                } else {
                    carMoveFactor = 0.0f;
                }
                prevCarPos[0] = in.carPos[0];
                prevCarPos[1] = in.carPos[1];
                prevCarPos[2] = in.carPos[2];
                hasPrevCarPos = true;
            } else {
                hasPrevCarPos = false;
                carMoveFactor = 0.0f;
            }
        }
        const float voxelSize = (std::max)(s.maxRange / 48.0f, 0.75f);
        const float snapUnit = voxelSize * 4.0f; // snap to multiples of 4 voxels so all 3 toroidal mips align!
        const float* fc = in.frameConstants;
        const float camEye[3] = { fc[3 * 4 + 3], fc[4 * 4 + 3], fc[5 * 4 + 3] };
        const float curOrigin[3] = {
            std::floor(camEye[0] / snapUnit) * 4.0f,
            std::floor(camEye[1] / snapUnit) * 4.0f,
            std::floor(camEye[2] / snapUnit) * 4.0f
        };

        ID3D11DeviceContext* ctx = in.ctx;
        ID3D11RenderTargetView* noRtv = nullptr;
        ID3D11ShaderResourceView* noPs[13] = {};
        ctx->OMSetRenderTargets(1, &noRtv, nullptr);
        ctx->PSSetShaderResources(0, 13, noPs);

        const UINT flags = (in.albedo ? 1u : 0u) | (in.specular ? 2u : 0u) | (in.motion ? 4u : 0u) | (in.engineLights ? 8u : 0u);
        ID3D11SamplerState* dSamps[3] = { sLinearWrap, sLinearClamp, sPointClamp };

        // Dedicated reflection resolution scaled for dual-eye VR vs flat (and immediately freed when Low!)
        UINT reflW = rtxW;
        UINT reflH = rtxH;
        const bool wantHiRefl = (s.reflectQuality >= 1);
        if (!wantHiRefl && (curReflW > 0 || sharedReflW > 0)) {
            releaseReflTargets();
        }
        if (wantHiRefl) {
            const UINT maxReflW = isDualEyeVr
                ? ((s.reflectQuality == 1) ? 960u : 1280u)
                : ((s.reflectQuality == 1) ? 1280u : 1920u);
            if (in.fullW <= maxReflW) {
                reflW = in.fullW;
                reflH = in.fullH;
            } else {
                reflW = maxReflW;
                reflH = (std::max)(64u, static_cast<UINT>(std::lround(double(in.fullH) * double(maxReflW) / double(in.fullW))));
                reflW = (std::min)(in.fullW, (reflW + 7u) & ~7u);
                reflH = (std::min)(in.fullH, (reflH + 7u) & ~7u);
            }
        }

        // 1. Downsample post-kLighting linear HDR + decoded PBR material + point-sampled normal/depth to rtxW x rtxH
        {
            RtxVoxelCBData downCb{};
            fillVoxelCB(downCb, rtxIn, s, voxelSize, curOrigin, false, rtxW, rtxH, 1, flags);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &downCb, 0, 0);
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetSamplers(0, 3, dSamps);
            ctx->CSSetShader(csDownsampleLit, nullptr, 0);
            ID3D11ShaderResourceView* downSrvs[5] = { in.hdrIn, in.specular, in.ndHalf, in.engineLights, in.albedo };
            ID3D11UnorderedAccessView* downUavs[3] = { litHalf.uav, matHalf.uav, ndRtx.uav };
            ctx->CSSetShaderResources(0, 5, downSrvs);
            ctx->CSSetUnorderedAccessViews(0, 3, downUavs, nullptr);
            ctx->Dispatch((rtxW + 7u) / 8u, (rtxH + 7u) / 8u, 1);
            unbindCompute(ctx);
        }

        // 1b. Prepare high-res reflection inputs (full-res depth/normal + color + material) when Medium/High
        bool useHiRefl = wantHiRefl && ensureReflTargets(reflW, reflH);
        if (useHiRefl) {
            RtxVoxelCBData prepCb{};
            fillVoxelCB(prepCb, rtxIn, s, voxelSize, curOrigin, false, reflW, reflH, 1, flags);
            prepCb.reflScreen[0] = static_cast<float>(reflW);
            prepCb.reflScreen[1] = static_cast<float>(reflH);
            prepCb.reflScreen[2] = 1.0f / static_cast<float>(reflW);
            prepCb.reflScreen[3] = 1.0f / static_cast<float>(reflH);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &prepCb, 0, 0);
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetSamplers(0, 3, dSamps);
            ctx->CSSetShader(csPrepRefl, nullptr, 0);
            ID3D11ShaderResourceView* pSrvs[6] = { in.hdrIn, in.specular, ndRtx.srv, in.albedo, in.depth, in.normal };
            ID3D11UnorderedAccessView* pUavs[3] = { ndRefl.uav, matRefl.uav, colRefl.uav };
            ctx->CSSetShaderResources(0, 6, pSrvs);
            ctx->CSSetUnorderedAccessViews(0, 3, pUavs, nullptr);
            ctx->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);
            unbindCompute(ctx);
        }

        ID3D11ShaderResourceView* giRawSrv = nullptr;
        ID3D11ShaderResourceView* reflRawSrv = nullptr;
        ID3D11ShaderResourceView* visRawSrv = nullptr;
        ID3D11ShaderResourceView* reflHiRawSrv = nullptr;
        int activeMode = 0;
        int blasCount = 0;
        int triCountK = 0;
        bool real3dActive = false;
        int staticInstCount = 0;
        int dynTriCountK = 0;

        if (s.mode == 2) {
            if (runDxrMode(rtxIn, s, useHiRefl, reflW, reflH, giRawSrv, reflRawSrv, visRawSrv, reflHiRawSrv,
                           blasCount, triCountK, real3dActive, staticInstCount, dynTriCountK)) {
                activeMode = 2;
                if (voxReady) releaseVoxel();
            }
        }
        if (activeMode == 0) {
            VRRtxSettings voxS = s;
            voxS.mode = 1;
            if (!runVoxelMode(rtxIn, voxS, voxelSize, curOrigin, useHiRefl, reflW, reflH,
                              giRawSrv, reflRawSrv, visRawSrv, reflHiRawSrv)) {
                UpdateStatusFields(s.mode, 0, dxrSupported, dxrReady, voxReady, 0, 0, gpuName, "Init failed");
                return false;
            }
            activeMode = 1;
            if (dxrReady) releaseDxr(false);
        }
        const bool hiReflActive = (useHiRefl && reflHiRawSrv != nullptr);
        const UINT cfgKey = (UINT(activeMode) << 24) ^ (UINT(s.quality) << 20) ^ (UINT(s.reflectQuality) << 16) ^
                            (isDualEyeVr ? 0x8000u : 0u) ^ (rtxW & 0x3FFFu) ^ ((hiReflActive ? reflW : 0u) << 8);
        if (eye == 0 && cfgKey != loggedCfgKey) {
            loggedCfgKey = cfgKey;
            LOG("RTX Config: mode=%d qual=%d reflQ=%d vr2Eye=%d full=%ux%u rtx=%ux%u refl=%ux%u hiRefl=%d",
                activeMode, s.quality, s.reflectQuality, isDualEyeVr ? 1 : 0,
                in.fullW, in.fullH, rtxW, rtxH, reflW, reflH, hiReflActive ? 1 : 0);
        }

        // One-time 16x16 center readback self-test on eye 0 (wait until live car visible or 150 frames, or autotest forced)
        if (eye == 0) {
            const bool forceSelfTest = g_forceSelfTestLog.exchange(false, std::memory_order_acq_rel);
            const UINT stReflW = hiReflActive ? reflW : rtxW;
            const UINT stReflH = hiReflActive ? reflH : rtxH;
            ID3D11ShaderResourceView* stReflSrv = hiReflActive ? reflHiRawSrv : reflRawSrv;
            if (forceSelfTest) {
                runSelfTest(ctx, activeMode, rtxW, rtxH, rtxIn.ndHalf, litHalf.tex, in.specular, in.carValid, in.frameConstants, giRawSrv, stReflW, stReflH, stReflSrv);
                diagLogged = true;
            } else if (diagLastMode != activeMode) {
                diagLastMode = activeMode;
                diagFramesInMode = 0;
                diagLogged = false;
            } else if (!diagLogged && (++diagFramesInMode >= 150 || (diagFramesInMode >= 45 && in.carValid))) {
                runSelfTest(ctx, activeMode, rtxW, rtxH, rtxIn.ndHalf, litHalf.tex, in.specular, in.carValid, in.frameConstants, giRawSrv, stReflW, stReflH, stReflSrv);
                diagLogged = true;
            }
        }

        // 2. SVGF Stage 1: statistical firefly clamp + per-eye geometric temporal accumulation + NRD visibility anti-trail
        const int prevH = histIdx[eye];
        const int nextH = 1 - prevH;
        const bool tValid = histValid[eye] && prevNdValid[eye] && in.temporalValid;

        RtxVoxelCBData cb{};
        VRRtxSettings effS = s;
        effS.mode = activeMode;
        fillVoxelCB(cb, rtxIn, effS, voxelSize, curOrigin, tValid, rtxW, rtxH, 1, flags);
        cb.proj2AndRefl[3] = hiReflActive ? static_cast<float>(std::clamp(s.reflectQuality, 1, 2)) : 0.0f;
        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);

        ctx->OMSetRenderTargets(1, &noRtv, nullptr);
        ctx->PSSetShaderResources(0, 10, noPs);

        ID3D11ShaderResourceView* dSrvs[10] = {
            giRawSrv, reflRawSrv, giHist[eye][prevH].srv, reflHist[eye][prevH].srv,
            rtxIn.ndHalf, in.motion, prevNdHalf[eye].srv, matHalf.srv,
            visRawSrv, visHist[eye][prevH].srv
        };
        ID3D11UnorderedAccessView* dUavs[3] = { giHist[eye][nextH].uav, reflHist[eye][nextH].uav, visHist[eye][nextH].uav };
        ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
        ctx->CSSetSamplers(0, 3, dSamps);
        ctx->CSSetShader(csDenoise, nullptr, 0);
        ctx->CSSetShaderResources(0, 10, dSrvs);
        ctx->CSSetUnorderedAccessViews(0, 3, dUavs, nullptr);
        ctx->Dispatch((rtxW + 7u) / 8u, (rtxH + 7u) / 8u, 1);
        unbindCompute(ctx);

        histIdx[eye] = nextH;
        histValid[eye] = true;

        // 3. SVGF Stage 2: edge-preserving Reinhard À-Trous filter (2 passes Perf, 3 passes Balanced/High)
        auto runAtrous = [&](int stepSize, ID3D11ShaderResourceView* giIn, ID3D11ShaderResourceView* rfIn,
                             ID3D11ShaderResourceView* visIn,
                             ID3D11UnorderedAccessView* giOut, ID3D11UnorderedAccessView* rfOut,
                             ID3D11UnorderedAccessView* visOut) {
            cb.mipParams[0] = static_cast<float>(stepSize);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
            ID3D11ShaderResourceView* aSrvs[5] = { giIn, rfIn, rtxIn.ndHalf, matHalf.srv, visIn };
            ID3D11UnorderedAccessView* aUavs[3] = { giOut, rfOut, visOut };
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetShader(csAtrous, nullptr, 0);
            ctx->CSSetShaderResources(0, 5, aSrvs);
            ctx->CSSetUnorderedAccessViews(0, 3, aUavs, nullptr);
            ctx->Dispatch((rtxW + 7u) / 8u, (rtxH + 7u) / 8u, 1);
            unbindCompute(ctx);
        };
        runAtrous(1, giHist[eye][nextH].srv, reflHist[eye][nextH].srv, visHist[eye][nextH].srv,
                  giPing[0].uav, reflPing[0].uav, visPing[0].uav);
        runAtrous(2, giPing[0].srv, reflPing[0].srv, visPing[0].srv,
                  giPing[1].uav, reflPing[1].uav, visPing[1].uav);
        ID3D11ShaderResourceView* giFinalSrv = giPing[1].srv;
        ID3D11ShaderResourceView* reflFinalSrv = reflPing[1].srv;
        ID3D11ShaderResourceView* visFinalSrv = visPing[1].srv;
        if (s.quality >= 1) {
            runAtrous(4, giPing[1].srv, reflPing[1].srv, visPing[1].srv,
                      giPing[0].uav, reflPing[0].uav, visPing[0].uav);
            giFinalSrv = giPing[0].srv;
            reflFinalSrv = reflPing[0].srv;
            visFinalSrv = visPing[0].srv;
        }

        if (in.outHeadlightVisSrv) {
            *in.outHeadlightVisSrv = in.headlightsValid ? visFinalSrv : nullptr;
        }

        // 3b. Dedicated High-Res Reflection Denoiser (zero spatial blur for rough < 0.14!) + 2-pass À-Trous
        if (hiReflActive) {
            const int prevR = reflHistIdx[eye];
            const int nextR = 1 - prevR;
            const bool tValidR = reflHistValid[eye] && prevNdReflValid[eye] && in.temporalValid;
            RtxVoxelCBData rCb{};
            fillVoxelCB(rCb, rtxIn, effS, voxelSize, curOrigin, tValidR, reflW, reflH, 1, flags);
            rCb.reflScreen[0] = static_cast<float>(reflW);
            rCb.reflScreen[1] = static_cast<float>(reflH);
            rCb.reflScreen[2] = 1.0f / static_cast<float>(reflW);
            rCb.reflScreen[3] = 1.0f / static_cast<float>(reflH);
            ctx->UpdateSubresource(cbVoxel, 0, nullptr, &rCb, 0, 0);

            ID3D11ShaderResourceView* rdSrvs[6] = {
                reflHiRawSrv, reflHiHist[eye][prevR].srv, ndRefl.srv, in.motion, prevNdRefl[eye].srv, matRefl.srv
            };
            ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
            ctx->CSSetSamplers(0, 3, dSamps);
            ctx->CSSetShader(csDenoiseRefl, nullptr, 0);
            ctx->CSSetShaderResources(0, 6, rdSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, &reflHiHist[eye][nextR].uav, nullptr);
            ctx->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);
            unbindCompute(ctx);

            reflHistIdx[eye] = nextR;
            reflHistValid[eye] = true;

            auto runReflAtrous = [&](int stepSize, ID3D11ShaderResourceView* rfIn, ID3D11UnorderedAccessView* rfOut) {
                rCb.mipParams[0] = static_cast<float>(stepSize);
                ctx->UpdateSubresource(cbVoxel, 0, nullptr, &rCb, 0, 0);
                ID3D11ShaderResourceView* raSrvs[3] = { rfIn, ndRefl.srv, matRefl.srv };
                ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
                ctx->CSSetShader(csAtrousRefl, nullptr, 0);
                ctx->CSSetShaderResources(0, 3, raSrvs);
                ctx->CSSetUnorderedAccessViews(0, 1, &rfOut, nullptr);
                ctx->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);
                unbindCompute(ctx);
            };
            runReflAtrous(1, reflHiHist[eye][nextR].srv, reflHiPing[0].uav);
            if (s.reflectQuality >= 2) {
                runReflAtrous(2, reflHiPing[0].srv, reflHiPing[1].uav);
                reflFinalSrv = reflHiPing[1].srv;
            } else {
                reflFinalSrv = reflHiPing[0].srv;
            }
        }

        // 4. Shared fullscreen HDR pure-PBR composite with 4-tap joint bilateral upsample -> in.hdrOutRtv
        cb.mipParams[0] = static_cast<float>(rtxW);
        cb.mipParams[1] = std::clamp(in.waterClarity, 0.0f, 1.0f);
        cb.mipParams[3] = static_cast<float>(flags | (in.waterFog ? 16u : 0u));
        if (hiReflActive) {
            cb.reflScreen[0] = static_cast<float>(reflW);
            cb.reflScreen[1] = static_cast<float>(reflH);
            cb.reflScreen[2] = 1.0f / static_cast<float>(reflW);
            cb.reflScreen[3] = 1.0f / static_cast<float>(reflH);
        } else {
            cb.reflScreen[0] = static_cast<float>(rtxW);
            cb.reflScreen[1] = static_cast<float>(rtxH);
            cb.reflScreen[2] = 1.0f / static_cast<float>(rtxW);
            cb.reflScreen[3] = 1.0f / static_cast<float>(rtxH);
        }
        const float bhStrength = computeBlackHoleStrength(fc);
        const float fogDensity = (fc[12 * 4 + 0] * 0.0009f + fc[39 * 4 + 0] * 0.005f) * fc[41 * 4 + 3];
        const float fogFalloff = (std::max)(fc[12 * 4 + 1] * 0.012f, 1e-4f);
        cb.worldFlags[0] = bhStrength;
        cb.worldFlags[1] = fogDensity;
        cb.worldFlags[2] = fogFalloff;
        cb.worldFlags[3] = in.lightMask ? 1.0f : 0.0f;
        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &cb, 0, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vsFull, nullptr, 0);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ctx->HSSetShader(nullptr, nullptr, 0);
        ctx->DSSetShader(nullptr, nullptr, 0);
        ctx->RSSetState(rs);
        ctx->RSSetScissorRects(0, nullptr);
        D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(in.fullW), static_cast<float>(in.fullH), 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        const float bf[4] = {};
        ctx->OMSetBlendState(bs, bf, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(dss, 0);
        ctx->OMSetRenderTargets(1, &in.hdrOutRtv, nullptr);

        ID3D11SamplerState* pSamps[3] = { sLinearWrap, sLinearClamp, sPointClamp };
        ctx->PSSetSamplers(0, 3, pSamps);
        ctx->PSSetConstantBuffers(0, 1, &cbVoxel);
        ID3D11ShaderResourceView* cSrvs[13] = {
            in.hdrIn, giFinalSrv, reflFinalSrv, in.ndHalf, in.albedo, in.specular, ndRtx.srv,
            visFinalSrv, in.lightMask, in.depth, in.normal, hiReflActive ? ndRefl.srv : ndRtx.srv,
            in.waterFog
        };
        ctx->PSSetShaderResources(0, 13, cSrvs);
        ctx->PSSetShader(psComposite, nullptr, 0);
        ctx->Draw(3, 0);

        ctx->PSSetShaderResources(0, 13, noPs);
        ctx->OMSetRenderTargets(1, &noRtv, nullptr);

        // Save exact current-frame RTX-res (and high-res refl) normal/depth for next frame's disocclusion check
        ctx->CopyResource(prevNdHalf[eye].tex, ndRtx.tex);
        prevNdValid[eye] = true;
        if (hiReflActive) {
            ctx->CopyResource(prevNdRefl[eye].tex, ndRefl.tex);
            prevNdReflValid[eye] = true;
        }

        char reflTag[32] = {};
        if (hiReflActive) {
            snprintf(reflTag, sizeof(reflTag), " + R%ux%u", reflW, reflH);
        }
        char stBuf[128] = {};
        const VRRtxSceneStats ss = VRRtxScene::GetStats();
        if (activeMode == 2) {
            if (real3dActive) {
                snprintf(stBuf, sizeof(stBuf), "DXR %ux%u%s | %d inst | %uL %uE",
                         rtxW, rtxH, reflTag, staticInstCount, lastLightCount, ss.staticEmitterCount);
            } else {
                snprintf(stBuf, sizeof(stBuf), "DXR %ux%u%s (warmup) | %uL",
                         rtxW, rtxH, reflTag, lastLightCount);
            }
        } else if (s.mode == 2) {
            snprintf(stBuf, sizeof(stBuf), "Voxel %ux%u%s (%uL) [fallback]",
                     rtxW, rtxH, reflTag, lastLightCount);
        } else {
            snprintf(stBuf, sizeof(stBuf), "Voxel %ux%u%s | %u inst | %uL %uE",
                     rtxW, rtxH, reflTag, ss.staticInstanceCount, lastLightCount, ss.staticEmitterCount);
        }
        UpdateStatusFields(s.mode, activeMode, dxrSupported, dxrReady, voxReady, blasCount, triCountK, gpuName, stBuf);
        return true;
    }
};

RtxEngine& GetEngine() {
    static RtxEngine* s_eng = new RtxEngine();
    return *s_eng;
}

} // namespace

namespace VRRtx {

void SetSettings(const VRRtxSettings& s) {
    VRRtxSettings clamped = s;
    clamped.mode = std::clamp(clamped.mode, 0, 2);
    clamped.quality = std::clamp(clamped.quality, 0, 2);
    clamped.reflectQuality = std::clamp(clamped.reflectQuality, 0, 2);
    clamped.giStrength = std::clamp(clamped.giStrength, 0.0f, 2.0f);
    clamped.reflectStrength = std::clamp(clamped.reflectStrength, 0.0f, 2.0f);
    clamped.shadowStrength = std::clamp(clamped.shadowStrength, 0.0f, 1.5f);
    clamped.maxRange = std::clamp(clamped.maxRange, 24.0f, 128.0f);
    clamped.debugView = std::clamp(clamped.debugView, 0, 5);
    clamped.stylePreset = std::clamp(clamped.stylePreset, 0, 3);
    clamped.clearcoat = std::clamp(clamped.clearcoat, 0.0f, 1.5f);
    clamped.roadSheen = std::clamp(clamped.roadSheen, 0.0f, 1.5f);
    clamped.wetAsphalt = std::clamp(clamped.wetAsphalt, 0.0f, 1.5f);
    clamped.localSpec = std::clamp(clamped.localSpec, 0.0f, 2.0f);
    clamped.foliageGlow = std::clamp(clamped.foliageGlow, 0.0f, 1.5f);
    clamped.atmoGlow = std::clamp(clamped.atmoGlow, 0.0f, 1.5f);

    int prevMode = 0;
    {
        std::lock_guard<std::mutex> lk(g_rtxSettingsMutex);
        prevMode = g_settings.mode;
        g_settings = clamped;
    }
    g_activeModeAtomic.store(clamped.mode, std::memory_order_relaxed);

    if (clamped.mode == 0) {
        if (prevMode != 0) {
            RtxEngine& eng = GetEngine();
            std::lock_guard<std::mutex> lk(eng.mutex);
            eng.releaseTargets();
            eng.releaseVoxel();
        }
        std::lock_guard<std::mutex> lk(g_rtxStatusMutex);
        g_status.requestedMode = 0;
        g_status.activeMode = 0;
        g_status.activeBlasCount = 0;
        g_status.activeTriCountK = 0;
        snprintf(g_status.statusText, sizeof(g_status.statusText), "OFF");
    }
}

bool IsActive() {
    return g_activeModeAtomic.load(std::memory_order_relaxed) != 0;
}

void GetStatus(VRRtxStatus& out) {
    std::lock_guard<std::mutex> lk(g_rtxStatusMutex);
    out = g_status;
}

void ProbeCapabilities(ID3D11Device* dev) {
    if (!dev) return;
    RtxEngine& eng = GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    eng.probeCapabilities(dev);
}

void TriggerSelfTestLog() {
    g_forceSelfTestLog.store(true, std::memory_order_release);
}

bool Run(const VRRtxFrameInput& in) {
    if (!IsActive()) return false;
    RtxEngine& eng = GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    return eng.run(in);
}

void ReleaseInactiveResources() {
    if (ReadSettings().mode != 0) return;
    RtxEngine& eng = GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    if (eng.curHalfW == 0 && eng.curReflW == 0 && !eng.voxReady && !eng.dxrReady) return;
    eng.releaseTargets();
    eng.releaseVoxel();
    if (eng.dxrReady) eng.releaseDxr(false);
    UpdateStatusFields(0, 0, eng.dxrSupported, false, false, 0, 0, eng.gpuName, "OFF");
    LOG("RTX: Freed D3D11/D3D12 VRAM resources (mode=OFF)");
}

void ReleaseTargets() {
    RtxEngine& eng = GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    eng.releaseTargets();
}

void Shutdown(bool processTerminating) {
    if (!processTerminating) {
        RtxEngine& eng = GetEngine();
        std::lock_guard<std::mutex> lk(eng.mutex);
        eng.releaseAll(false);
    }
}

} // namespace VRRtx
