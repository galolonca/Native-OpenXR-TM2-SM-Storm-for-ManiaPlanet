#include "d3d11_hook.h"
#include "openxr_manager.h"
#include "game_hooks.h"
#include "xinput_hook.h"
#include "tmvs_bridge.h"
#include "vr_autotest.h"
#include "vr_config.h"
#include "vr_settings_ui.h"
#include "log.h"
#include "MinHook.h"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <unordered_map>

typedef HRESULT(WINAPI* PFN_Present)(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
typedef HRESULT(WINAPI* PFN_SetFullscreenState)(IDXGISwapChain* pSwapChain, BOOL Fullscreen, IDXGIOutput* pTarget);
typedef HRESULT(WINAPI* PFN_ResizeBuffers)(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateInputLayout)(ID3D11Device* pDevice, const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout** ppInputLayout);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVertexShader)(ID3D11Device* pDevice, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreatePixelShader)(ID3D11Device* pDevice, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader);
typedef void(STDMETHODCALLTYPE* PFN_PSSetShader)(ID3D11DeviceContext* pContext, ID3D11PixelShader* pPixelShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);
typedef void(STDMETHODCALLTYPE* PFN_VSSetShader)(ID3D11DeviceContext* pContext, ID3D11VertexShader* pVertexShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);
typedef void(STDMETHODCALLTYPE* PFN_IASetInputLayout)(ID3D11DeviceContext* pContext, ID3D11InputLayout* pInputLayout);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext* pContext, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext* pContext, UINT VertexCount, UINT StartVertexLocation);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D11DeviceContext* pContext, ID3D11Resource* pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource);
typedef void(STDMETHODCALLTYPE* PFN_Unmap)(ID3D11DeviceContext* pContext, ID3D11Resource* pResource, UINT Subresource);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext* pContext, UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext* pContext, UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargets)(ID3D11DeviceContext* pContext, UINT NumViews, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRenderTargetsAndUAVs)(ID3D11DeviceContext* pContext, UINT NumRTVs, ID3D11RenderTargetView* const* ppRenderTargetViews, ID3D11DepthStencilView* pDepthStencilView, UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView* const* ppUnorderedAccessViews, const UINT* pUAVInitialCounts);
typedef void(STDMETHODCALLTYPE* PFN_OMSetBlendState)(ID3D11DeviceContext* pContext, ID3D11BlendState* pBlendState, const FLOAT BlendFactor[4], UINT SampleMask);
typedef void(STDMETHODCALLTYPE* PFN_CopySubresourceRegion)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D11Resource* pSrcResource, UINT SrcSubresource, const D3D11_BOX* pSrcBox);
typedef void(STDMETHODCALLTYPE* PFN_CopyResource)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource, ID3D11Resource* pSrcResource);
typedef void(STDMETHODCALLTYPE* PFN_UpdateSubresource)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox, const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch);
typedef void(STDMETHODCALLTYPE* PFN_ResolveSubresource)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource, UINT DstSubresource, ID3D11Resource* pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format);
typedef void(STDMETHODCALLTYPE* PFN_ClearState)(ID3D11DeviceContext* pContext);
typedef BOOL(STDMETHODCALLTYPE* PFN_SetMultithreadProtected)(IUnknown* pSelf, BOOL bMTProtect);

static PFN_Present g_originalPresent = nullptr;
static PFN_SetFullscreenState g_originalSetFullscreenState = nullptr;
static PFN_ResizeBuffers g_originalResizeBuffers = nullptr;
static PFN_CreateInputLayout g_originalCreateInputLayout = nullptr;
static PFN_CreateVertexShader g_originalCreateVertexShader = nullptr;
static PFN_CreatePixelShader g_originalCreatePixelShader = nullptr;

// Per-slot target-function-pointer trampoline tables.
// D3D11 gives every ID3D11DeviceContext / Multithread instance its own heap vtable whose
// entries point to shared code functions in d3d11.dll (and SetMultithreadProtected can swap
// or mutate those entries between locked and unlocked implementations). Keying by vt[slot]
// ensures foreign contexts (e.g. Virtual Desktop OpenXR runtime) ALWAYS resolve the real
// MinHook trampoline instead of failing Lookup and returning E_FAIL or dropping calls.
enum CtxHookSlot : int {
    kSlot_PSSetShader = 0,
    kSlot_VSSetShader,
    kSlot_IASetInputLayout,
    kSlot_DrawIndexed,
    kSlot_Draw,
    kSlot_Map,
    kSlot_Unmap,
    kSlot_DrawIndexedInstanced,
    kSlot_DrawInstanced,
    kSlot_OMSetRenderTargets,
    kSlot_OMSetRenderTargetsAndUAVs,
    kSlot_OMSetBlendState,
    kSlot_CopySubresourceRegion,
    kSlot_CopyResource,
    kSlot_UpdateSubresource,
    kSlot_ResolveSubresource,
    kSlot_ClearState,
    kSlot_SetMultithreadProtected,
    kSlot_Count
};

static constexpr int kMaxVariantsPerSlot = 8;

struct SlotHookVariant {
    std::atomic<void*> target{ nullptr };
    std::atomic<void*> orig{ nullptr };
};

struct SlotHookTable {
    SlotHookVariant variants[kMaxVariantsPerSlot];
    std::atomic<int> count{ 0 };
};

static SRWLOCK g_ctxVtableLock = SRWLOCK_INIT;
static SlotHookTable g_slotHooks[kSlot_Count];

static std::atomic<bool> g_hooksInstalled{ false };
static std::atomic<bool> g_modInitialized{ false };
static std::atomic<bool> g_loggedPreventFullscreen{ false };
static std::atomic<IDXGISwapChain*> g_gameSwapChain{ nullptr };
static INIT_ONCE g_mhInitOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_hookDevOnce = INIT_ONCE_STATIC_INIT;

static ID3D11Device* g_cachedDevice = nullptr;
static ID3D11DeviceContext* g_cachedContext = nullptr;
static std::atomic<ID3D11Device*> g_hookedDevice{ nullptr };
static std::atomic<ID3D11DeviceContext*> g_hookedImmediateCtx{ nullptr };

static thread_local bool t_inOpenXRCall = false;
static thread_local bool t_inPresent = false;
static thread_local int t_inOrigD3DCall = 0;

struct ScopedOrigD3DCall {
    ScopedOrigD3DCall() { ++t_inOrigD3DCall; }
    ~ScopedOrigD3DCall() { --t_inOrigD3DCall; }
    ScopedOrigD3DCall(const ScopedOrigD3DCall&) = delete;
    ScopedOrigD3DCall& operator=(const ScopedOrigD3DCall&) = delete;
};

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
    bool hasSampler = false;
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

