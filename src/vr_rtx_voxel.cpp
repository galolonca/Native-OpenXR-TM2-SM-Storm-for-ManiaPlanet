#include "vr_rtx_internal.h"
#include "log.h"

#include <algorithm>
#include <cstring>

// Voxel-only embedded precompiled shader bytecodes
#include "shaders/CS_VoxelScrollDecay.h"
#include "shaders/CS_VoxelInjectWorld3D.h"
#include "shaders/CS_VoxelInject.h"
#include "shaders/CS_VoxelMipDown.h"
#include "shaders/CS_VoxelConeTrace.h"
#include "shaders/CS_VoxelTraceRefl.h"

namespace VRRtxInternal {

bool RtxEngine::ensureVoxelShaders() {
    if (voxShadersReady) return true;
    bool ok = true;
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelScrollDecay, sizeof(g_CS_VoxelScrollDecay), nullptr, &csScroll));
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelInjectWorld3D, sizeof(g_CS_VoxelInjectWorld3D), nullptr, &csInjectWorld3D));
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelInject, sizeof(g_CS_VoxelInject), nullptr, &csInject));
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelMipDown, sizeof(g_CS_VoxelMipDown), nullptr, &csMipDown));
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelConeTrace, sizeof(g_CS_VoxelConeTrace), nullptr, &csConeTrace));
    ok &= SUCCEEDED(d11Dev->CreateComputeShader(g_CS_VoxelTraceRefl, sizeof(g_CS_VoxelTraceRefl), nullptr, &csVoxelTraceRefl));
    if (!ok) {
        LOG("RTX: Voxel compute shader creation failed");
        releaseVoxelShaders();
        return false;
    }
    voxShadersReady = true;
    return true;
}

void RtxEngine::releaseVoxelShaders() {
    SafeRelease(csVoxelTraceRefl);
    SafeRelease(csConeTrace);
    SafeRelease(csMipDown);
    SafeRelease(csInject);
    SafeRelease(csInjectWorld3D);
    SafeRelease(csScroll);
    voxShadersReady = false;
}

void RtxEngine::releaseVoxel() {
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

bool RtxEngine::ensureVoxelTargets() {
    if (!ensureVoxelShaders()) return false;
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

bool RtxEngine::runVoxelMode(const VRRtxFrameInput& in, const VRRtxSettings& s,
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
    ID3D11ShaderResourceView* ctSrvs[11] = {
        in.ndHalf, vox0[voxIdx].srv, vox1.srv, vox2.srv, litHalf.srv, matHalf.srv, worldLightSrv11,
        in.skyEnv360 ? in.skyEnv360 : litHalf.srv,
        eye0NdVox.srv, eye0GiVox.srv, eye0VisVox.srv
    };
    ID3D11UnorderedAccessView* ctUavs[3] = { giRaw.uav, reflRaw.uav, headVisHalf.uav };
    ctx->CSSetConstantBuffers(0, 1, &cbVoxel);
    ctx->CSSetSamplers(0, 1, &sLinearWrap);
    ctx->CSSetShader(csConeTrace, nullptr, 0);
    ctx->CSSetShaderResources(0, 11, ctSrvs);
    ctx->CSSetUnorderedAccessViews(0, 3, ctUavs, nullptr);
    ctx->Dispatch((in.halfW + 7u) / 8u, (in.halfH + 7u) / 8u, 1);
    unbindCompute(ctx);

    // Snapshot Eye 0 view-independent GI/visibility/ND for Eye 1 stereo reprojection
    if (in.eye == 0 && eye0NdVox.tex && eye0GiVox.tex && eye0VisVox.tex) {
        ctx->CopyResource(eye0NdVox.tex, ndRtx.tex);
        ctx->CopyResource(eye0GiVox.tex, giRaw.tex);
        ctx->CopyResource(eye0VisVox.tex, headVisHalf.tex);
    }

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

} // namespace VRRtxInternal
