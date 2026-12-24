#include "d3d11_hook.h"
#include "vr_autotest.h"
#include "vr_config.h"
#include "log.h"
#include "MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <atomic>
#include <cstddef>

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice)(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext);

typedef HRESULT(WINAPI* PFN_D3D11CreateDeviceAndSwapChain)(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext);

typedef HRESULT(WINAPI* PFN_CreateSwapChain)(
    IDXGIFactory* pFactory, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);

typedef HRESULT(WINAPI* PFN_CreateSwapChainForHwnd)(
    IDXGIFactory2* pFactory, IUnknown* pDevice, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain);

static constexpr size_t kNumForwardedExports = 49;

static const char* const kForwardedExportNames[kNumForwardedExports] = {
    "D3D11CreateDeviceForD3D12",
    "D3DKMTCloseAdapter",
    "D3DKMTDestroyAllocation",
    "D3DKMTDestroyContext",
    "D3DKMTDestroyDevice",
    "D3DKMTDestroySynchronizationObject",
    "D3DKMTPresent",
    "D3DKMTQueryAdapterInfo",
    "D3DKMTSetDisplayPrivateDriverFormat",
    "D3DKMTSignalSynchronizationObject",
    "D3DKMTUnlock",
    "D3DKMTWaitForSynchronizationObject",
    "EnableFeatureLevelUpgrade",
    "OpenAdapter10",
    "OpenAdapter10_2",
    "CreateDirect3D11DeviceFromDXGIDevice",
    "CreateDirect3D11SurfaceFromDXGISurface",
    "D3D11CoreCreateDevice",
    "D3D11CoreCreateLayeredDevice",
    "D3D11CoreGetLayeredDeviceSize",
    "D3D11CoreRegisterLayers",
    "D3D11On12CreateDevice",
    "D3DKMTCreateAllocation",
    "D3DKMTCreateContext",
    "D3DKMTCreateDevice",
    "D3DKMTCreateSynchronizationObject",
    "D3DKMTEscape",
    "D3DKMTGetContextSchedulingPriority",
    "D3DKMTGetDeviceState",
    "D3DKMTGetDisplayModeList",
    "D3DKMTGetMultisampleMethodList",
    "D3DKMTGetRuntimeData",
    "D3DKMTGetSharedPrimaryHandle",
    "D3DKMTLock",
    "D3DKMTOpenAdapterFromHdc",
    "D3DKMTOpenResource",
    "D3DKMTQueryAllocationResidency",
    "D3DKMTQueryResourceInfo",
    "D3DKMTRender",
    "D3DKMTSetAllocationPriority",
    "D3DKMTSetContextSchedulingPriority",
    "D3DKMTSetDisplayMode",
    "D3DKMTSetGammaRamp",
    "D3DKMTSetVidPnSourceOwner",
    "D3DKMTWaitForVerticalBlankEvent",
    "D3DPerformance_BeginEvent",
    "D3DPerformance_EndEvent",
    "D3DPerformance_GetStatus",
    "D3DPerformance_SetMarker"
};

extern "C" void* g_realD3D11Procs[kNumForwardedExports] = {};

static INIT_ONCE g_loadD3D11Once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_hookFactoryOnce = INIT_ONCE_STATIC_INIT;
static std::atomic<bool> g_factoryHooked{ false };

static HMODULE g_realD3D11 = nullptr;
static PFN_D3D11CreateDevice g_realD3D11CreateDevice = nullptr;
static PFN_D3D11CreateDeviceAndSwapChain g_realD3D11CreateDeviceAndSwapChain = nullptr;

static PFN_CreateSwapChain g_originalCreateSwapChain = nullptr;
static PFN_CreateSwapChainForHwnd g_originalCreateSwapChainForHwnd = nullptr;

