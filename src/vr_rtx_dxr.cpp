#include "vr_rtx_internal.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

// DXR-only embedded precompiled DXIL SM 6.5 shader bytecodes
#include "shaders/CS_DxrExtractLights.h"
#include "shaders/CS_DxrBuildMesh.h"
#include "shaders/CS_DxrScrollCache.h"
#include "shaders/CS_DxrInjectCache.h"
#include "shaders/CS_DxrTrace.h"
#include "shaders/CS_DxrClassifyReflTiles.h"
#include "shaders/CS_DxrTraceRefl.h"

namespace VRRtxInternal {

void RtxEngine::waitDxrIdle() {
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

void RtxEngine::releaseSharedReflTargets() {
    waitDxrIdle();
    SafeRelease(eye0ReflHi12);
    SafeRelease(eye0NdRefl12);
    eye0ReflSnapValid = false;
    eye0ReflW = eye0ReflH = 0;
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

void RtxEngine::releaseSharedTargets() {
    releaseSharedReflTargets();
    waitDxrIdle();
    SafeRelease(eye0Vis12);
    SafeRelease(eye0Gi12);
    SafeRelease(eye0Nd12);
    eye0DxrSnapValid = false;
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

void RtxEngine::resetDxrWorldProtos() {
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
    radCacheValid = false;
    eye0DxrSnapValid = false;
    eye0ReflSnapValid = false;
}

void RtxEngine::releaseDxr(bool unloadDll) {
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
    SafeRelease(s12Atlas);
    openedAtlasEpoch = 0;
    SafeRelease(dummyTex12);
    SafeRelease(radCache12[0]);
    SafeRelease(radCache12[1]);
    radCacheValid = false;
    SafeRelease(reflTileCountInit);
    SafeRelease(reflTileCountBuf);
    SafeRelease(reflActiveTilesBuf);
    SafeRelease(cmdSigDispatch);
    SafeRelease(psoTraceRefl);
    SafeRelease(psoClassifyRefl);
    SafeRelease(psoTrace);
    SafeRelease(psoInjectCache);
    SafeRelease(psoScrollCache);
    SafeRelease(psoBuild);
    SafeRelease(psoExtract);
    SafeRelease(rsTraceRefl);
    SafeRelease(rsClassifyRefl);
    SafeRelease(rsTrace);
    SafeRelease(rsInjectCache);
    SafeRelease(rsScrollCache);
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
    hasSnapCam = false;
    meshW = meshH = 0;
    for (auto& s : slotFence) s = 0;
    fenceVal = 0;
    frameSlot = 0;
}

void RtxEngine::probeCapabilities(ID3D11Device* dev) {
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

    SetDxrProbeStatus(hasDxr, gpuName);
    LOG("RTX Probe: GPU='%s', DXR_1_1=%d (Standard TMVS & 3D Voxel GI available on all GPUs)",
        gpuName, hasDxr ? 1 : 0);
}

bool RtxEngine::initDxr() {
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

    // 4. Root signatures (ExtractLights, BuildMesh, Trace, TraceRefl)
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

    // ScrollCache RS: [0] CBV b0, [1] SRV t0 (prev 3D), [2] UAV u0 (cur 3D)
    {
        D3D12_DESCRIPTOR_RANGE rSrv{};
        rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rSrv.NumDescriptors = 1;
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
        if (!makeRS(rsd, &rsScrollCache)) {
            dxrFailed = true;
            return false;
        }
    }

    // InjectCache RS: [0] CBV b0, [1] SRV table t0..t2 (nd, col, prevGi), [2] UAV u0 (cur 3D)
    {
        D3D12_DESCRIPTOR_RANGE rSrv{};
        rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rSrv.NumDescriptors = 3;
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
        if (!makeRS(rsd, &rsInjectCache)) {
            dxrFailed = true;
            return false;
        }
    }

    // ClassifyReflTiles RS: [0] CBV b0, [1] SRV table t0..t1 (ndRefl, matRefl), [2] UAV table u0..u2 (reflHiOut, activeTiles, tileCount)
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
        if (!makeRS(rsd, &rsClassifyRefl)) {
            dxrFailed = true;
            return false;
        }
    }

    // Trace RS: [0] CBV b0, [1] Root SRV t0 (TLAS), [2] SRV table t1..t17, [3] UAV table u0..u2, static samplers s0..s2
    {
        D3D12_DESCRIPTOR_RANGE rSrv{};
        rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rSrv.NumDescriptors = 17;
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

        D3D12_STATIC_SAMPLER_DESC samps[3] = {};
        // s0: equirect sky wrap-U, clamp-V
        samps[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[0].MaxLOD = D3D12_FLOAT32_MAX;
        samps[0].ShaderRegister = 0;
        samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // s1: diffuse atlas clamp (prevents cross-tile bleeding)
        samps[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[1].MaxLOD = D3D12_FLOAT32_MAX;
        samps[1].ShaderRegister = 1;
        samps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        // s2: toroidal 3D radiance cache wrap
        samps[2].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[2].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[2].MaxLOD = D3D12_FLOAT32_MAX;
        samps[2].ShaderRegister = 2;
        samps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 4;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 3;
        rsd.pStaticSamplers = samps;
        if (!makeRS(rsd, &rsTrace)) {
            dxrFailed = true;
            return false;
        }
    }

    // TraceRefl RS: [0] CBV b0, [1] Root SRV t0 (TLAS), [2] SRV table t1..t17, [3] UAV table u0, static samplers s0..s2
    {
        D3D12_DESCRIPTOR_RANGE rSrv{};
        rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rSrv.NumDescriptors = 17;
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

        D3D12_STATIC_SAMPLER_DESC samps[3] = {};
        samps[0].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[0].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[0].MaxLOD = D3D12_FLOAT32_MAX;
        samps[0].ShaderRegister = 0;
        samps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samps[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[1].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samps[1].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[1].MaxLOD = D3D12_FLOAT32_MAX;
        samps[1].ShaderRegister = 1;
        samps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samps[2].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samps[2].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        samps[2].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samps[2].MaxLOD = D3D12_FLOAT32_MAX;
        samps[2].ShaderRegister = 2;
        samps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 4;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 3;
        rsd.pStaticSamplers = samps;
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
    pd.pRootSignature = rsScrollCache;
    pd.CS = { g_CS_DxrScrollCache, sizeof(g_CS_DxrScrollCache) };
    if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoScrollCache)))) {
        LOG("RTX DXR: CreateComputePipelineState (ScrollCache) failed");
        dxrFailed = true;
        return false;
    }
    pd.pRootSignature = rsInjectCache;
    pd.CS = { g_CS_DxrInjectCache, sizeof(g_CS_DxrInjectCache) };
    if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoInjectCache)))) {
        LOG("RTX DXR: CreateComputePipelineState (InjectCache) failed");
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
    pd.pRootSignature = rsClassifyRefl;
    pd.CS = { g_CS_DxrClassifyReflTiles, sizeof(g_CS_DxrClassifyReflTiles) };
    if (FAILED(d12Dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psoClassifyRefl)))) {
        LOG("RTX DXR: CreateComputePipelineState (ClassifyReflTiles) failed");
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

    // Dispatch indirect command signature for compacted reflection tiles
    {
        D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
        argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC csd{};
        csd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        csd.NumArgumentDescs = 1;
        csd.pArgumentDescs = &argDesc;
        if (FAILED(d12Dev->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&cmdSigDispatch)))) {
            LOG("RTX DXR: CreateCommandSignature (Dispatch) failed");
            dxrFailed = true;
            return false;
        }
    }

    // 6. Descriptor heap (4 frame slots x kDescsPerSlot descriptors)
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

    // Upload CBs & Instance Descs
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

    // 8. Live Slot 0 fallback (kBlasSlots == 1) + Real 3D World static pool + Dynamic skinned car pool + AS + Scratch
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
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &scratchBuf) ||
        !makeBuf(UINT64(kMaxReflTiles) * sizeof(uint32_t), D3D12_HEAP_TYPE_DEFAULT,
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &reflActiveTilesBuf) ||
        !makeBuf(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                 D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, &reflTileCountBuf) ||
        !makeBuf(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                 D3D12_RESOURCE_STATE_GENERIC_READ, &reflTileCountInit)) {
        dxrFailed = true;
        return false;
    }
    {
        UINT8* initPtr = nullptr;
        D3D12_RANGE zR{ 0, 0 };
        if (SUCCEEDED(reflTileCountInit->Map(0, &zR, reinterpret_cast<void**>(&initPtr))) && initPtr) {
            const uint32_t initArgs[4] = { 0u, 1u, 1u, 0u };
            std::memcpy(initPtr, initArgs, sizeof(initArgs));
            reflTileCountInit->Unmap(0, nullptr);
        }
    }

    // Create 1x1 dummy texture + 2x toroidal 64x32x64 RGBA16F 3D World-Space Radiance Cache (~2 MB VRAM)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dDesc{};
        dDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dDesc.Width = 1;
        dDesc.Height = 1;
        dDesc.DepthOrArraySize = 1;
        dDesc.MipLevels = 1;
        dDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dDesc.SampleDesc.Count = 1;
        dDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dDesc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&dummyTex12)))) {
            dxrFailed = true;
            return false;
        }
        D3D12_RESOURCE_DESC rcDesc{};
        rcDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        rcDesc.Width = kRadCacheX;
        rcDesc.Height = kRadCacheY;
        rcDesc.DepthOrArraySize = kRadCacheZ;
        rcDesc.MipLevels = 1;
        rcDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rcDesc.SampleDesc.Count = 1;
        rcDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rcDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rcDesc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&radCache12[0]))) ||
            FAILED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rcDesc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&radCache12[1])))) {
            dxrFailed = true;
            return false;
        }
        radCacheIdx = 0;
        radCacheValid = false;
    }

    dxrReady = true;
    LOG("RTX DXR: Hardware DXR Tier 1.1 (RayQuery + Real 3D World) initialized on '%s' (TLAS=%u insts %.2f MB, fallbackBLAS=%u %.2f MB, worldPool=%.1f MB, dynBLAS=%.2f MB, scratch=%.2f MB)",
        gpuName, kMaxTlasInstances, double(tlasSize) / (1024.0 * 1024.0),
        kBlasSlots, double(posBytes + attrBytes + idxBytes + blasSize * kBlasSlots) / (1024.0 * 1024.0),
        double(wVertsBytes + wIdxBytes) / (1024.0 * 1024.0),
        double(dynBlasSize) / (1024.0 * 1024.0), double(scratchSize) / (1024.0 * 1024.0));
    return true;
}

