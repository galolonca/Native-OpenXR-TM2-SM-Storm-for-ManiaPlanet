#pragma once

#include "vr_rtx.h"
#include "vr_rtx_scene.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <mutex>
#include <vector>

namespace VRRtxInternal {

template <typename T>
inline void SafeRelease(T*& p) {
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
constexpr UINT kBlasSlots         = 1; // Slot 0 = live fallback G-Buffer only
constexpr UINT kMaxTlasInstances  = VRRtxScene::kMaxTlasInstances;
constexpr UINT kMaxStaticProtos   = VRRtxScene::kMaxStaticProtos;
constexpr UINT64 kWorldUploadCap  = 6ull * 1024ull * 1024ull;
constexpr UINT kFrameSlots        = 4;
constexpr UINT kCbSlice           = 512; // >= max CB size rounded up to 256B alignment
constexpr UINT kDescsPerSlot      = 64;
constexpr UINT kRadCacheX         = 64;
constexpr UINT kRadCacheY         = 32;
constexpr UINT kRadCacheZ         = 64;
constexpr float kRadCacheCellSize = 2.0f;
constexpr UINT kMaxReflTiles      = 65536;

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
    float eye0W2C0[4];
    float eye0W2C1[4];
    float eye0W2C2[4];
    float eye0Proj[4];
    float eye0Flags[4];     // x=eye0ReprojValid, y=skyEnv360Bound, zw=pad
};
static_assert(sizeof(RtxVoxelCBData) == 544, "RtxVoxelCBData size mismatch");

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
    float eye0W2C0[4];
    float eye0W2C1[4];
    float eye0W2C2[4];
    float eye0Proj[4];
    float radCacheOrigin[4]; // xyz=snapped int origin, w=cellSize (2.0f)
    float rtx2Flags[4];      // x=eye0ReprojValid, y=hasAtlas, z=hasRadCache, w=prevCacheValid
};
static_assert(sizeof(DxrCBData) == 448, "DxrCBData size mismatch");
static_assert(sizeof(DxrCBData) <= kCbSlice, "DxrCBData exceeds kCbSlice");

struct Tex2D {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    bool create(ID3D11Device* dev, UINT width, UINT height, DXGI_FORMAT f);
    void release();
};

struct Tex3D {
    ID3D11Texture3D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    UINT w = 0, h = 0, d = 0;

    bool create(ID3D11Device* dev, UINT width, UINT height, UINT depth);
    void release();
};

// Dynamic d3d12.dll function pointers (ZERO static import on d3d12.dll!)
using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_D3D12SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

// =================================================================================
// Shared Engine State
// =================================================================================
struct RtxEngine {
    std::mutex mutex;
    ID3D11Device* d11Dev = nullptr;

    // Shared D3D11 shaders & states (for Downsample + Denoiser + Composite)
    bool baseReady = false;
    bool baseFailed = false;
    ID3D11VertexShader* vsFull = nullptr;
    ID3D11ComputeShader* csDownsampleLit = nullptr;
    ID3D11ComputeShader* csDenoise = nullptr;
    ID3D11ComputeShader* csAtrous = nullptr;
    ID3D11ComputeShader* csPrepRefl = nullptr;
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

    // Voxel 3D clipmap shaders & resources + Real 3D World Surfel Buffer (Non-RT GPUs!)
    ID3D11ComputeShader* csScroll = nullptr;
    ID3D11ComputeShader* csInjectWorld3D = nullptr;
    ID3D11ComputeShader* csInject = nullptr;
    ID3D11ComputeShader* csMipDown = nullptr;
    ID3D11ComputeShader* csConeTrace = nullptr;
    ID3D11ComputeShader* csVoxelTraceRefl = nullptr;
    bool voxShadersReady = false;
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
    Tex2D eye0NdVox;
    Tex2D eye0GiVox;
    Tex2D eye0VisVox;
    int histIdx[2] = {};
    bool histValid[2] = {};
    bool prevNdValid[2] = {};
    bool hasPrevCarPos = false;
    float prevCarPos[3] = {};
    float carMoveFactor = 0.0f;
    bool eye0CamValid = false;
    UINT64 eye0RunSeq = 0;
    float eye0W2C[12] = {};
    float eye0Proj[4] = {};
    UINT eye0W = 0, eye0H = 0;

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

    // Opt-in GPU self-test readback state (triggered via TriggerSelfTestLog or TM2VR_RTX_SELFTEST=1)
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
    ID3D12RootSignature* rsScrollCache = nullptr;
    ID3D12RootSignature* rsInjectCache = nullptr;
    ID3D12RootSignature* rsTrace = nullptr;
    ID3D12RootSignature* rsClassifyRefl = nullptr;
    ID3D12RootSignature* rsTraceRefl = nullptr;
    ID3D12PipelineState* psoExtract = nullptr;
    ID3D12PipelineState* psoBuild = nullptr;
    ID3D12PipelineState* psoScrollCache = nullptr;
    ID3D12PipelineState* psoInjectCache = nullptr;
    ID3D12PipelineState* psoTrace = nullptr;
    ID3D12PipelineState* psoClassifyRefl = nullptr;
    ID3D12PipelineState* psoTraceRefl = nullptr;
    ID3D12CommandSignature* cmdSigDispatch = nullptr;
    ID3D12DescriptorHeap* srvUavHeap = nullptr;
    UINT heapInc = 0;