static BOOL CALLBACK LoadRealD3D11Callback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t systemPath[MAX_PATH] = {};
    GetSystemDirectoryW(systemPath, MAX_PATH);
    wcscat_s(systemPath, L"\\d3d11.dll");

    g_realD3D11 = LoadLibraryW(systemPath);
    if (!g_realD3D11) {
        LOG("ERROR: Failed to load system d3d11.dll from %ls (err=%lu)", systemPath, GetLastError());
        return FALSE;
    }

    g_realD3D11CreateDevice = reinterpret_cast<PFN_D3D11CreateDevice>(
        GetProcAddress(g_realD3D11, "D3D11CreateDevice"));
    g_realD3D11CreateDeviceAndSwapChain = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        GetProcAddress(g_realD3D11, "D3D11CreateDeviceAndSwapChain"));

    for (size_t i = 0; i < kNumForwardedExports; ++i) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(g_realD3D11, kForwardedExportNames[i]));
        InterlockedExchangePointer(&g_realD3D11Procs[i], fn);
    }

    return TRUE;
}

static bool EnsureRealD3D11Loaded() {
    InitOnceExecuteOnce(&g_loadD3D11Once, LoadRealD3D11Callback, nullptr, nullptr);
    return g_realD3D11 != nullptr;
}

extern "C" void* ResolveRealD3D11Proc(size_t index) {
    if (!EnsureRealD3D11Loaded()) return nullptr;
    return (index < kNumForwardedExports) ? g_realD3D11Procs[index] : nullptr;
}

static bool ShouldForceWindowedSwapChain() {
    if (!D3D11Hook::IsGameProcess()) return false;
    if (VRAutotest::IsActive()) return true;
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    return GetVRConfig().nativeVrResolution;
}

static HRESULT WINAPI Hooked_CreateSwapChain(IDXGIFactory* pFactory, IUnknown* pDevice,
                                             DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain) {
    const bool inOpenXR = D3D11Hook::IsInOpenXRCall();
    DXGI_SWAP_CHAIN_DESC patchedDesc{};
    DXGI_SWAP_CHAIN_DESC* effectiveDesc = pDesc;
    if (!inOpenXR) {
        D3D11Hook::EnsureModReady();
        LOG("IDXGIFactory::CreateSwapChain called (%ux%u, windowed=%d)",
            pDesc ? pDesc->BufferDesc.Width : 0,
            pDesc ? pDesc->BufferDesc.Height : 0,
            pDesc ? (pDesc->Windowed ? 1 : 0) : -1);
        if (pDesc && VRAutotest::IsActive()) {
            patchedDesc = *pDesc;
            patchedDesc.Windowed = TRUE;
            uint32_t ow = 0, oh = 0;
            if (VRAutotest::GetOverrideSwapChainSize(ow, oh)) {
                patchedDesc.BufferDesc.Width = ow;
                patchedDesc.BufferDesc.Height = oh;
            }
            effectiveDesc = &patchedDesc;
            LOG("AUTOTEST: Forcing windowed swapchain %ux%u in CreateSwapChain",
                patchedDesc.BufferDesc.Width, patchedDesc.BufferDesc.Height);
        } else if (pDesc && !pDesc->Windowed && ShouldForceWindowedSwapChain()) {
            patchedDesc = *pDesc;
            patchedDesc.Windowed = TRUE;
            effectiveDesc = &patchedDesc;
            LOG("Forcing windowed swapchain in CreateSwapChain for native VR resolution");
        }
    }
    HRESULT hr = g_originalCreateSwapChain(pFactory, pDevice, effectiveDesc, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && !inOpenXR) {
        D3D11Hook::OnSwapChainCreated(*ppSwapChain);
    }
    return hr;
}

