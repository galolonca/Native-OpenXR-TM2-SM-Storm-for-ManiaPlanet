#include "vr_rtx_internal.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

// Shared D3D11 embedded precompiled shader bytecodes (no voxel-only or DXR-only headers)
#include "shaders/VS_RtxFull.h"
#include "shaders/CS_RtxDownsampleLit.h"
#include "shaders/CS_RtxDenoise.h"
#include "shaders/CS_RtxAtrous.h"
#include "shaders/CS_RtxPrepRefl.h"
#include "shaders/CS_RtxDenoiseRefl.h"
#include "shaders/CS_RtxAtrousRefl.h"
#include "shaders/PS_RtxComposite.h"

namespace {

// =================================================================================
// Thread-safe settings & status (NEVER locks GetVRConfigMutex()!)
// =================================================================================
std::mutex g_rtxSettingsMutex;
VRRtxSettings g_settings{};
std::atomic<int> g_activeModeAtomic{ 0 };
std::atomic<bool> g_forceSelfTestLog{ false };

std::mutex g_rtxStatusMutex;
VRRtxStatus g_status{};

} // namespace

namespace VRRtxInternal {

bool Tex2D::create(ID3D11Device* dev, UINT width, UINT height, DXGI_FORMAT f) {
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

void Tex2D::release() {
    SafeRelease(uav);
    SafeRelease(srv);
    SafeRelease(tex);
    w = h = 0;
    fmt = DXGI_FORMAT_UNKNOWN;
}

bool Tex3D::create(ID3D11Device* dev, UINT width, UINT height, UINT depth) {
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

void Tex3D::release() {
    SafeRelease(uav);
    SafeRelease(srv);
    SafeRelease(tex);
    w = h = d = 0;
}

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

void SetDxrProbeStatus(bool hasDxr, const char* gpuName) {
    std::lock_guard<std::mutex> lk(g_rtxStatusMutex);
    g_status.dxrProbed = true;
    g_status.dxrSupported = hasDxr;
    if (gpuName && gpuName[0] != '\0') {
        snprintf(g_status.gpuName, sizeof(g_status.gpuName), "%s", gpuName);
    }
}

bool ConsumeForceSelfTestLog() {
    return g_forceSelfTestLog.exchange(false, std::memory_order_acq_rel);
}

RtxEngine& GetEngine() {
    static RtxEngine* s_eng = new RtxEngine();
    return *s_eng;
}

float RtxEngine::computeBlackHoleStrength(const float* fc) {
    if (!fc) return 0.0f;
    const int skyMode = static_cast<int>(std::lround(fc[20 * 4 + 0]));
    const float bhSize = fc[40 * 4 + 3];
    if (bhSize <= 0.0f) return 0.0f;
    const float sz = std::clamp(bhSize, 0.0f, 1.5f);
    if (skyMode == 3) return std::clamp(0.50f + 0.55f * sz, 0.50f, 1.35f);
    if (skyMode == 5) return std::clamp(0.35f + 0.35f * sz, 0.35f, 0.85f);
    return 0.0f;
}

float RtxEngine::halfToFloat(uint16_t h) {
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

void RtxEngine::unbindCompute(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* nullSrvs[12] = {};
    ID3D11UnorderedAccessView* nullUavs[4] = {};
    ctx->CSSetShaderResources(0, 12, nullSrvs);
    ctx->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0);
}

void RtxEngine::releaseReflTargets() {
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

void RtxEngine::releaseTargets() {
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
    eye0NdVox.release();
    eye0GiVox.release();
    eye0VisVox.release();
    eye0CamValid = false;
    eye0W = eye0H = 0;
    curHalfW = curHalfH = 0;
    hasPrevCarPos = false;
    carMoveFactor = 0.0f;
    voxHistValid = false;
    validBlasMask = 0;
    hasSnapCam = false;
    loggedCfgKey = 0;
}

void RtxEngine::releaseAll(bool processTerminating) {
    if (!processTerminating) {
        releaseTargets();
        releaseVoxel();
        releaseVoxelShaders();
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
        SafeRelease(csPrepRefl);
        SafeRelease(csAtrous);
        SafeRelease(csDenoise);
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

bool RtxEngine::ensureBase(ID3D11Device* dev) {
    if (d11Dev != dev) {
        releaseAll(false);
        d11Dev = dev;
        d11Dev->AddRef();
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
    ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxDenoise, sizeof(g_CS_RtxDenoise), nullptr, &csDenoise));
    ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxAtrous, sizeof(g_CS_RtxAtrous), nullptr, &csAtrous));
    ok &= SUCCEEDED(dev->CreateComputeShader(g_CS_RtxPrepRefl, sizeof(g_CS_RtxPrepRefl), nullptr, &csPrepRefl));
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

bool RtxEngine::ensureHalfTargets(UINT hw, UINT hh) {
    if (curHalfW == hw && curHalfH == hh && ndRtx.tex && litHalf.tex && matHalf.tex && giRaw.tex && reflRaw.tex &&
        headVisHalf.tex && prevNdHalf[0].tex && giPing[0].tex && reflPing[0].tex && visPing[0].tex &&
        eye0NdVox.tex && eye0GiVox.tex && eye0VisVox.tex) {
        return true;
    }
    ndRtx.release();
    litHalf.release();
    matHalf.release();
    giRaw.release();
    reflRaw.release();
    headVisHalf.release();
    eye0NdVox.release();
    eye0GiVox.release();
    eye0VisVox.release();
    eye0CamValid = false;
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
    ok &= eye0NdVox.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
    ok &= eye0GiVox.create(d11Dev, hw, hh, DXGI_FORMAT_R16G16B16A16_FLOAT);
    ok &= eye0VisVox.create(d11Dev, hw, hh, DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!ok) {
        LOG("RTX: Failed to allocate half-res targets (%ux%u)", hw, hh);
        return false;
    }
    curHalfW = hw;
    curHalfH = hh;
    return true;
}

bool RtxEngine::ensureReflTargets(UINT rw, UINT rh) {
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

void RtxEngine::fillVoxelCB(RtxVoxelCBData& cb, const VRRtxFrameInput& in, const VRRtxSettings& s,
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
    std::memcpy(cb.eye0W2C0, eye0W2C + 0, 16);
    std::memcpy(cb.eye0W2C1, eye0W2C + 4, 16);
    std::memcpy(cb.eye0W2C2, eye0W2C + 8, 16);
    std::memcpy(cb.eye0Proj, eye0Proj, 16);
    cb.eye0Flags[0] = (in.eye == 1 && eye0CamValid && (runSeq - eye0RunSeq) == 1ull && in.halfW == eye0W && in.halfH == eye0H) ? 1.0f : 0.0f;
    cb.eye0Flags[1] = in.skyEnv360 ? 1.0f : 0.0f;
}

UINT RtxEngine::buildFrameWorldLights(const VRRtxFrameInput& in, const VRRtxSettings& s,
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

void RtxEngine::runSelfTest(ID3D11DeviceContext* ctx, int activeMode, UINT halfW, UINT halfH,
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
            LOG("RTX SelfTest (mode=%d %s, %ux%u, R%ux%u): ND_valid=%d/256 z=(%.2f..%.2f avg=%.2f) proj2=(%.6f,%.4f) | LIT=(%.2f,%.2f,%.2f) | GI=(%.3f,%.3f,%.3f) vis=%.3f nz=%d | REFL=(%.3f,%.3f,%.3f) conf=%.3f nz=%d | SPEC(has=%d fmt=%d avg=%.3f,%.3f,%.3f,%.3f) car=%d bhStr=%.2f | Real3D(protos=%u/%u cutout=%u inst=%u tris=%uK dyn=%u draws/%uK lights=%u emitters=%u atlas=%u e0Reproj=%d)",
                activeMode, (activeMode == 2) ? "DXR" : "Voxel", halfW, halfH, reflW, reflH,
                ndValid, dispZMin, dispZMax, dispZAvg,
                frameConstants[8], frameConstants[9],
                litAvg[0], litAvg[1], litAvg[2],
                giAvg[0], giAvg[1], giAvg[2], giAvg[3], giNz,
                rfAvg[0], rfAvg[1], rfAvg[2], rfAvg[3], rfNz,
                specHas, specFmt, specAvg[0], specAvg[1], specAvg[2], specAvg[3], carValid ? 1 : 0,
                computeBlackHoleStrength(frameConstants),
                ss.readyProtoCount, ss.protoCount, ss.cutoutProtoCount, ss.staticInstanceCount, ss.staticTriCountK,
                ss.dynDrawCount, ss.dynTriCountK, lastLightCount, ss.staticEmitterCount, ss.atlasTileCount,
                eye0CamValid ? 1 : 0);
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

bool RtxEngine::run(const VRRtxFrameInput& in) {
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

    const UINT waterFlags = (in.waterFog ? 16u : 0u) | ((in.waterFog && s.waterReflections) ? 64u : 0u);
    const UINT flags = (in.albedo ? 1u : 0u) | (in.specular ? 2u : 0u) | (in.motion ? 4u : 0u) | (in.engineLights ? 8u : 0u) | waterFlags;
    const float waterTime = static_cast<float>(std::fmod(in.frameTime, 1000.0));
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
            ? ((s.reflectQuality == 1) ? 800u : 1024u)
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
        downCb.mipParams[2] = waterTime;
        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &downCb, 0, 0);
        ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
        ctx->CSSetSamplers(0, 3, dSamps);
        ctx->CSSetShader(csDownsampleLit, nullptr, 0);
        ID3D11ShaderResourceView* downSrvs[6] = { in.hdrIn, in.specular, in.ndHalf, in.engineLights, in.albedo, in.waterFog };
        ID3D11UnorderedAccessView* downUavs[3] = { litHalf.uav, matHalf.uav, ndRtx.uav };
        ctx->CSSetShaderResources(0, 6, downSrvs);
        ctx->CSSetUnorderedAccessViews(0, 3, downUavs, nullptr);
        ctx->Dispatch((rtxW + 7u) / 8u, (rtxH + 7u) / 8u, 1);
        unbindCompute(ctx);
    }

    // 1b. Prepare high-res reflection inputs (full-res depth/normal + color + material) when Medium/High
    bool useHiRefl = wantHiRefl && ensureReflTargets(reflW, reflH);
    if (useHiRefl) {
        RtxVoxelCBData prepCb{};
        fillVoxelCB(prepCb, rtxIn, s, voxelSize, curOrigin, false, reflW, reflH, 1, flags);
        prepCb.mipParams[2] = waterTime;
        prepCb.reflScreen[0] = static_cast<float>(reflW);
        prepCb.reflScreen[1] = static_cast<float>(reflH);
        prepCb.reflScreen[2] = 1.0f / static_cast<float>(reflW);
        prepCb.reflScreen[3] = 1.0f / static_cast<float>(reflH);
        ctx->UpdateSubresource(cbVoxel, 0, nullptr, &prepCb, 0, 0);
        ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
        ctx->CSSetSamplers(0, 3, dSamps);
        ctx->CSSetShader(csPrepRefl, nullptr, 0);
        ID3D11ShaderResourceView* pSrvs[7] = { in.hdrIn, in.specular, ndRtx.srv, in.albedo, in.depth, in.normal, in.waterFog };
        ID3D11UnorderedAccessView* pUavs[3] = { ndRefl.uav, matRefl.uav, colRefl.uav };
        ctx->CSSetShaderResources(0, 7, pSrvs);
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

    if (eye == 0) {
        eye0CamValid = false;
    }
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
    if (eye == 0) {
        const float* v0 = fc + 3 * 4;
        const float* v1 = fc + 4 * 4;
        const float* v2 = fc + 5 * 4;
        const float cx = v0[3], cy = v1[3], cz = v2[3];
        // fc[3..5].xyz are ALREADY the 3 rows of worldToCamera (W), with camEye in .w!
        eye0W2C[0] = v0[0]; eye0W2C[1] = v0[1]; eye0W2C[2]  = v0[2]; eye0W2C[3]  = -(v0[0]*cx + v0[1]*cy + v0[2]*cz);
        eye0W2C[4] = v1[0]; eye0W2C[5] = v1[1]; eye0W2C[6]  = v1[2]; eye0W2C[7]  = -(v1[0]*cx + v1[1]*cy + v1[2]*cz);
        eye0W2C[8] = v2[0]; eye0W2C[9] = v2[1]; eye0W2C[10] = v2[2]; eye0W2C[11] = -(v2[0]*cx + v2[1]*cy + v2[2]*cz);
        std::memcpy(eye0Proj, fc + 1 * 4, 16);
        eye0W = rtxW;
        eye0H = rtxH;
        eye0RunSeq = runSeq;
        eye0CamValid = true;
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

    // Opt-in 16x16 readback self-test on eye 0 (NEVER fires automatically for regular players!)
    if (eye == 0) {
        static const bool s_envSelfTest = []() {
            const char* v = std::getenv("TM2VR_RTX_SELFTEST");
            return v && v[0] == '1';
        }();
        const bool forceSelfTest = ConsumeForceSelfTestLog();
        const UINT stReflW = hiReflActive ? reflW : rtxW;
        const UINT stReflH = hiReflActive ? reflH : rtxH;
        ID3D11ShaderResourceView* stReflSrv = hiReflActive ? reflHiRawSrv : reflRawSrv;
        if (forceSelfTest) {
            runSelfTest(ctx, activeMode, rtxW, rtxH, rtxIn.ndHalf, litHalf.tex, in.specular, in.carValid, in.frameConstants, giRawSrv, stReflW, stReflH, stReflSrv);
            diagLogged = true;
        } else if (s_envSelfTest) {
            if (diagLastMode != activeMode) {
                diagLastMode = activeMode;
                diagFramesInMode = 0;
                diagLogged = false;
            } else if (!diagLogged && (++diagFramesInMode >= 150 || (diagFramesInMode >= 45 && in.carValid))) {
                runSelfTest(ctx, activeMode, rtxW, rtxH, rtxIn.ndHalf, litHalf.tex, in.specular, in.carValid, in.frameConstants, giRawSrv, stReflW, stReflH, stReflSrv);
                diagLogged = true;
            }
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
    const int step2 = (isDualEyeVr && s.quality >= 2) ? 3 : 2;
    runAtrous(step2, giPing[0].srv, reflPing[0].srv, visPing[0].srv,
              giPing[1].uav, reflPing[1].uav, visPing[1].uav);
    ID3D11ShaderResourceView* giFinalSrv = giPing[1].srv;
    ID3D11ShaderResourceView* reflFinalSrv = reflPing[1].srv;
    ID3D11ShaderResourceView* visFinalSrv = visPing[1].srv;
    if (s.quality >= 1 && !isDualEyeVr) {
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
        if (s.reflectQuality >= 2 && !isDualEyeVr) {
            runReflAtrous(2, reflHiPing[0].srv, reflHiPing[1].uav);
            reflFinalSrv = reflHiPing[1].srv;
        } else {
            reflFinalSrv = reflHiPing[0].srv;
        }
    }

    // 4. Shared fullscreen HDR pure-PBR composite with 4-tap joint bilateral upsample -> in.hdrOutRtv
    cb.mipParams[0] = static_cast<float>(rtxW);
    cb.mipParams[1] = std::clamp(in.waterClarity, 0.0f, 1.0f);
    cb.mipParams[2] = waterTime;
    cb.mipParams[3] = static_cast<float>(flags | (in.skyEnv360 ? 32u : 0u));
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
    ID3D11ShaderResourceView* cSrvs[14] = {
        in.hdrIn, giFinalSrv, reflFinalSrv, in.ndHalf, in.albedo, in.specular, ndRtx.srv,
        visFinalSrv, in.lightMask, in.depth, in.normal, hiReflActive ? ndRefl.srv : ndRtx.srv,
        in.waterFog, in.skyEnv360
    };
    ctx->PSSetShaderResources(0, 14, cSrvs);
    ctx->PSSetShader(psComposite, nullptr, 0);
    ctx->Draw(3, 0);

    ID3D11ShaderResourceView* noPs14[14] = {};
    ctx->PSSetShaderResources(0, 14, noPs14);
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

} // namespace VRRtxInternal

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
            VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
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
    VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    eng.probeCapabilities(dev);
}

void TriggerSelfTestLog() {
    g_forceSelfTestLog.store(true, std::memory_order_release);
}

bool Run(const VRRtxFrameInput& in) {
    if (!IsActive()) return false;
    VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    return eng.run(in);
}

void ReleaseInactiveResources() {
    if (VRRtxInternal::ReadSettings().mode != 0) return;
    VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    if (eng.curHalfW == 0 && eng.curReflW == 0 && !eng.voxReady && !eng.dxrReady) return;
    eng.releaseTargets();
    eng.releaseVoxel();
    if (eng.dxrReady) eng.releaseDxr(false);
    VRRtxInternal::UpdateStatusFields(0, 0, eng.dxrSupported, false, false, 0, 0, eng.gpuName, "OFF");
    LOG("RTX: Freed D3D11/D3D12 VRAM resources (mode=OFF)");
}

void ReleaseTargets() {
    VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
    std::lock_guard<std::mutex> lk(eng.mutex);
    eng.releaseTargets();
}

void Shutdown(bool processTerminating) {
    if (!processTerminating) {
        VRRtxInternal::RtxEngine& eng = VRRtxInternal::GetEngine();
        std::lock_guard<std::mutex> lk(eng.mutex);
        eng.releaseAll(false);
    }
}

} // namespace VRRtx