bool RtxEngine::ensureSharedTargets(UINT hw, UINT hh, DXGI_FORMAT ndFmt, DXGI_FORMAT colFmt) {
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
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        auto createD12Snap = [&](DXGI_FORMAT fmt, ID3D12Resource** out) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = hw;
            rd.Height = hh;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = fmt;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            return SUCCEEDED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(out)));
        };
        ok &= createD12Snap(ndFmt, &eye0Nd12);
        ok &= createD12Snap(DXGI_FORMAT_R16G16B16A16_FLOAT, &eye0Gi12);
        ok &= createD12Snap(DXGI_FORMAT_R8G8B8A8_UNORM, &eye0Vis12);
        eye0DxrSnapValid = false;
    }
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

bool RtxEngine::ensureSharedReflTargets(UINT rw, UINT rh) {
    if (sharedReflW == rw && sharedReflH == rh &&
        s11NdRefl && s11ColRefl && s11MatRefl && s11ReflHiOut && s11ReflHiSrv &&
        s12NdRefl && s12ColRefl && s12MatRefl && s12ReflHiOut &&
        eye0NdRefl12 && eye0ReflHi12) {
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
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        auto createD12ReflSnap = [&](ID3D12Resource** out) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = rw;
            rd.Height = rh;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            return SUCCEEDED(d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(out)));
        };
        ok &= createD12ReflSnap(&eye0NdRefl12);
        ok &= createD12ReflSnap(&eye0ReflHi12);
        eye0ReflSnapValid = false;
        eye0ReflW = eye0ReflH = 0;
    }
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