static HRESULT WINAPI Hooked_CreateSwapChainForHwnd(IDXGIFactory2* pFactory, IUnknown* pDevice, HWND hWnd,
                                                    const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                    IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) {
    const bool inOpenXR = D3D11Hook::IsInOpenXRCall();
    DXGI_SWAP_CHAIN_DESC1 patchedDesc1{};
    const DXGI_SWAP_CHAIN_DESC1* effectiveDesc1 = pDesc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC patchedFsDesc{};
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* effectiveFsDesc = pFullscreenDesc;
    if (!inOpenXR) {
        D3D11Hook::EnsureModReady();
        LOG("IDXGIFactory2::CreateSwapChainForHwnd called (%ux%u, windowed=%d)",
            pDesc ? pDesc->Width : 0,
            pDesc ? pDesc->Height : 0,
            pFullscreenDesc ? (pFullscreenDesc->Windowed ? 1 : 0) : 1);
        if (VRAutotest::IsActive()) {
            if (pFullscreenDesc) {
                patchedFsDesc = *pFullscreenDesc;
                patchedFsDesc.Windowed = TRUE;
                effectiveFsDesc = &patchedFsDesc;
            }
            uint32_t ow = 0, oh = 0;
            if (pDesc && VRAutotest::GetOverrideSwapChainSize(ow, oh)) {
                patchedDesc1 = *pDesc;
                patchedDesc1.Width = ow;
                patchedDesc1.Height = oh;
                effectiveDesc1 = &patchedDesc1;
            }
            LOG("AUTOTEST: Forcing windowed swapchain %ux%u in CreateSwapChainForHwnd",
                effectiveDesc1 ? effectiveDesc1->Width : 0,
                effectiveDesc1 ? effectiveDesc1->Height : 0);
        } else if (pFullscreenDesc && !pFullscreenDesc->Windowed && ShouldForceWindowedSwapChain()) {
            patchedFsDesc = *pFullscreenDesc;
            patchedFsDesc.Windowed = TRUE;
            effectiveFsDesc = &patchedFsDesc;
            LOG("Forcing windowed swapchain in CreateSwapChainForHwnd for native VR resolution");
        }
    }
    HRESULT hr = g_originalCreateSwapChainForHwnd(
        pFactory, pDevice, hWnd, effectiveDesc1, effectiveFsDesc, pRestrictToOutput, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && !inOpenXR) {
        D3D11Hook::OnSwapChainCreated(*ppSwapChain);
    }
    return hr;
}

static BOOL CALLBACK HookFactoryOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
    auto* pFactory = static_cast<IDXGIFactory*>(param);
    if (!pFactory) return TRUE;

    MH_Initialize();

    void** vtable = *reinterpret_cast<void***>(pFactory);
    void* pCreateSwapChain = vtable[10];
    if (MH_CreateHook(pCreateSwapChain, reinterpret_cast<void*>(Hooked_CreateSwapChain),
                      reinterpret_cast<void**>(&g_originalCreateSwapChain)) == MH_OK) {
        MH_EnableHook(pCreateSwapChain);
        LOG("Hooked IDXGIFactory::CreateSwapChain (%p)", pCreateSwapChain);
    }

    IDXGIFactory2* pFactory2 = nullptr;
    if (SUCCEEDED(pFactory->QueryInterface(IID_PPV_ARGS(&pFactory2))) && pFactory2) {
        void** vtable2 = *reinterpret_cast<void***>(pFactory2);
        void* pCreateSwapChainForHwnd = vtable2[15];
        if (MH_CreateHook(pCreateSwapChainForHwnd, reinterpret_cast<void*>(Hooked_CreateSwapChainForHwnd),
                          reinterpret_cast<void**>(&g_originalCreateSwapChainForHwnd)) == MH_OK) {
            MH_EnableHook(pCreateSwapChainForHwnd);
            LOG("Hooked IDXGIFactory2::CreateSwapChainForHwnd (%p)", pCreateSwapChainForHwnd);
        }
        pFactory2->Release();
    }

    return TRUE;
}