bool ClassifyTrackedPixelShader(const void* bytecode, SIZE_T len, TrackedPSKind& outKind, UINT& outTexSlot, bool& outHasSampler) {
    outKind = TrackedPSKind::None;
    outTexSlot = 0;
    outHasSampler = false;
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
        bool hasSampler = false;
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
                if (rtype == 3u) { // D3D_SIT_SAMPLER
                    hasSampler = true;
                } else if (rtype == 2u) { // D3D_SIT_TEXTURE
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
                        outHasSampler = hasSampler;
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

inline bool IsGameDevice(ID3D11Device* dev) {
    if (!dev) return false;
    ID3D11Device* gameDev = g_hookedDevice.load(std::memory_order_acquire);
    return (gameDev == nullptr || dev == gameDev);
}

inline bool IsGameImmediateContext(ID3D11DeviceContext* ctx) {
    if (!ctx) return false;
    ID3D11DeviceContext* gameCtx = g_hookedImmediateCtx.load(std::memory_order_acquire);
    return (gameCtx == nullptr || ctx == gameCtx);
}

template <typename FnType>
inline FnType LookupSlotOriginal(void* comObj, size_t vtableIndex, CtxHookSlot slot) {
    const SlotHookTable& tbl = g_slotHooks[slot];
    const int n = tbl.count.load(std::memory_order_acquire);
    if (n <= 0) return nullptr;
    if (n == 1) {
        return reinterpret_cast<FnType>(tbl.variants[0].orig.load(std::memory_order_relaxed));
    }
    if (comObj) {
        void** vt = *reinterpret_cast<void***>(comObj);
        void* target = vt[vtableIndex];
        for (int i = 0; i < n; ++i) {
            if (tbl.variants[i].target.load(std::memory_order_acquire) == target) {
                return reinterpret_cast<FnType>(tbl.variants[i].orig.load(std::memory_order_relaxed));
            }
        }
    }
    return reinterpret_cast<FnType>(tbl.variants[0].orig.load(std::memory_order_relaxed));
}

bool IsSlotTargetRegistered(CtxHookSlot slot, void* target) {
    if (!target) return true;
    const SlotHookTable& tbl = g_slotHooks[slot];
    const int n = tbl.count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (tbl.variants[i].target.load(std::memory_order_acquire) == target) {
            return true;
        }
    }
    return false;
}

bool RegisterSlotHookLocked(CtxHookSlot slot, void* target, void* const (&detours)[kMaxVariantsPerSlot],
                            const char* name, bool* addedNew = nullptr) {
    if (addedNew) *addedNew = false;
    if (!target) return false;
    SlotHookTable& tbl = g_slotHooks[slot];
    const int n = tbl.count.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        if (tbl.variants[i].target.load(std::memory_order_relaxed) == target) {
            return true;
        }
    }
    if (n >= kMaxVariantsPerSlot) {
        LOG("WARNING: Slot hook table full for %s (target=%p)", name, target);
        return false;
    }
    void* detour = detours[n];
    void* orig = nullptr;
    MH_STATUS st = MH_CreateHook(target, detour, &orig);
    if (st == MH_OK && orig != nullptr) {
        // Publish trampoline BEFORE enabling the hook so concurrent threads entering
        // the detour immediately observe count > 0 and a valid orig pointer.
        tbl.variants[n].orig.store(orig, std::memory_order_release);
        tbl.variants[n].target.store(target, std::memory_order_release);
        tbl.count.store(n + 1, std::memory_order_release);

        MH_STATUS enSt = MH_EnableHook(target);
        if (enSt != MH_OK) {
            LOG("WARNING: MH_EnableHook failed for %s (%p, status=%d)", name, target, static_cast<int>(enSt));
        }
        if (addedNew) *addedNew = true;
        LOG("Hooked %s (%p, variant #%d)", name, target, n);
        return true;
    }
    LOG("WARNING: Failed to hook %s (%p, status=%d)", name, target, static_cast<int>(st));
    return false;
}

void EnsureContextVtableHooked(ID3D11DeviceContext* ctx);