    // Reflection tile compaction buffers (ExecuteIndirect)
    ID3D12Resource* reflActiveTilesBuf = nullptr;
    ID3D12Resource* reflTileCountBuf = nullptr;
    ID3D12Resource* reflTileCountInit = nullptr;

    // Toroidal 3D World-Space Radiance Cache (64x32x64 RGBA16F x2) for recursive multi-bounce GI
    ID3D12Resource* radCache12[2] = {};
    int radCacheIdx = 0;
    bool radCacheValid = false;
    float prevRadOrigin[3] = {};

    // Fallback 1x1 dummy texture so D3D12 SRV table slots are never null
    ID3D12Resource* dummyTex12 = nullptr;

    // Shared 2048x2048 diffuse texture atlas opened from VRRtxScene NT handle
    ID3D12Resource* s12Atlas = nullptr;
    uint64_t openedAtlasEpoch = 0;

    ID3D12Resource* cbUpload = nullptr;
    UINT8* cbMapped = nullptr;
    ID3D12Resource* instUpload[kFrameSlots] = {};
    UINT8* instMapped[kFrameSlots] = {};

    // Slot 0 = live fallback G-Buffer BLAS + 32 emissive lights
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
    ID3D12Resource* eye0Nd12 = nullptr;
    ID3D12Resource* eye0Gi12 = nullptr;
    ID3D12Resource* eye0Vis12 = nullptr;
    bool eye0DxrSnapValid = false;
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
    ID3D12Resource* eye0NdRefl12 = nullptr;
    ID3D12Resource* eye0ReflHi12 = nullptr;
    bool eye0ReflSnapValid = false;
    UINT eye0ReflW = 0, eye0ReflH = 0;

    // Shared helpers (src/vr_rtx.cpp)
    static float computeBlackHoleStrength(const float* fc);
    static float halfToFloat(uint16_t h);
    void unbindCompute(ID3D11DeviceContext* ctx);
    void fillVoxelCB(RtxVoxelCBData& cb, const VRRtxFrameInput& in, const VRRtxSettings& s,
                     float voxelSize, const float origin[3], bool histValid,
                     UINT dstW, UINT dstH, UINT dstD, UINT flags);
    UINT buildFrameWorldLights(const VRRtxFrameInput& in, const VRRtxSettings& s,
                               const float camPos[3], VRRtxWorldLight* outLights, UINT maxLights);
    bool ensureBase(ID3D11Device* dev);
    bool ensureHalfTargets(UINT hw, UINT hh);
    bool ensureReflTargets(UINT rw, UINT rh);
    void releaseReflTargets();
    void releaseTargets();
    void releaseAll(bool processTerminating);
    void runSelfTest(ID3D11DeviceContext* ctx, int activeMode, UINT halfW, UINT halfH,
                     ID3D11ShaderResourceView* ndHalfSrv, ID3D11Texture2D* litHalfTex,
                     ID3D11ShaderResourceView* specSrv, bool carValid,
                     const float* frameConstants,
                     ID3D11ShaderResourceView* giRawSrv,
                     UINT reflW, UINT reflH, ID3D11ShaderResourceView* reflSrv);
    bool run(const VRRtxFrameInput& in);

    // 3D Voxel GI backend (src/vr_rtx_voxel.cpp)
    bool ensureVoxelShaders();
    void releaseVoxelShaders();
    bool ensureVoxelTargets();
    void releaseVoxel();
    bool runVoxelMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
                      float voxelSize, const float curOrigin[3],
                      bool useHiRefl, UINT reflW, UINT reflH,
                      ID3D11ShaderResourceView*& outGiRawSrv,
                      ID3D11ShaderResourceView*& outReflRawSrv,
                      ID3D11ShaderResourceView*& outVisRawSrv,
                      ID3D11ShaderResourceView*& outReflHiRawSrv);

    // Hardware DXR Tier 1.1 backend (src/vr_rtx_dxr.cpp)
    void waitDxrIdle();
    void releaseSharedReflTargets();
    void releaseSharedTargets();
    void resetDxrWorldProtos();
    void releaseDxr(bool unloadDll);
    void probeCapabilities(ID3D11Device* dev);
    bool initDxr();
    bool ensureSharedTargets(UINT hw, UINT hh, DXGI_FORMAT ndFmt, DXGI_FORMAT colFmt);
    bool ensureSharedReflTargets(UINT rw, UINT rh);
    bool runDxrMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
                    bool useHiRefl, UINT reflW, UINT reflH,
                    ID3D11ShaderResourceView*& outGiRawSrv,
                    ID3D11ShaderResourceView*& outReflRawSrv,
                    ID3D11ShaderResourceView*& outVisRawSrv,
                    ID3D11ShaderResourceView*& outReflHiRawSrv,
                    int& outBlasCount, int& outTriCountK, bool& outReal3dActive,
                    int& outStaticInstCount, int& outDynTriCountK);
};

VRRtxSettings ReadSettings();
void UpdateStatusFields(int reqMode, int actMode, bool dxrSup, bool dxrInit, bool voxInit,
                        int blasCount, int triCountK, const char* gpuName, const char* text);
void SetDxrProbeStatus(bool hasDxr, const char* gpuName);
bool ConsumeForceSelfTestLog();
RtxEngine& GetEngine();

} // namespace VRRtxInternal
