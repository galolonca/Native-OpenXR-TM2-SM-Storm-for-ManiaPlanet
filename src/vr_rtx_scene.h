#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <vector>

// Real 3D World Scene Core for Stage 1+ (Hardware DXR Tier 1.1 + Non-RT 3D Voxel GI).
// Captures ManiaPlanet static instanced map meshes (direct ObjectV + t119 quaternion instancing
// + ZOnly PSSM shadow cascades) and live 45-bone skinned dynamic cars asynchronously with ZERO GPU
// stalls and ZERO overhead while VRRtx::IsActive() is false.

struct alignas(16) VRRtxWorldVert {
    float pos[3];
    float u;
    float nrm[3];
    float v;
};
static_assert(sizeof(VRRtxWorldVert) == 32, "VRRtxWorldVert size mismatch");

struct alignas(16) VRRtxWorldGeoDesc {
    uint32_t vtxOffset;
    uint32_t idxOffset;
    uint32_t flags;      // bit0=ready, bit1=dynamic, bit2=hasRealAlbedo, bit3=alphaCutout, bit4=hasAtlasTile
    uint32_t atlasTile;
    float    baseAlbedo[4];
};
static_assert(sizeof(VRRtxWorldGeoDesc) == 32, "VRRtxWorldGeoDesc size mismatch");

struct alignas(16) VRRtxWorldSurfel {
    float posAndRadius[4];
    float nrmAndFlags[4];       // xyz=world normal, w=flags (1.0=dynamic car, 0.0=static)
    float albedoAndEmissive[4]; // rgb=linear albedo, w=emissive boost
};
static_assert(sizeof(VRRtxWorldSurfel) == 48, "VRRtxWorldSurfel size mismatch");

struct alignas(16) VRRtxWorldLight {
    float posAndRadius[4];   // xyz = world position, w = emitter radius (m)
    float colorAndRange[4];  // rgb = linear HDR radiance * power, w = max influence range (m)
    float dirAndCosCone[4];  // xyz = world spotlight dir, w = cosOuter (<= -1.5f means omnidirectional point light)
};
static_assert(sizeof(VRRtxWorldLight) == 48, "VRRtxWorldLight size mismatch");

struct VRRtxStaticInstance {
    uint32_t protoId = 0;
    uint32_t flags = 0; // bit3=alphaCutout
    float    mat[3][4] = {};
    float    center[3] = {};
    float    radius = 0.0f;
};

struct VRRtxProtoUploadItem {
    uint32_t protoId = 0;
    uint32_t flags = 0;
    uint32_t atlasTile = 0;
    float    baseAlbedo[4] = { 0.45f, 0.45f, 0.45f, 1.0f };
    std::vector<VRRtxWorldVert> verts;
    std::vector<uint32_t>       indices;
};

struct VRRtxSceneStats {
    uint32_t protoCount = 0;
    uint32_t readyProtoCount = 0;
    uint32_t cutoutProtoCount = 0;
    uint32_t staticInstanceCount = 0;
    uint32_t staticTriCountK = 0;
    uint32_t dynDrawCount = 0;
    uint32_t dynTriCountK = 0;
    uint32_t staticEmitterCount = 0;
    uint32_t atlasTileCount = 0;
    uint64_t resetEpoch = 0;
};

namespace VRRtxScene {

constexpr uint32_t kMaxStaticProtos       = 1536;
constexpr uint32_t kMaxStaticInstances    = 8192;
constexpr uint32_t kMaxProtoVerts         = 65536;
constexpr uint32_t kMaxProtoIndices       = 196608;
constexpr uint32_t kMaxTotalPoolVerts     = 1048576;
constexpr uint32_t kMaxTotalPoolIndices   = 3145728;
constexpr uint32_t kMaxDynVerts           = 131072;
constexpr uint32_t kMaxDynIndices         = 393216;
constexpr uint32_t kMaxTlasInstances      = 2048;
constexpr uint32_t kMaxWorldLights        = 64;
constexpr uint32_t kMaxStaticEmitters     = 256;

// Device-creation hooks (ALWAYS recorded, even when RTX is OFF, so enabling mid-race works instantly).
void OnCreateInputLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* descs, UINT count);
void OnCreateVertexShader(ID3D11VertexShader* vs, const void* bytecode, SIZE_T size);

// Immediate-context state tracking (cheap pointer updates when active; safe when inactive).
void OnVSSetShader(ID3D11DeviceContext* ctx, ID3D11VertexShader* vs);
void OnIASetInputLayout(ID3D11DeviceContext* ctx, ID3D11InputLayout* il);
void OnOMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* bs);
void OnClearState(ID3D11DeviceContext* ctx);

// Buffer shadow tracking (only active when VRRtx::IsActive()).
void OnMap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, D3D11_MAP mapType,
           const D3D11_MAPPED_SUBRESOURCE* mapped);
void OnUnmap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub);
void OnUpdateSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub,
                         const D3D11_BOX* box, const void* srcData);

// Draw interception (CALLER MUST WRAP internal D3D calls via tmvs_mp::hooks::Inside guard).
void OnDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT instanceCount,
                   UINT startIndex, INT baseVertex, UINT startInstance,
                   bool isEye0, bool skipByPsRole,
                   int8_t lightTexSlot = -1, bool isAdditiveLight = false,
                   bool allowDynamic = true, bool isMainGbufPass = true,
                   bool isUnknownPs = false, bool isDefRead = false,
                   int8_t diffuseSlot = -1, bool psHasDiscard = false);

// Frame lifecycle (MUST be called inside tmvs_mp::hooks::Inside guard on Eye 0).
void BeginEye0Frame(bool carValid = false, const float carPos[3] = nullptr);
void TickFrame(ID3D11Device* dev, ID3D11DeviceContext* ctx, uintptr_t rootMapPtr);

// Thread-safe consumer APIs for VRRtx (never locks GetVRConfigMutex()).
uint64_t GetResetEpoch();
VRRtxSceneStats GetStats();
bool CopyNewPrototypesForDxr(const uint8_t* alreadyUploaded, uint32_t maxProtos,
                             uint32_t maxNewCount, uint32_t maxNewBytes,
                             std::vector<VRRtxProtoUploadItem>& outItems);
bool ConsumeAlbedoDirty();
void CopyAllProtoAlbedos(VRRtxWorldGeoDesc* outDescs, uint32_t maxProtos);
bool CreateDiffuseAtlasSharedHandle(HANDLE& outHandle, uint64_t& outDevEpoch);
uint64_t GetDiffuseAtlasDevEpoch();
void CollectClosestStaticInstances(const float camPos[3], float maxDist, uint32_t maxCount,
                                   const uint8_t* readyMask, uint32_t maskLen,
                                   std::vector<VRRtxStaticInstance>& outInsts);
uint32_t CollectClosestStaticEmitters(const float camPos[3], float maxRange,
                                      VRRtxWorldLight* outBuf, uint32_t maxCount);
void CopyDynamicFrameMesh(std::vector<VRRtxWorldVert>& outVerts, std::vector<uint32_t>& outIndices);
uint32_t BuildNearbySurfels(const float camPos[3], float maxRange,
                            VRRtxWorldSurfel* outBuf, uint32_t maxSurfels);

// Lifecycle cleanup
void OnResizeBuffers();
void Shutdown(bool processTerminating = false);

} // namespace VRRtxScene