void Impl_PSSetShader(PFN_PSSetShader, ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
void Impl_VSSetShader(PFN_VSSetShader, ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
void Impl_IASetInputLayout(PFN_IASetInputLayout, ID3D11DeviceContext*, ID3D11InputLayout*);
void Impl_DrawIndexed(PFN_DrawIndexed, ID3D11DeviceContext*, UINT, UINT, INT);
void Impl_Draw(PFN_Draw, ID3D11DeviceContext*, UINT, UINT);
HRESULT Impl_Map(PFN_Map, ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
void Impl_Unmap(PFN_Unmap, ID3D11DeviceContext*, ID3D11Resource*, UINT);
void Impl_DrawIndexedInstanced(PFN_DrawIndexedInstanced, ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
void Impl_DrawInstanced(PFN_DrawInstanced, ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
void Impl_OMSetRenderTargets(PFN_OMSetRenderTargets, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
void Impl_OMSetRenderTargetsAndUAVs(PFN_OMSetRenderTargetsAndUAVs, ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
void Impl_OMSetBlendState(PFN_OMSetBlendState, ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
void Impl_CopySubresourceRegion(PFN_CopySubresourceRegion, ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
void Impl_CopyResource(PFN_CopyResource, ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
void Impl_UpdateSubresource(PFN_UpdateSubresource, ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
void Impl_ResolveSubresource(PFN_ResolveSubresource, ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
void Impl_ClearState(PFN_ClearState, ID3D11DeviceContext*);
BOOL Impl_SetMultithreadProtected(PFN_SetMultithreadProtected, IUnknown*, BOOL);

#define DEFINE_SLOT_DETOUR_TABLE(TableName, FnTemplate) \
    static void* const TableName[kMaxVariantsPerSlot] = { \
        reinterpret_cast<void*>(&FnTemplate<0>), \
        reinterpret_cast<void*>(&FnTemplate<1>), \
        reinterpret_cast<void*>(&FnTemplate<2>), \
        reinterpret_cast<void*>(&FnTemplate<3>), \
        reinterpret_cast<void*>(&FnTemplate<4>), \
        reinterpret_cast<void*>(&FnTemplate<5>), \
        reinterpret_cast<void*>(&FnTemplate<6>), \
        reinterpret_cast<void*>(&FnTemplate<7>), \
    }

template <int Variant>
void STDMETHODCALLTYPE Hooked_PSSetShader_V(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps,
                                            ID3D11ClassInstance* const* inst, UINT count) {
    auto orig = reinterpret_cast<PFN_PSSetShader>(
        g_slotHooks[kSlot_PSSetShader].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_PSSetShader(orig, ctx, ps, inst, count);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_VSSetShader_V(ID3D11DeviceContext* ctx, ID3D11VertexShader* vs,
                                            ID3D11ClassInstance* const* inst, UINT count) {
    auto orig = reinterpret_cast<PFN_VSSetShader>(
        g_slotHooks[kSlot_VSSetShader].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_VSSetShader(orig, ctx, vs, inst, count);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_IASetInputLayout_V(ID3D11DeviceContext* ctx, ID3D11InputLayout* il) {
    auto orig = reinterpret_cast<PFN_IASetInputLayout>(
        g_slotHooks[kSlot_IASetInputLayout].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_IASetInputLayout(orig, ctx, il);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_DrawIndexed_V(ID3D11DeviceContext* ctx, UINT indexCount, UINT startIdx, INT baseVtx) {
    auto orig = reinterpret_cast<PFN_DrawIndexed>(
        g_slotHooks[kSlot_DrawIndexed].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_DrawIndexed(orig, ctx, indexCount, startIdx, baseVtx);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_Draw_V(ID3D11DeviceContext* ctx, UINT vtxCount, UINT startVtx) {
    auto orig = reinterpret_cast<PFN_Draw>(
        g_slotHooks[kSlot_Draw].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_Draw(orig, ctx, vtxCount, startVtx);
}
template <int Variant>
HRESULT STDMETHODCALLTYPE Hooked_Map_V(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub,
                                       D3D11_MAP mapType, UINT mapFlags, D3D11_MAPPED_SUBRESOURCE* mapped) {
    auto orig = reinterpret_cast<PFN_Map>(
        g_slotHooks[kSlot_Map].variants[Variant].orig.load(std::memory_order_acquire));
    return Impl_Map(orig, ctx, res, sub, mapType, mapFlags, mapped);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_Unmap_V(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub) {
    auto orig = reinterpret_cast<PFN_Unmap>(
        g_slotHooks[kSlot_Unmap].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_Unmap(orig, ctx, res, sub);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_DrawIndexedInstanced_V(ID3D11DeviceContext* ctx, UINT idxPerInst, UINT instCount,
                                                     UINT startIdx, INT baseVtx, UINT startInst) {
    auto orig = reinterpret_cast<PFN_DrawIndexedInstanced>(
        g_slotHooks[kSlot_DrawIndexedInstanced].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_DrawIndexedInstanced(orig, ctx, idxPerInst, instCount, startIdx, baseVtx, startInst);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_DrawInstanced_V(ID3D11DeviceContext* ctx, UINT vtxPerInst, UINT instCount,
                                              UINT startVtx, UINT startInst) {
    auto orig = reinterpret_cast<PFN_DrawInstanced>(
        g_slotHooks[kSlot_DrawInstanced].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_DrawInstanced(orig, ctx, vtxPerInst, instCount, startVtx, startInst);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_OMSetRenderTargets_V(ID3D11DeviceContext* ctx, UINT numViews,
                                                   ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    auto orig = reinterpret_cast<PFN_OMSetRenderTargets>(
        g_slotHooks[kSlot_OMSetRenderTargets].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_OMSetRenderTargets(orig, ctx, numViews, rtvs, dsv);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_OMSetRenderTargetsAndUAVs_V(ID3D11DeviceContext* ctx, UINT numRTVs,
                                                          ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                                                          UINT uavStart, UINT numUAVs,
                                                          ID3D11UnorderedAccessView* const* uavs, const UINT* initCounts) {
    auto orig = reinterpret_cast<PFN_OMSetRenderTargetsAndUAVs>(
        g_slotHooks[kSlot_OMSetRenderTargetsAndUAVs].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_OMSetRenderTargetsAndUAVs(orig, ctx, numRTVs, rtvs, dsv, uavStart, numUAVs, uavs, initCounts);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_OMSetBlendState_V(ID3D11DeviceContext* ctx, ID3D11BlendState* bs,
                                                const FLOAT blendFactor[4], UINT sampleMask) {
    auto orig = reinterpret_cast<PFN_OMSetBlendState>(
        g_slotHooks[kSlot_OMSetBlendState].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_OMSetBlendState(orig, ctx, bs, blendFactor, sampleMask);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_CopySubresourceRegion_V(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub,
                                                      UINT dstX, UINT dstY, UINT dstZ, ID3D11Resource* src,
                                                      UINT srcSub, const D3D11_BOX* srcBox) {
    auto orig = reinterpret_cast<PFN_CopySubresourceRegion>(
        g_slotHooks[kSlot_CopySubresourceRegion].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_CopySubresourceRegion(orig, ctx, dst, dstSub, dstX, dstY, dstZ, src, srcSub, srcBox);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_CopyResource_V(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
    auto orig = reinterpret_cast<PFN_CopyResource>(
        g_slotHooks[kSlot_CopyResource].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_CopyResource(orig, ctx, dst, src);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_UpdateSubresource_V(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub,
                                                  const D3D11_BOX* dstBox, const void* srcData,
                                                  UINT srcRowPitch, UINT srcDepthPitch) {
    auto orig = reinterpret_cast<PFN_UpdateSubresource>(
        g_slotHooks[kSlot_UpdateSubresource].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_UpdateSubresource(orig, ctx, dst, dstSub, dstBox, srcData, srcRowPitch, srcDepthPitch);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_ResolveSubresource_V(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub,
                                                   ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt) {
    auto orig = reinterpret_cast<PFN_ResolveSubresource>(
        g_slotHooks[kSlot_ResolveSubresource].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_ResolveSubresource(orig, ctx, dst, dstSub, src, srcSub, fmt);
}
template <int Variant>
void STDMETHODCALLTYPE Hooked_ClearState_V(ID3D11DeviceContext* ctx) {
    auto orig = reinterpret_cast<PFN_ClearState>(
        g_slotHooks[kSlot_ClearState].variants[Variant].orig.load(std::memory_order_acquire));
    Impl_ClearState(orig, ctx);
}
template <int Variant>
BOOL STDMETHODCALLTYPE Hooked_SetMultithreadProtected_V(IUnknown* self, BOOL bMTProtect) {
    auto orig = reinterpret_cast<PFN_SetMultithreadProtected>(
        g_slotHooks[kSlot_SetMultithreadProtected].variants[Variant].orig.load(std::memory_order_acquire));
    return Impl_SetMultithreadProtected(orig, self, bMTProtect);
}

DEFINE_SLOT_DETOUR_TABLE(kDetours_PSSetShader,             Hooked_PSSetShader_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_VSSetShader,             Hooked_VSSetShader_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_IASetInputLayout,        Hooked_IASetInputLayout_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_DrawIndexed,             Hooked_DrawIndexed_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_Draw,                    Hooked_Draw_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_Map,                     Hooked_Map_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_Unmap,                   Hooked_Unmap_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_DrawIndexedInstanced,    Hooked_DrawIndexedInstanced_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_DrawInstanced,           Hooked_DrawInstanced_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_OMSetRenderTargets,      Hooked_OMSetRenderTargets_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_OMSetRenderTargetsAndUAVs, Hooked_OMSetRenderTargetsAndUAVs_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_OMSetBlendState,         Hooked_OMSetBlendState_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_CopySubresourceRegion,   Hooked_CopySubresourceRegion_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_CopyResource,            Hooked_CopyResource_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_UpdateSubresource,       Hooked_UpdateSubresource_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_ResolveSubresource,      Hooked_ResolveSubresource_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_ClearState,              Hooked_ClearState_V);
DEFINE_SLOT_DETOUR_TABLE(kDetours_SetMultithreadProtected, Hooked_SetMultithreadProtected_V);

BOOL Impl_SetMultithreadProtected(PFN_SetMultithreadProtected origFn, IUnknown* self, BOOL bMTProtect) {
    if (!origFn) return FALSE;
    if (t_inOrigD3DCall > 0) {
        return origFn(self, bMTProtect);
    }
    BOOL prev;
    {
        ScopedOrigD3DCall origGuard;
        prev = origFn(self, bMTProtect);
    }
    ID3D11DeviceContext* imm = g_hookedImmediateCtx.load(std::memory_order_acquire);
    if (imm) {
        EnsureContextVtableHooked(imm);
    }
    return prev;
}

void HookMultithreadObject(IUnknown* obj, const char* dbgName) {
    if (!obj) return;
    void** vt = *reinterpret_cast<void***>(obj);
    if (IsSlotTargetRegistered(kSlot_SetMultithreadProtected, vt[5])) {
        return;
    }
    AcquireSRWLockExclusive(&g_ctxVtableLock);
    vt = *reinterpret_cast<void***>(obj);
    RegisterSlotHookLocked(kSlot_SetMultithreadProtected, vt[5], kDetours_SetMultithreadProtected, dbgName);
    ReleaseSRWLockExclusive(&g_ctxVtableLock);
}

void EnsureContextVtableHooked(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    struct CtxHookDesc {
        CtxHookSlot slot;
        size_t vtableIdx;
        void* const (*detours)[kMaxVariantsPerSlot];
        const char* name;
    };
    static const CtxHookDesc kDescs[] = {
        { kSlot_PSSetShader,               9,   &kDetours_PSSetShader,             "Ctx::PSSetShader" },
        { kSlot_VSSetShader,               11,  &kDetours_VSSetShader,             "Ctx::VSSetShader" },
        { kSlot_IASetInputLayout,          17,  &kDetours_IASetInputLayout,        "Ctx::IASetInputLayout" },
        { kSlot_DrawIndexed,               12,  &kDetours_DrawIndexed,             "Ctx::DrawIndexed" },
        { kSlot_Draw,                      13,  &kDetours_Draw,                    "Ctx::Draw" },
        { kSlot_Map,                       14,  &kDetours_Map,                     "Ctx::Map" },
        { kSlot_Unmap,                     15,  &kDetours_Unmap,                   "Ctx::Unmap" },
        { kSlot_DrawIndexedInstanced,      20,  &kDetours_DrawIndexedInstanced,    "Ctx::DrawIndexedInstanced" },
        { kSlot_DrawInstanced,             21,  &kDetours_DrawInstanced,           "Ctx::DrawInstanced" },
        { kSlot_OMSetRenderTargets,        33,  &kDetours_OMSetRenderTargets,      "Ctx::OMSetRenderTargets" },
        { kSlot_OMSetRenderTargetsAndUAVs, 34,  &kDetours_OMSetRenderTargetsAndUAVs, "Ctx::OMSetRenderTargetsAndUAVs" },
        { kSlot_OMSetBlendState,           35,  &kDetours_OMSetBlendState,         "Ctx::OMSetBlendState" },
        { kSlot_CopySubresourceRegion,     46,  &kDetours_CopySubresourceRegion,   "Ctx::CopySubresourceRegion" },
        { kSlot_CopyResource,              47,  &kDetours_CopyResource,            "Ctx::CopyResource" },
        { kSlot_UpdateSubresource,         48,  &kDetours_UpdateSubresource,       "Ctx::UpdateSubresource" },
        { kSlot_ResolveSubresource,        57,  &kDetours_ResolveSubresource,      "Ctx::ResolveSubresource" },
        { kSlot_ClearState,                110, &kDetours_ClearState,              "Ctx::ClearState" },
    };

    void** vt = *reinterpret_cast<void***>(ctx);
    bool allPresent = true;
    for (const auto& d : kDescs) {
        if (!IsSlotTargetRegistered(d.slot, vt[d.vtableIdx])) {
            allPresent = false;
            break;
        }
    }
    if (allPresent) return;

    AcquireSRWLockExclusive(&g_ctxVtableLock);
    vt = *reinterpret_cast<void***>(ctx);
    int addedCount = 0;
    for (const auto& d : kDescs) {
        bool added = false;
        RegisterSlotHookLocked(d.slot, vt[d.vtableIdx], *d.detours, d.name, &added);
        if (added) ++addedCount;
    }
    if (addedCount > 0) {
        LOG("Registered %d new D3D11 context hook variant(s) for vtable %p", addedCount, vt);
    }
    ReleaseSRWLockExclusive(&g_ctxVtableLock);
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
    int2 sc = int2(clamp(floor(uv * float2(srcW, srcH)), float2(0.0f, 0.0f), float2(srcW - 1.0f, srcH - 1.0f)));
    float4 hdr = srcTex.Load(int3(sc, 0));
    float3 outRgb = hdr.rgb;
#ifndef FALLBACK_MODE
    if (useDepthMask > 0.5f) {
        float2 pixUV = uv;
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

        PFN_OMSetRenderTargets origOMSetRT = LookupSlotOriginal<PFN_OMSetRenderTargets>(m_ctx, 33, kSlot_OMSetRenderTargets);
        if (origOMSetRT) {
            ScopedOrigD3DCall origGuard;
            origOMSetRT(m_ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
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
        PFN_PSSetShader origPSSet = LookupSlotOriginal<PFN_PSSetShader>(m_ctx, 9, kSlot_PSSetShader);
        if (origPSSet) {
            ScopedOrigD3DCall origGuard;
            origPSSet(m_ctx, m_ps, nullptr, 0);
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
    PFN_OMSetRenderTargets origOMSetRT = LookupSlotOriginal<PFN_OMSetRenderTargets>(ctx, 33, kSlot_OMSetRenderTargets);
    PFN_PSSetShader origPSSet = LookupSlotOriginal<PFN_PSSetShader>(ctx, 9, kSlot_PSSetShader);
    PFN_Draw origDraw = LookupSlotOriginal<PFN_Draw>(ctx, 13, kSlot_Draw);
    if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        !origOMSetRT || !origPSSet || !origDraw) {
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

            const UINT wantMaskW = psInfo.hasSampler ? (std::max)(srcDesc.Width / 4u, 160u) : srcDesc.Width;
            const UINT wantMaskH = psInfo.hasSampler ? (std::max)(srcDesc.Height / 4u, 90u) : srcDesc.Height;
            bool maskReady = (g_expRes.maskTex != nullptr && g_expRes.maskRTV != nullptr && g_expRes.maskSRV != nullptr &&
                              g_expRes.maskW == wantMaskW && g_expRes.maskH == wantMaskH && g_expRes.maskFmt == targetFmt);
            if (!maskReady) {
                ReleaseMaskTargetOnlyLocked();
                maskReady = CreateRT2D(dev, wantMaskW, wantMaskH, targetFmt,
                                       &g_expRes.maskTex, &g_expRes.maskRTV, &g_expRes.maskSRV);
                if (maskReady) {
                    g_expRes.maskW = wantMaskW;
                    g_expRes.maskH = wantMaskH;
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
                        { ScopedOrigD3DCall origGuard; origOMSetRT(ctx, 1, &g_expRes.tileRTV, nullptr); }
                        setVp(16u, 16u);
                        { ScopedOrigD3DCall origGuard; origPSSet(ctx, isMs ? g_expRes.psTileMS : g_expRes.psTile, nullptr, 0); }
                        ID3D11ShaderResourceView* srvs1[2] = { origSrcSRV, depthSRV };
                        ctx->PSSetShaderResources(0, 2, srvs1);
                        { ScopedOrigD3DCall origGuard; origDraw(ctx, 3, 0); }

                        // Pass 2: 1x1 global geometric-mean luminance
                        ctx->PSSetShaderResources(0, 3, null3);
                        { ScopedOrigD3DCall origGuard; origOMSetRT(ctx, 1, &g_expRes.avgRTV, nullptr); }
                        setVp(1u, 1u);
                        { ScopedOrigD3DCall origGuard; origPSSet(ctx, g_expRes.psAvg, nullptr, 0); }
                        ctx->PSSetShaderResources(0, 1, &g_expRes.tileSRV);
                        { ScopedOrigD3DCall origGuard; origDraw(ctx, 3, 0); }

                        // Pass 3: quarter-res (or full-res fallback) depth-masked HDR pre-filter + exposure bias
                        ctx->PSSetShaderResources(0, 3, null3);
                        { ScopedOrigD3DCall origGuard; origOMSetRT(ctx, 1, &g_expRes.maskRTV, nullptr); }
                        setVp(wantMaskW, wantMaskH);
                        { ScopedOrigD3DCall origGuard; origPSSet(ctx, isMs ? g_expRes.psApplyMS : g_expRes.psApply, nullptr, 0); }
                        ID3D11ShaderResourceView* srvs3[3] = { origSrcSRV, depthSRV, g_expRes.avgSRV };
                        ctx->PSSetShaderResources(0, 3, srvs3);
                        { ScopedOrigD3DCall origGuard; origDraw(ctx, 3, 0); }
                        ctx->PSSetShaderResources(0, 3, null3);
                    } else {
                        // Fallback single-pass dark-floor + exposure bias
                        ID3D11ShaderResourceView* null3[3] = {};
                        ctx->PSSetShaderResources(0, 3, null3);
                        { ScopedOrigD3DCall origGuard; origOMSetRT(ctx, 1, &g_expRes.maskRTV, nullptr); }
                        setVp(wantMaskW, wantMaskH);
                        { ScopedOrigD3DCall origGuard; origPSSet(ctx, g_expRes.psFallback, nullptr, 0); }
                        ctx->PSSetShaderResources(0, 1, &origSrcSRV);
                        { ScopedOrigD3DCall origGuard; origDraw(ctx, 3, 0); }
                        ctx->PSSetShaderResources(0, 3, null3);
                    }

                    maskSRV = g_expRes.maskSRV;
                    maskSRV->AddRef();
                    prepared = true;

                    if (!g_loggedCockpitExpActive.exchange(true, std::memory_order_relaxed)) {
                        LOG("Depth-masked cockpit auto-exposure active (src=%ux%u, mask=%ux%u, depth=%ux%u msaa=%u, zMode=%u, hasDepthSRV=%d, hasSampler=%d)",
                            srcDesc.Width, srcDesc.Height, wantMaskW, wantMaskH, depthW, depthH, depthSamples, zMode, hasDepthSRV ? 1 : 0, psInfo.hasSampler ? 1 : 0);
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
bool ExecuteWithShaderFilters(ID3D11DeviceContext* ctx, DrawFn&& drawFn) {
    if (!ctx || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside() || !GameHooks::IsInRace()) {
        return false;
    }

    const TrackedPSInfo info = GetContextPixelShaderInfo(ctx);
    if (info.kind == TrackedPSKind::None) {
        return false;
    }

    if (!OpenXRManager::Get().IsInitialized()) {
        return false;
    }

    const int preset = GetActivePresetAtomic().load(std::memory_order_relaxed);
    if (info.kind == TrackedPSKind::CarGlassPass1 || info.kind == TrackedPSKind::CarGlassPass2) {
        if (!GetDisableCarGlassReflectionsAtomic().load(std::memory_order_relaxed) || preset < 0 || preset > 3) {
            return false;
        }
        if (!g_loggedGlassHidden.exchange(true, std::memory_order_relaxed)) {
            LOG("Disabled car window glass rendering in Cockpit/Hood VR mode (preset=%d, skipped CarGlass Pass1 & Pass2)", preset);
        }
        return true;
    }

    if (info.kind == TrackedPSKind::ToneMapLumi) {
        if (IsCockpitCameraPreset(preset) && OpenXRManager::Get().IsStereoOverrideActive() &&
            !GameHooks::IsRearMirrorPassActive()) {
            if (ApplyCockpitExposureFilter(ctx, info, drawFn)) {
                return true;
            }
        }
        drawFn();
        return true;
    }

    return false;
}

HRESULT STDMETHODCALLTYPE Hooked_CreateInputLayout(ID3D11Device* dev,
                                                   const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs,
                                                   UINT NumElements,
                                                   const void* pShaderBytecodeWithInputSignature,
                                                   SIZE_T BytecodeLength,
                                                   ID3D11InputLayout** ppInputLayout) {
    HRESULT hr = g_originalCreateInputLayout(dev, pInputElementDescs, NumElements,
                                             pShaderBytecodeWithInputSignature, BytecodeLength, ppInputLayout);
    if (SUCCEEDED(hr) && ppInputLayout && *ppInputLayout && IsGameDevice(dev) &&
        !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside()) {
        TMVSBridge::OnCreateInputLayout(*ppInputLayout, pInputElementDescs, NumElements);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_CreateVertexShader(ID3D11Device* dev,
                                                    const void* pShaderBytecode,
                                                    SIZE_T BytecodeLength,
                                                    ID3D11ClassLinkage* pClassLinkage,
                                                    ID3D11VertexShader** ppVertexShader) {
    HRESULT hr = g_originalCreateVertexShader(dev, pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader);
    if (SUCCEEDED(hr) && ppVertexShader && *ppVertexShader && IsGameDevice(dev) &&
        !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside()) {
        TMVSBridge::OnCreateVertexShader(*ppVertexShader, pShaderBytecode, BytecodeLength);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hooked_CreatePixelShader(ID3D11Device* dev, const void* pShaderBytecode, SIZE_T BytecodeLength,
                                                  ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader) {
    HRESULT hr = g_originalCreatePixelShader(dev, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
    if (SUCCEEDED(hr) && ppPixelShader && *ppPixelShader && IsGameDevice(dev) &&
        !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside()) {
        TMVSBridge::OnCreatePixelShader(*ppPixelShader, pShaderBytecode, BytecodeLength);

        TrackedPSKind kind = TrackedPSKind::None;
        UINT texSlot = 0;
        bool hasSampler = false;
        const bool tracked = ClassifyTrackedPixelShader(pShaderBytecode, BytecodeLength, kind, texSlot, hasSampler);

        AcquireSRWLockExclusive(&g_trackedPSLock);
        if (tracked && kind != TrackedPSKind::None) {
            g_trackedPSMap[*ppPixelShader] = { kind, texSlot, hasSampler };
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

void Impl_PSSetShader(PFN_PSSetShader orig, ID3D11DeviceContext* ctx, ID3D11PixelShader* pPixelShader,
                      ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pPixelShader, ppClassInstances, NumClassInstances);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx, pPixelShader, ppClassInstances, NumClassInstances);
    }
    if (!ctx || !IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) return;

    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnPSSetShader(ctx, pPixelShader);
    }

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

void Impl_VSSetShader(PFN_VSSetShader orig, ID3D11DeviceContext* ctx, ID3D11VertexShader* pVertexShader,
                      ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pVertexShader, ppClassInstances, NumClassInstances);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx, pVertexShader, ppClassInstances, NumClassInstances);
    }
    if (!ctx || !IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) return;
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnVSSetShader(ctx, pVertexShader);
    }
}

void Impl_IASetInputLayout(PFN_IASetInputLayout orig, ID3D11DeviceContext* ctx, ID3D11InputLayout* pInputLayout) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pInputLayout);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx, pInputLayout);
    }
    if (!ctx || !IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) return;
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnIASetInputLayout(ctx, pInputLayout);
    }
}

void Impl_ClearState(PFN_ClearState orig, ID3D11DeviceContext* ctx) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx);
    }
    if (IsGameImmediateContext(ctx)) {
        SetContextPixelShaderInfo(ctx, {});
        if (!D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() && !GameHooks::IsRearMirrorPassActive()) {
            TMVSBridge::OnClearState(ctx);
        }
    }
}

HRESULT Impl_Map(PFN_Map orig, ID3D11DeviceContext* ctx, ID3D11Resource* pResource, UINT Subresource,
                 D3D11_MAP MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource) {
    if (!orig) return E_FAIL;
    if (t_inOrigD3DCall > 0) {
        return orig(ctx, pResource, Subresource, MapType, MapFlags, pMappedResource);
    }
    HRESULT hr;
    {
        ScopedOrigD3DCall origGuard;
        hr = orig(ctx, pResource, Subresource, MapType, MapFlags, pMappedResource);
    }
    if (SUCCEEDED(hr) && IsGameImmediateContext(ctx) && !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnMap(ctx, pResource, Subresource, MapType, pMappedResource);
    }
    return hr;
}

void Impl_Unmap(PFN_Unmap orig, ID3D11DeviceContext* ctx, ID3D11Resource* pResource, UINT Subresource) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pResource, Subresource);
        return;
    }
    if (IsGameImmediateContext(ctx) && !TMVSBridge::IsInside()) {
        TMVSBridge::OnUnmap(ctx, pResource, Subresource);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pResource, Subresource);
}

void Impl_CopySubresourceRegion(PFN_CopySubresourceRegion orig, ID3D11DeviceContext* ctx,
                                ID3D11Resource* pDstResource, UINT DstSubresource,
                                UINT DstX, UINT DstY, UINT DstZ,
                                ID3D11Resource* pSrcResource, UINT SrcSubresource,
                                const D3D11_BOX* pSrcBox) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);
        return;
    }
    if (IsGameImmediateContext(ctx) && !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::FlushPendingWater(ctx, pSrcResource);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);
}

void Impl_CopyResource(PFN_CopyResource orig, ID3D11DeviceContext* ctx,
                       ID3D11Resource* pDstResource, ID3D11Resource* pSrcResource) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pDstResource, pSrcResource);
        return;
    }
    if (IsGameImmediateContext(ctx) && !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::FlushPendingWater(ctx, pSrcResource);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pDstResource, pSrcResource);
}

void Impl_UpdateSubresource(PFN_UpdateSubresource orig, ID3D11DeviceContext* ctx, ID3D11Resource* pDstResource, UINT DstSubresource,
                            const D3D11_BOX* pDstBox, const void* pSrcData,
                            UINT SrcRowPitch, UINT SrcDepthPitch) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
        return;
    }
    if (IsGameImmediateContext(ctx) && !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnUpdateSubresource(ctx, pDstResource, DstSubresource, pDstBox, pSrcData);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
}

void Impl_ResolveSubresource(PFN_ResolveSubresource orig, ID3D11DeviceContext* ctx,
                             ID3D11Resource* pDstResource, UINT DstSubresource,
                             ID3D11Resource* pSrcResource, UINT SrcSubresource,
                             DXGI_FORMAT Format) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
        return;
    }
    if (IsGameImmediateContext(ctx) && !D3D11Hook::IsInOpenXRCall() && !TMVSBridge::IsInside() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::FlushPendingWater(ctx, pSrcResource);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pDstResource, DstSubresource, pSrcResource, SrcSubresource, Format);
}

struct DrawIndexedArgs {
    ID3D11DeviceContext* ctx;
    PFN_DrawIndexed fn;
    UINT a, b;
    INT c;
};
struct DrawArgs {
    ID3D11DeviceContext* ctx;
    PFN_Draw fn;
    UINT a, b;
};
struct DrawIndexedInstArgs {
    ID3D11DeviceContext* ctx;
    PFN_DrawIndexedInstanced fn;
    UINT a, b, c;
    INT d;
    UINT e;
};
struct DrawInstArgs {
    ID3D11DeviceContext* ctx;
    PFN_DrawInstanced fn;
    UINT a, b, c, d;
};

void RedrawIndexedThunk(void* p) {
    auto* x = static_cast<DrawIndexedArgs*>(p);
    ScopedOrigD3DCall origGuard;
    x->fn(x->ctx, x->a, x->b, x->c);
}
void RedrawThunk(void* p) {
    auto* x = static_cast<DrawArgs*>(p);
    ScopedOrigD3DCall origGuard;
    x->fn(x->ctx, x->a, x->b);
}
void RedrawIndexedInstThunk(void* p) {
    auto* x = static_cast<DrawIndexedInstArgs*>(p);
    ScopedOrigD3DCall origGuard;
    x->fn(x->ctx, x->a, x->b, x->c, x->d, x->e);
}
void RedrawInstThunk(void* p) {
    auto* x = static_cast<DrawInstArgs*>(p);
    ScopedOrigD3DCall origGuard;
    x->fn(x->ctx, x->a, x->b, x->c, x->d);
}

void Impl_DrawIndexed(PFN_DrawIndexed orig, ID3D11DeviceContext* ctx, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
        return;
    }
    if (!IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) {
        ScopedOrigD3DCall origGuard;
        orig(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
        return;
    }
    if (ExecuteWithShaderFilters(ctx, [&]() {
            ScopedOrigD3DCall origGuard;
            orig(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
        })) {
        return;
    }
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        if (TMVSBridge::PreDraw(ctx)) {
            TMVSBridge::PostDraw(ctx, true, nullptr, nullptr);
            return;
        }
        TMVSBridge::OnDrawIndexed(ctx, IndexCount, 1u, StartIndexLocation, BaseVertexLocation, 0u);
        {
            ScopedOrigD3DCall origGuard;
            orig(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
        }
        DrawIndexedArgs args{ ctx, orig, IndexCount, StartIndexLocation, BaseVertexLocation };
        TMVSBridge::PostDraw(ctx, false, RedrawIndexedThunk, &args);
        return;
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, IndexCount, StartIndexLocation, BaseVertexLocation);
}

void Impl_Draw(PFN_Draw orig, ID3D11DeviceContext* ctx, UINT VertexCount, UINT StartVertexLocation) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, VertexCount, StartVertexLocation);
        return;
    }
    if (!IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) {
        ScopedOrigD3DCall origGuard;
        orig(ctx, VertexCount, StartVertexLocation);
        return;
    }
    if (ExecuteWithShaderFilters(ctx, [&]() {
            ScopedOrigD3DCall origGuard;
            orig(ctx, VertexCount, StartVertexLocation);
        })) {
        return;
    }
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        if (TMVSBridge::PreDraw(ctx)) {
            TMVSBridge::PostDraw(ctx, true, nullptr, nullptr);
            return;
        }
        {
            ScopedOrigD3DCall origGuard;
            orig(ctx, VertexCount, StartVertexLocation);
        }
        DrawArgs args{ ctx, orig, VertexCount, StartVertexLocation };
        TMVSBridge::PostDraw(ctx, false, RedrawThunk, &args);
        return;
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, VertexCount, StartVertexLocation);
}

void Impl_DrawIndexedInstanced(PFN_DrawIndexedInstanced orig, ID3D11DeviceContext* ctx, UINT IndexCountPerInstance, UINT InstanceCount,
                               UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        return;
    }
    if (!IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) {
        ScopedOrigD3DCall origGuard;
        orig(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        return;
    }
    if (ExecuteWithShaderFilters(ctx, [&]() {
            ScopedOrigD3DCall origGuard;
            orig(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        })) {
        return;
    }
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        if (TMVSBridge::PreDraw(ctx)) {
            TMVSBridge::PostDraw(ctx, true, nullptr, nullptr);
            return;
        }
        TMVSBridge::OnDrawIndexed(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        {
            ScopedOrigD3DCall origGuard;
            orig(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
        }
        DrawIndexedInstArgs args{ ctx, orig, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation };
        TMVSBridge::PostDraw(ctx, false, RedrawIndexedInstThunk, &args);
        return;
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
}

void Impl_DrawInstanced(PFN_DrawInstanced orig, ID3D11DeviceContext* ctx, UINT VertexCountPerInstance, UINT InstanceCount,
                        UINT StartVertexLocation, UINT StartInstanceLocation) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
        return;
    }
    if (!IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) {
        ScopedOrigD3DCall origGuard;
        orig(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
        return;
    }
    if (ExecuteWithShaderFilters(ctx, [&]() {
            ScopedOrigD3DCall origGuard;
            orig(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
        })) {
        return;
    }
    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        if (TMVSBridge::PreDraw(ctx)) {
            TMVSBridge::PostDraw(ctx, true, nullptr, nullptr);
            return;
        }
        {
            ScopedOrigD3DCall origGuard;
            orig(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
        }
        DrawInstArgs args{ ctx, orig, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation };
        TMVSBridge::PostDraw(ctx, false, RedrawInstThunk, &args);
        return;
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void Impl_OMSetRenderTargetsAndUAVs(PFN_OMSetRenderTargetsAndUAVs orig, ID3D11DeviceContext* ctx, UINT NumRTVs,
                                    ID3D11RenderTargetView* const* ppRenderTargetViews,
                                    ID3D11DepthStencilView* pDepthStencilView,
                                    UINT UAVStartSlot, UINT NumUAVs,
                                    ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
                                    const UINT* pUAVInitialCounts) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, NumRTVs, ppRenderTargetViews, pDepthStencilView,
             UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx, NumRTVs, ppRenderTargetViews, pDepthStencilView,
             UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
    }
    if (!ctx || !IsGameImmediateContext(ctx) || D3D11Hook::IsInOpenXRCall() || TMVSBridge::IsInside()) return;
    if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnOMSetRenderTargets(ctx, NumRTVs, ppRenderTargetViews, pDepthStencilView);
    }
}

void Impl_OMSetRenderTargets(PFN_OMSetRenderTargets orig, ID3D11DeviceContext* ctx, UINT NumViews,
                             ID3D11RenderTargetView* const* ppRenderTargetViews,
                             ID3D11DepthStencilView* pDepthStencilView) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, NumViews, ppRenderTargetViews, pDepthStencilView);
        return;
    }
    {
        ScopedOrigD3DCall origGuard;
        orig(ctx, NumViews, ppRenderTargetViews, pDepthStencilView);
    }

    if (!ctx || !IsGameImmediateContext(ctx) || t_inOpenXRCall || t_inPresent || TMVSBridge::IsInside()) {
        return;
    }

    if (TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnOMSetRenderTargets(ctx, NumViews, ppRenderTargetViews, pDepthStencilView);
    }

    if (!pDepthStencilView || NumViews == 0 || !ppRenderTargetViews || !ppRenderTargetViews[0] ||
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

void Impl_OMSetBlendState(PFN_OMSetBlendState orig, ID3D11DeviceContext* ctx, ID3D11BlendState* pBlendState,
                          const FLOAT BlendFactor[4], UINT SampleMask) {
    if (!orig) return;
    if (t_inOrigD3DCall > 0) {
        orig(ctx, pBlendState, BlendFactor, SampleMask);
        return;
    }
    if (IsGameImmediateContext(ctx) && !TMVSBridge::IsInside() &&
        OpenXRManager::Get().IsCapturingUIOnThisThread(ctx)) {
        ID3D11BlendState* uiState = OpenXRManager::Get().GetUIBlendState(pBlendState);
        if (uiState) {
            ScopedOrigD3DCall origGuard;
            orig(ctx, uiState, BlendFactor, SampleMask);
            return;
        }
    }
    if (IsGameImmediateContext(ctx) && !TMVSBridge::IsInside() && !D3D11Hook::IsInOpenXRCall() &&
        TMVSBridge::IsEnabled() && !GameHooks::IsRearMirrorPassActive()) {
        TMVSBridge::OnOMSetBlendState(ctx, pBlendState);
    }
    ScopedOrigD3DCall origGuard;
    orig(ctx, pBlendState, BlendFactor, SampleMask);
}

BOOL CALLBACK HookDeviceOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
    auto* dev = static_cast<ID3D11Device*>(param);
    if (!dev) return TRUE;

    void** vtable = *reinterpret_cast<void***>(dev);
    HookVtableSlot(vtable, 11, reinterpret_cast<void*>(Hooked_CreateInputLayout),
                   reinterpret_cast<void**>(&g_originalCreateInputLayout),
                   "ID3D11Device::CreateInputLayout", false);
    HookVtableSlot(vtable, 12, reinterpret_cast<void*>(Hooked_CreateVertexShader),
                   reinterpret_cast<void**>(&g_originalCreateVertexShader),
                   "ID3D11Device::CreateVertexShader", false);
    HookVtableSlot(vtable, 15, reinterpret_cast<void*>(Hooked_CreatePixelShader),
                   reinterpret_cast<void**>(&g_originalCreatePixelShader),
                   "ID3D11Device::CreatePixelShader", false);
    return TRUE;
}

} // namespace

static BOOL CALLBACK InitMinHookOnce(PINIT_ONCE, PVOID, PVOID*) {
    MH_STATUS st = MH_Initialize();
    LOG("MH_Initialize status=%d", static_cast<int>(st));
    return TRUE;
}

namespace {

void RegisterGameDeviceAndContext(ID3D11Device* device, ID3D11DeviceContext* immediateContext,
                                  bool authoritativeFromSwapChain) {
    if (!D3D11Hook::IsGameProcess() || D3D11Hook::IsInOpenXRCall()) return;
    if (!authoritativeFromSwapChain && g_gameSwapChain.load(std::memory_order_acquire) != nullptr) {
        ID3D11Device* existingDev = g_hookedDevice.load(std::memory_order_acquire);
        if (existingDev != nullptr && device != existingDev) {
            return;
        }
    }

    InitOnceExecuteOnce(&g_mhInitOnce, InitMinHookOnce, nullptr, nullptr);
    if (device) {
        InitOnceExecuteOnce(&g_hookDevOnce, HookDeviceOnceCallback, device, nullptr);
        if (g_hookedDevice.load(std::memory_order_acquire) != device) {
            device->AddRef();
            ID3D11Device* prevDev = g_hookedDevice.exchange(device, std::memory_order_acq_rel);
            if (prevDev) prevDev->Release();
        }
        ID3D10Multithread* mt10 = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&mt10))) && mt10) {
            HookMultithreadObject(mt10, "ID3D10Multithread::SetMultithreadProtected");
            mt10->Release();
        }
    }
    if (immediateContext) {
        if (g_hookedImmediateCtx.load(std::memory_order_acquire) != immediateContext) {
            immediateContext->AddRef();
            ID3D11DeviceContext* prevCtx = g_hookedImmediateCtx.exchange(immediateContext, std::memory_order_acq_rel);
            if (prevCtx) prevCtx->Release();
        }
        EnsureContextVtableHooked(immediateContext);
        ID3D10Multithread* mt10Ctx = nullptr;
        if (SUCCEEDED(immediateContext->QueryInterface(IID_PPV_ARGS(&mt10Ctx))) && mt10Ctx) {
            HookMultithreadObject(mt10Ctx, "ID3D10Multithread::SetMultithreadProtected");
            mt10Ctx->Release();
        }
        ID3D11Multithread* mt11 = nullptr;
        if (SUCCEEDED(immediateContext->QueryInterface(IID_PPV_ARGS(&mt11))) && mt11) {
            HookMultithreadObject(mt11, "ID3D11Multithread::SetMultithreadProtected");
            mt11->Release();
        }
    }
    TMVSBridge::OnDeviceCreated(device, immediateContext);
}

void EnsureContextHookedFromSwapChain(IDXGISwapChain* pSwapChain) {
    if (!pSwapChain) return;
    ID3D11Device* device = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        RegisterGameDeviceAndContext(device, context, true);
        if (context) {
            context->Release();
        }
        device->Release();
    }
}

} // namespace

namespace D3D11Hook {

void OnDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* immediateContext) {
    RegisterGameDeviceAndContext(device, immediateContext, false);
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
    PFN_OMSetBlendState orig = LookupSlotOriginal<PFN_OMSetBlendState>(ctx, 35, kSlot_OMSetBlendState);
    if (orig) {
        ScopedOrigD3DCall origGuard;
        orig(ctx, state, factor, mask);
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
        VRAutotest::Initialize();
        TMVSBridge::Initialize();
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

    if (ID3D11DeviceContext* imm = g_hookedImmediateCtx.load(std::memory_order_acquire)) {
        EnsureContextVtableHooked(imm);
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    HWND presentHwnd = nullptr;
    if (SUCCEEDED(pSwapChain->GetDesc(&sd))) {
        presentHwnd = sd.OutputWindow;
        OpenXRManager::Get().SetGameSwapChain(pSwapChain, presentHwnd);
    } else {
        OpenXRManager::Get().SetGameSwapChain(pSwapChain, nullptr);
    }

    if (VRAutotest::IsActive() && presentHwnd) {
        VRAutotest::OnWindowAttached(presentHwnd);
        VRSettingsUI::Get().AttachWindow(presentHwnd);
    }

    const bool skipOpenXR = VRAutotest::IsActive() && !VRAutotest::IsMockHmdEnabled();
    if (!skipOpenXR && !OpenXRManager::Get().IsInitialized()) {
        ULONGLONG now = GetTickCount64();
        if (now - lastInitAttempt >= 2000) {
            lastInitAttempt = now;
            LOG("Attempting OpenXR initialization...");
            ID3D11Device* device = nullptr;
            if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
                ID3D11DeviceContext* context = nullptr;
                device->GetImmediateContext(&context);
                if (context) {
                    RegisterGameDeviceAndContext(device, context, true);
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
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(pSwapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
        TMVSBridge::OnPresent(pSwapChain, backBuffer);
        if (OpenXRManager::Get().IsInitialized()) {
            ScopedFlag xrGuard(t_inOpenXRCall);
            OpenXRManager::Get().OnPresent(backBuffer, disableVsync);
        } else {
            ScopedFlag xrGuard(t_inOpenXRCall);
            if (VRAutotest::IsActive()) {
                ID3D11Device* device = nullptr;
                if (SUCCEEDED(pSwapChain->GetDevice(IID_PPV_ARGS(&device))) && device) {
                    ID3D11DeviceContext* context = nullptr;
                    device->GetImmediateContext(&context);
                    if (context) {
                        VRAutotest::OnFlatPresent(device, context, pSwapChain, backBuffer);
                        context->Release();
                    }
                    device->Release();
                }
                disableVsync = true;
            } else {
                VRSettingsUI::Get().TickFlatMode(pSwapChain, backBuffer);
            }
        }
        backBuffer->Release();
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
        TMVSBridge::OnResizeBuffers(Width, Height);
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
        if (hwnd) {
            VRAutotest::OnWindowAttached(hwnd);
        }
    }
    TMVSBridge::OnSwapChainCreated(pSwapChain);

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
    VRAutotest::Shutdown(processTerminating);
    g_gameSwapChain.store(nullptr, std::memory_order_release);
    if (!processTerminating) {
        XInputHook::Uninstall();
        GameHooks::Uninstall();
        if (g_hooksInstalled.exchange(false)) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
        }
        TMVSBridge::Shutdown(false);
        VRSettingsUI::Get().Shutdown();
        OpenXRManager::Get().Shutdown();
        ReleaseCockpitExposureResources();
        g_hasTrackedShaders.store(false, std::memory_order_release);
        AcquireSRWLockExclusive(&g_trackedPSLock);
        g_trackedPSMap.clear();
        ReleaseSRWLockExclusive(&g_trackedPSLock);
        ID3D11DeviceContext* hookedImm = g_hookedImmediateCtx.exchange(nullptr, std::memory_order_acq_rel);
        if (hookedImm) {
            hookedImm->Release();
        }
        ID3D11Device* hookedDev = g_hookedDevice.exchange(nullptr, std::memory_order_acq_rel);
        if (hookedDev) {
            hookedDev->Release();
        }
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