bool RtxEngine::runDxrMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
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

    // Lazily open shared 2048x2048 diffuse texture atlas from VRRtxScene (zero per-frame overhead)
    const uint64_t atlasEpoch = VRRtxScene::GetDiffuseAtlasDevEpoch();
    if (atlasEpoch != openedAtlasEpoch) {
        if (s12Atlas) {
            waitDxrIdle();
            SafeRelease(s12Atlas);
        }
        openedAtlasEpoch = 0;
        if (atlasEpoch != 0) {
            HANDLE hAtlas = nullptr;
            uint64_t gotEpoch = 0;
            if (VRRtxScene::CreateDiffuseAtlasSharedHandle(hAtlas, gotEpoch) && hAtlas) {
                HRESULT ahr = d12Dev->OpenSharedHandle(hAtlas, IID_PPV_ARGS(&s12Atlas));
                CloseHandle(hAtlas);
                if (SUCCEEDED(ahr) && s12Atlas) {
                    openedAtlasEpoch = gotEpoch;
                    LOG("RTX DXR: Opened shared 2048x2048 diffuse texture atlas (epoch=%llu)",
                        static_cast<unsigned long long>(gotEpoch));
                } else {
                    SafeRelease(s12Atlas);
                }
            }
        }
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

    const bool isDualEyeVr = (in.eye == 1) || (hasSeenEye1 && (runSeq - lastEye1Seq) <= 6ull);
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
        const uint32_t maxInst = isDualEyeVr
            ? ((s.quality == 0) ? 320u : ((s.quality == 1) ? 576u : 896u))
            : ((s.quality == 0) ? 384u : ((s.quality == 1) ? 768u : 1408u));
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

    auto writeTexSRV3D = [&](UINT i, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture3D.MipLevels = 1;
        d12Dev->CreateShaderResourceView(res, &d, cpuHandle(i));
    };
    auto writeTexUAV3D = [&](UINT i, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        d.Texture3D.MipSlice = 0;
        d.Texture3D.FirstWSlice = 0;
        d.Texture3D.WSize = kRadCacheZ;
        d12Dev->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(i));
    };

    const int prevCacheIdx = radCacheIdx;
    const bool doUpdateCache = (in.eye == 0) && (!radCacheValid || (in.frameIndex & 1u) == 0u);
    const int curCacheIdx = doUpdateCache ? (1 - radCacheIdx) : radCacheIdx;
    const bool prevCacheOk = radCacheValid && in.temporalValid;
    ID3D12Resource* atlasOrDummy = s12Atlas ? s12Atlas : dummyTex12;
    const bool hasAtlas = (s12Atlas != nullptr);

    // ExtractLights (t0..t1, u0=slot5) & BuildMesh (t0..t1, u0..u2=slots2..4)
    writeTexSRV(0, s12Nd, ndDesc.Format);
    writeTexSRV(1, s12Col, colFmt);
    writeBufUAV(2, allPos, kBlasSlots * kMaxVerts * 3u, 4u);
    writeBufUAV(3, allAttr, kBlasSlots * kMaxVerts, 32u);
    writeBufUAV(4, allIndices, kBlasSlots * kMaxIndices, 4u);
    writeBufUAV(5, worldLightBuf, kMaxWorldLights, sizeof(VRRtxWorldLight));

    // Trace table (t1..t17 = slots 6..22, u0..u2 = slots 23..25)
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
    writeTexSRV(18, atlasOrDummy, DXGI_FORMAT_R8G8B8A8_UNORM);
    writeTexSRV3D(19, radCache12[curCacheIdx], DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexSRV(20, eye0Nd12, ndDesc.Format);
    writeTexSRV(21, eye0Gi12, DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexSRV(22, eye0Vis12, DXGI_FORMAT_R8G8B8A8_UNORM);
    writeTexUAV(23, s12GiOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexUAV(24, s12ReflOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexUAV(25, s12HeadVis, DXGI_FORMAT_R8G8B8A8_UNORM);

    // High-res TraceRefl table (t1..t15 = slots 26..40, u0 = slot 41) + ClassifyRefl (42..46)
    if (doHiRefl) {
        writeTexSRV(26, s12NdRefl, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexSRV(27, s12ColRefl, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeBufSRV(28, allAttr, kBlasSlots * kMaxVerts, 32u);
        writeBufSRV(29, allIndices, kBlasSlots * kMaxIndices, 4u);
        writeTexSRV(30, s12MatRefl, DXGI_FORMAT_R8G8B8A8_UNORM);
        writeBufSRV(31, worldLightBuf, kMaxWorldLights, sizeof(VRRtxWorldLight));
        writeBufSRV(32, worldVertsBuf, VRRtxScene::kMaxTotalPoolVerts, sizeof(VRRtxWorldVert));
        writeBufSRV(33, worldIndicesBuf, VRRtxScene::kMaxTotalPoolIndices, sizeof(uint32_t));
        writeBufSRV(34, worldGeoDescBuf, kMaxStaticProtos, sizeof(VRRtxWorldGeoDesc));
        writeBufSRV(35, dynVertsBuf, VRRtxScene::kMaxDynVerts, sizeof(VRRtxWorldVert));
        writeBufSRV(36, dynIndicesBuf, VRRtxScene::kMaxDynIndices, sizeof(uint32_t));
        writeTexSRV(37, s12Sky360, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexSRV(38, atlasOrDummy, DXGI_FORMAT_R8G8B8A8_UNORM);
        writeTexSRV3D(39, radCache12[curCacheIdx], DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeBufSRV(40, reflActiveTilesBuf, kMaxReflTiles, sizeof(uint32_t));
        writeTexSRV(41, eye0NdRefl12, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexSRV(42, eye0ReflHi12, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexUAV(43, s12ReflHiOut, DXGI_FORMAT_R16G16B16A16_FLOAT);

        writeTexSRV(44, s12NdRefl, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeTexSRV(45, s12MatRefl, DXGI_FORMAT_R8G8B8A8_UNORM);
        writeTexUAV(46, s12ReflHiOut, DXGI_FORMAT_R16G16B16A16_FLOAT);
        writeBufUAV(47, reflActiveTilesBuf, kMaxReflTiles, sizeof(uint32_t));
        writeBufUAV(48, reflTileCountBuf, 4, sizeof(uint32_t));
    }

    // Radiance Cache scroll (49->50) & inject (51..53->54)
    writeTexSRV3D(49, radCache12[prevCacheIdx], DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexUAV3D(50, radCache12[curCacheIdx], DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexSRV(51, s12Nd, ndDesc.Format);
    writeTexSRV(52, s12Col, colFmt);
    writeTexSRV(53, eye0Gi12, DXGI_FORMAT_R16G16B16A16_FLOAT);
    writeTexUAV3D(54, radCache12[curCacheIdx], DXGI_FORMAT_R16G16B16A16_FLOAT);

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
    cb.reflControl[1] = isDualEyeVr ? 1.0f : 0.0f;
    cb.reflControl[2] = (doHiRefl && in.eye == 1 && eye0CamValid && eye0ReflSnapValid &&
                         (runSeq - eye0RunSeq) == 1ull && reflW == eye0ReflW && reflH == eye0ReflH) ? 1.0f : 0.0f;
    // Eye 0 W2C + Proj for Eye 1 stereo reprojection (plus toroidal 3D radiance cache origin)
    std::memcpy(cb.eye0W2C0, eye0W2C + 0, 16);
    std::memcpy(cb.eye0W2C1, eye0W2C + 4, 16);
    std::memcpy(cb.eye0W2C2, eye0W2C + 8, 16);
    std::memcpy(cb.eye0Proj, eye0Proj, 16);
    const float radOrigin[3] = {
        std::floor(camPos[0] / (kRadCacheCellSize * 4.0f)) * 4.0f,
        std::floor(camPos[1] / (kRadCacheCellSize * 4.0f)) * 4.0f,
        std::floor(camPos[2] / (kRadCacheCellSize * 4.0f)) * 4.0f
    };
    cb.radCacheOrigin[0] = radOrigin[0];
    cb.radCacheOrigin[1] = radOrigin[1];
    cb.radCacheOrigin[2] = radOrigin[2];
    cb.radCacheOrigin[3] = kRadCacheCellSize;
    cb.rtx2Flags[0] = (in.eye == 1 && eye0CamValid && eye0DxrSnapValid && (runSeq - eye0RunSeq) == 1ull && in.halfW == eye0W && in.halfH == eye0H) ? 1.0f : 0.0f;
    cb.rtx2Flags[1] = hasAtlas ? 1.0f : 0.0f;
    cb.rtx2Flags[2] = (radCacheValid || doUpdateCache) ? 1.0f : 0.0f;
    cb.rtx2Flags[3] = prevCacheOk ? 1.0f : 0.0f;

    // Pack prevRadOrigin inside cbOffset1 (for CS_DxrScrollCache)
    DxrCBData cbScroll = cb;
    cbScroll.eye0W2C0[0] = prevRadOrigin[0];
    cbScroll.eye0W2C0[1] = prevRadOrigin[1];
    cbScroll.eye0W2C0[2] = prevRadOrigin[2];
    cbScroll.eye0W2C0[3] = prevCacheOk ? 1.0f : 0.0f;
    cbScroll.eye0W2C1[0] = eye0DxrSnapValid ? 1.0f : 0.0f;

    const UINT64 cbOffset0 = UINT64(slot) * 2ull * kCbSlice;
    const UINT64 cbOffset1 = cbOffset0 + kCbSlice;
    std::memcpy(cbMapped + cbOffset0, &cb, sizeof(cb));
    std::memcpy(cbMapped + cbOffset1, &cbScroll, sizeof(cbScroll));
    const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr0 = cbUpload->GetGPUVirtualAddress() + cbOffset0;
    const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr1 = cbUpload->GetGPUVirtualAddress() + cbOffset1;

    // Record D3D12 command list
    {
        static bool s_loggedDevRem = false;
        const HRESULT rr = d12Dev->GetDeviceRemovedReason();
        if (rr != S_OK) {
            if (!s_loggedDevRem) {
                s_loggedDevRem = true;
                LOG("RTX DXR ERROR: DeviceRemovedReason=0x%08X", static_cast<unsigned>(rr));
            }
            return false;
        }
    }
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
    D3D12_RESOURCE_BARRIER enterBars[12];
    UINT nEnter = 0;
    enterBars[nEnter++] = trans(s12Nd, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    enterBars[nEnter++] = trans(s12Col, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    enterBars[nEnter++] = trans(s12Mat, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    enterBars[nEnter++] = trans(s12Sky360, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (s12Atlas) {
        enterBars[nEnter++] = trans(s12Atlas, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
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

    // On Eye 0: optional Slot 0 fallback G-Buffer BLAS only when real3d < 8 instances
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

    // 3b. Update toroidal 3D World-Space Radiance Cache (scroll + inject live HDR + prev Eye 0 GI) once per frame on Eye 0
    if (doUpdateCache) {
        D3D12_RESOURCE_BARRIER rcIn = trans(radCache12[curCacheIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmdList->ResourceBarrier(1, &rcIn);

        cmdList->SetComputeRootSignature(rsScrollCache);
        cmdList->SetPipelineState(psoScrollCache);
        cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr1);
        cmdList->SetComputeRootDescriptorTable(1, gpuHandle(49));
        cmdList->SetComputeRootDescriptorTable(2, gpuHandle(50));
        cmdList->Dispatch(kRadCacheX / 4u, kRadCacheY / 4u, kRadCacheZ / 4u);

        D3D12_RESOURCE_BARRIER rcUav = uavBar(radCache12[curCacheIdx]);
        cmdList->ResourceBarrier(1, &rcUav);

        cmdList->SetComputeRootSignature(rsInjectCache);
        cmdList->SetPipelineState(psoInjectCache);
        cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr1);
        cmdList->SetComputeRootDescriptorTable(1, gpuHandle(51));
        cmdList->SetComputeRootDescriptorTable(2, gpuHandle(54));
        const UINT qx = (in.halfW + 1u) / 2u;
        const UINT qy = (in.halfH + 1u) / 2u;
        cmdList->Dispatch((qx + 7u) / 8u, (qy + 7u) / 8u, 1);

        D3D12_RESOURCE_BARRIER rcOut = trans(radCache12[curCacheIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &rcOut);
        radCacheIdx = curCacheIdx;
        prevRadOrigin[0] = radOrigin[0];
        prevRadOrigin[1] = radOrigin[1];
        prevRadOrigin[2] = radOrigin[2];
        radCacheValid = true;
    }

    // 4. Hardware DXR Tier 1.1 Inline RayQuery Dispatch
    cmdList->SetComputeRootSignature(rsTrace);
    cmdList->SetPipelineState(psoTrace);
    cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
    cmdList->SetComputeRootShaderResourceView(1, tlasBuf->GetGPUVirtualAddress());
    cmdList->SetComputeRootDescriptorTable(2, gpuHandle(6));
    cmdList->SetComputeRootDescriptorTable(3, gpuHandle(23));
    cmdList->Dispatch((in.halfW + 7u) / 8u, (in.halfH + 7u) / 8u, 1);

    // 4a. On Eye 0, snapshot ND/GI/Vis for Eye 1 stereo reprojection + next-frame radiance cache bounce
    if (in.eye == 0) {
        D3D12_RESOURCE_BARRIER preSnap[6] = {
            trans(s12Nd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
            trans(s12GiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
            trans(s12HeadVis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
            trans(eye0Nd12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
            trans(eye0Gi12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
            trans(eye0Vis12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
        };
        cmdList->ResourceBarrier(6, preSnap);
        cmdList->CopyResource(eye0Nd12, s12Nd);
        cmdList->CopyResource(eye0Gi12, s12GiOut);
        cmdList->CopyResource(eye0Vis12, s12HeadVis);
        D3D12_RESOURCE_BARRIER postSnap[6] = {
            trans(s12Nd, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            trans(s12GiOut, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            trans(s12HeadVis, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            trans(eye0Nd12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            trans(eye0Gi12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            trans(eye0Vis12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        };
        cmdList->ResourceBarrier(6, postSnap);
        eye0DxrSnapValid = true;
    }

    // 4b. Dedicated High-Res Reflection Dispatch with 8x8 Tile Compaction (ExecuteIndirect)
    if (doHiRefl) {
        D3D12_RESOURCE_BARRIER resetCnt = trans(reflTileCountBuf, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
        cmdList->ResourceBarrier(1, &resetCnt);
        cmdList->CopyBufferRegion(reflTileCountBuf, 0, reflTileCountInit, 0, sizeof(D3D12_DISPATCH_ARGUMENTS));
        D3D12_RESOURCE_BARRIER clsIn[2] = {
            trans(reflTileCountBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            trans(reflActiveTilesBuf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        };
        cmdList->ResourceBarrier(2, clsIn);

        cmdList->SetComputeRootSignature(rsClassifyRefl);
        cmdList->SetPipelineState(psoClassifyRefl);
        cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
        cmdList->SetComputeRootDescriptorTable(1, gpuHandle(44));
        cmdList->SetComputeRootDescriptorTable(2, gpuHandle(46));
        cmdList->Dispatch((reflW + 7u) / 8u, (reflH + 7u) / 8u, 1);

        D3D12_RESOURCE_BARRIER clsOut[3] = {
            uavBar(s12ReflHiOut),
            trans(reflTileCountBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
            trans(reflActiveTilesBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        };
        cmdList->ResourceBarrier(3, clsOut);

        cmdList->SetComputeRootSignature(rsTraceRefl);
        cmdList->SetPipelineState(psoTraceRefl);
        cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr0);
        cmdList->SetComputeRootShaderResourceView(1, tlasBuf->GetGPUVirtualAddress());
        cmdList->SetComputeRootDescriptorTable(2, gpuHandle(26));
        cmdList->SetComputeRootDescriptorTable(3, gpuHandle(43));
        cmdList->ExecuteIndirect(cmdSigDispatch, 1, reflTileCountBuf, 0, nullptr, 0);

        // Snapshot Eye 0 high-res reflections & ND for rough-reflection stereo reprojection on Eye 1
        if (in.eye == 0) {
            D3D12_RESOURCE_BARRIER preReflSnap[4] = {
                trans(s12NdRefl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
                trans(s12ReflHiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                trans(eye0NdRefl12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                trans(eye0ReflHi12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)
            };
            cmdList->ResourceBarrier(4, preReflSnap);
            cmdList->CopyResource(eye0NdRefl12, s12NdRefl);
            cmdList->CopyResource(eye0ReflHi12, s12ReflHiOut);
            D3D12_RESOURCE_BARRIER postReflSnap[4] = {
                trans(s12NdRefl, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                trans(s12ReflHiOut, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                trans(eye0NdRefl12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                trans(eye0ReflHi12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            };
            cmdList->ResourceBarrier(4, postReflSnap);
            eye0ReflSnapValid = true;
            eye0ReflW = reflW;
            eye0ReflH = reflH;
        }
    }

    // Restore resource states (shared textures MUST return to COMMON before D3D12 Signal!)
    D3D12_RESOURCE_BARRIER exitBars[15];
    UINT nExit = 0;
    exitBars[nExit++] = trans(s12Nd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    exitBars[nExit++] = trans(s12Col, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    exitBars[nExit++] = trans(s12Mat, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    exitBars[nExit++] = trans(s12Sky360, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (s12Atlas) {
        exitBars[nExit++] = trans(s12Atlas, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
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

    const HRESULT closeHr = cmdList->Close();
    if (FAILED(closeHr)) {
        LOG("RTX DXR ERROR: cmdList->Close() failed (hr=0x%08X)", static_cast<unsigned>(closeHr));
        return false;
    }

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

} // namespace VRRtxInternal