static void InterceptFromDevice(ID3D11Device* device) {
    if (!device || !D3D11Hook::IsGameProcess() || D3D11Hook::IsInOpenXRCall()) return;

    D3D11Hook::EnsureModReady();

    ID3D11DeviceContext* immCtx = nullptr;
    device->GetImmediateContext(&immCtx);
    D3D11Hook::OnDeviceCreated(device, immCtx);
    if (immCtx) {
        immCtx->Release();
    }

    if (g_factoryHooked.load(std::memory_order_acquire)) return;

    IDXGIDevice* pDXGIDevice = nullptr;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&pDXGIDevice))) && pDXGIDevice) {
        IDXGIAdapter* pAdapter = nullptr;
        if (SUCCEEDED(pDXGIDevice->GetAdapter(&pAdapter)) && pAdapter) {
            IDXGIFactory* pFactory = nullptr;
            if (SUCCEEDED(pAdapter->GetParent(IID_PPV_ARGS(&pFactory))) && pFactory) {
                InitOnceExecuteOnce(&g_hookFactoryOnce, HookFactoryOnceCallback, pFactory, nullptr);
                g_factoryHooked.store(true, std::memory_order_release);
                pFactory->Release();
            }
            pAdapter->Release();
        }
        pDXGIDevice->Release();
    }
}

extern "C" {

HRESULT WINAPI Proxy_D3D11CreateDevice(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext)
{
    if (!EnsureRealD3D11Loaded() || !g_realD3D11CreateDevice) return E_FAIL;
    D3D11Hook::EnsureModReady();

    HRESULT hr = g_realD3D11CreateDevice(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels,
        SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        InterceptFromDevice(*ppDevice);
    }
    return hr;
}

HRESULT WINAPI Proxy_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext)
{
    if (!EnsureRealD3D11Loaded() || !g_realD3D11CreateDeviceAndSwapChain) return E_FAIL;
    D3D11Hook::EnsureModReady();

    DXGI_SWAP_CHAIN_DESC patchedDesc{};
    const DXGI_SWAP_CHAIN_DESC* effectiveDesc = pSwapChainDesc;
    if (!D3D11Hook::IsInOpenXRCall() && pSwapChainDesc && VRAutotest::IsActive()) {
        patchedDesc = *pSwapChainDesc;
        patchedDesc.Windowed = TRUE;
        uint32_t ow = 0, oh = 0;
        if (VRAutotest::GetOverrideSwapChainSize(ow, oh)) {
            patchedDesc.BufferDesc.Width = ow;
            patchedDesc.BufferDesc.Height = oh;
        }
        effectiveDesc = &patchedDesc;
        LOG("AUTOTEST: Forcing windowed swapchain %ux%u in D3D11CreateDeviceAndSwapChain",
            patchedDesc.BufferDesc.Width, patchedDesc.BufferDesc.Height);
    } else if (!D3D11Hook::IsInOpenXRCall() && pSwapChainDesc && !pSwapChainDesc->Windowed && ShouldForceWindowedSwapChain()) {
        patchedDesc = *pSwapChainDesc;
        patchedDesc.Windowed = TRUE;
        effectiveDesc = &patchedDesc;
        LOG("Forcing windowed swapchain in D3D11CreateDeviceAndSwapChain for native VR resolution");
    }

    HRESULT hr = g_realD3D11CreateDeviceAndSwapChain(
        pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels,
        SDKVersion, effectiveDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    if (SUCCEEDED(hr) && !D3D11Hook::IsInOpenXRCall()) {
        if (ppDevice && *ppDevice) {
            InterceptFromDevice(*ppDevice);
        }
        if (ppSwapChain && *ppSwapChain) {
            D3D11Hook::OnSwapChainCreated(*ppSwapChain);
        }
    }
    return hr;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        D3D11Hook::Shutdown(lpvReserved != nullptr);
        if (lpvReserved == nullptr && g_realD3D11) {
            FreeLibrary(g_realD3D11);
            g_realD3D11 = nullptr;
        }
    }
    return TRUE;
}
