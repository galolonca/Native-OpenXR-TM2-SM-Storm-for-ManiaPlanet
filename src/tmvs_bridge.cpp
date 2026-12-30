#include "tmvs_bridge.h"
#include "vr_autotest.h"
#include "vr_config.h"
#include "vr_rtx.h"
#include "vr_rtx_scene.h"
#include "game_hooks.h"
#include "log.h"

#include "autoquality11.h"
#include "config.h"
#include "effects.h"
#include "engine_frame.h"
#include "engine_lights.h"
#include "engine_tweaks.h"
#include "game.h"
#include "hooks.h"
#include "maplook.h"
#include "options.h"
#include "renderer.h"
#include "settings.h"
#include "shaderdb.h"
#include "softshadow.h"
#include "water11.h"
#include "watercalm11.h"
#include "../third_party/tmvs/src/audio.h"
#include "../third_party/tmvs/src/image.h"
#include "../third_party/tmvs/src/log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace {

thread_local int t_tmvsInside = 0;

constexpr int kBuiltInPresetCount = static_cast<int>(tmshaders::Preset::Custom); // 15 (0..14)

enum class Phase : int { Scene = 0, Post = 1, Done = 2 };

struct PassState {
    tmvs_mp::ShaderInfo ps;
    ID3D11RenderTargetView* rtv = nullptr; // not owned
    ID3D11Resource* rt = nullptr;          // identity only
    UINT rtW = 0, rtH = 0;
    ID3D11Resource* ds = nullptr;          // identity only
    UINT dsW = 0, dsH = 0;
    Phase phase = Phase::Scene;
    ID3D11Resource* postImage = nullptr;   // identity only
    ID3D11RenderTargetView* postRtv = nullptr; // not owned
    bool toneMapped = false;
    bool toneMapSeen = false;
    bool injected = false;
    unsigned texturesTaken = 0;
    tmvs_mp::hooks::Placed placed = tmvs_mp::hooks::Placed::None;
    const char* hudShader = nullptr;
    uint32_t draws = 0;
    tmvs_mp::lights::Draw light;
};

struct SceneVCopy {
    ID3D11Resource* buffer = nullptr; // identity only
    void* mapped = nullptr;
    UINT size = 0;
    unsigned char data[tmvs_mp::kObjectVCarSize] = {};
    bool filled = false;
};

std::atomic<bool> g_initialized{ false };
std::atomic<DWORD> g_renderThread{ 0 };
std::atomic<bool> g_lookDirty{ true };
std::atomic<bool> g_autotestRtxOverrideActive{ false };
std::mutex g_autotestRtxMutex;
VRRtxSettings g_autotestRtxOverride{};
std::mutex g_stateMutex;
std::shared_mutex g_shaderLock;

std::unordered_map<ID3D11PixelShader*, tmvs_mp::ShaderInfo> g_shaders;
std::unordered_map<ID3D11Resource*, UINT> g_isSceneV;
std::unordered_map<ID3D11Resource*, std::pair<UINT, UINT>> g_resSizeCache;
SceneVCopy g_sceneV[64];

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_cachedBackBufferRtv = nullptr;
ID3D11Resource* g_cachedBackBuffer = nullptr; // identity only

tmvs_mp::Renderer g_renderer;
bool g_rendererReady = false;
bool g_rendererFailed = false;
int g_activeEye = 0;
bool g_dualEyePass = false;
bool g_sawDualEyeThisFrame = false;
std::mutex g_topPassesMutex;
char g_topPassesBuf[128] = {};

PassState g_frame;
tmvs_mp::hooks::Stats g_stats;
tmvs_mp::AutoQuality g_autoQuality;
tmshaders::Settings g_lookSettings;
tmvs_mp::Look g_look;

ID3D11Resource* g_tex[tmvs_mp::kTexCount] = {};
bool g_depthLockedThisEye = false;
ID3D11Resource* g_lastLoggedDepthRes = nullptr;
tmvs_mp::Camera g_camera;
bool g_cameraThisFrame = false;
int g_cameraMissed = 0;

tmvs_mp::EngineShadow g_shadow;
bool g_shadowSeen = false;
int g_shadowMissed = 0;
bool g_softShadowBound = false;
bool g_waterFogBound = false;
bool g_waterCalmSet = false;

tmvs_mp::EngineCar g_car;
tmvs_mp::EngineCar g_eye0ResolvedCar;
bool g_eye0ResolvedCarValid = false;
float g_prevFrameCarPos[3] = {};
bool g_prevFrameCarValid = false;
tmvs_mp::CarTracker g_carTracker;
float g_carCandidates[8][12] = {};
tmvs_mp::CarWheels g_carWheels[8] = {};
int g_carCount = 0;

unsigned g_frameCounter = 0;
double g_vrFrameTime = 0.0;
bool g_vrFrameStarted = false;
tmshaders::Mood g_seenMood = tmshaders::Mood::Unknown;
int g_moodFrames = 0;
bool g_tweaksWereActive = false;

// Live UI metrics mirrored safely
std::atomic<bool> g_uiEffectsRan{ false };
std::atomic<bool> g_uiHdrStageRan{ false };
std::atomic<bool> g_uiCameraFound{ false };
std::atomic<bool> g_uiDepthFound{ false };
std::atomic<bool> g_uiCarValid{ false };
std::atomic<float> g_uiGpuMs0{ 0.0f };
std::atomic<float> g_uiGpuMs1{ 0.0f };
std::atomic<int> g_cachedVrQuality{ 1 };
std::atomic<int> g_cachedSmaaQuality{ 2 };
std::atomic<bool> g_cachedAutoSuppressSharpen{ true };
std::atomic<bool> g_uiSharpenSuppressedByCas{ false };
std::atomic<bool> g_uiRtxMutedAoShadows{ false };
std::atomic<bool> g_uiRtxMutedGiNeon{ false };
std::atomic<bool> g_uiRtxMutedSsr{ false };

double NowSeconds() {
    static LARGE_INTEGER freq = {}, start = {};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        start = now;
    }
    return static_cast<double>(now.QuadPart - start.QuadPart) / static_cast<double>(freq.QuadPart);
}

double EffectiveFrameTime() {
    if (g_vrFrameStarted) return g_vrFrameTime;
    return NowSeconds();
}

void SetTexture(int index, ID3D11Resource* res) {
    if (index < 0 || index >= tmvs_mp::kTexCount) return;
    if (res == g_tex[index]) return;
    if (g_tex[index]) g_tex[index]->Release();
    g_tex[index] = res;
    if (res) res->AddRef();
}

void ReleaseTextures() {
    for (int i = 0; i < tmvs_mp::kTexCount; ++i) {
        SetTexture(i, nullptr);
    }
}

bool IsReadableDepthResource(ID3D11Resource* res, UINT& outW, UINT& outH, DXGI_FORMAT& outFmt) {
    outW = 0;
    outH = 0;
    outFmt = DXGI_FORMAT_UNKNOWN;
    if (!res) return false;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(res->QueryInterface(IID_PPV_ARGS(&tex))) || !tex) return false;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    tex->Release();
    outW = d.Width;
    outH = d.Height;
    outFmt = d.Format;
    return (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
           d.SampleDesc.Count == 1 &&
           d.ArraySize == 1 &&
           tmvs_mp::readableFormat(d.Format) != DXGI_FORMAT_UNKNOWN;
}

void ReleaseShadow() {
    if (g_shadow.constants) g_shadow.constants->Release();
    if (g_shadow.sampler) g_shadow.sampler->Release();
    g_shadow = tmvs_mp::EngineShadow{};
}

void ReleaseCachedBackBuffer() {
    if (g_cachedBackBufferRtv) g_cachedBackBufferRtv->Release();
    g_cachedBackBufferRtv = nullptr;
    g_cachedBackBuffer = nullptr;
}

bool EnsureCachedBackBuffer(IDXGISwapChain* sc) {
    if (!sc || !g_device) return false;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
    D3D11_TEXTURE2D_DESC d{};
    bb->GetDesc(&d);
    g_stats.width = d.Width;
    g_stats.height = d.Height;
    if (bb == g_cachedBackBuffer && g_cachedBackBufferRtv) {
        bb->Release();
        return true;
    }
    ReleaseCachedBackBuffer();
    g_cachedBackBuffer = bb;
    HRESULT hr = g_device->CreateRenderTargetView(bb, nullptr, &g_cachedBackBufferRtv);
    bb->Release();
    return SUCCEEDED(hr) && g_cachedBackBufferRtv != nullptr;
}

bool InvokeVRRtx(const tmvs_mp::Effects::RtxHookInput& ri) {
    VRRtxFrameInput in{};
    in.device = ri.device;
    in.ctx = ri.ctx;
    in.hdrIn = ri.hdrIn;
    in.hdrOutRtv = ri.hdrOutRtv;
    in.ndHalf = ri.ndHalf;
    in.colHalf = ri.colHalf;
    in.albedo = ri.albedo;
    in.specular = ri.specular;
    in.motion = ri.motion;
    in.engineLights = ri.engineLights;
    in.skyEnv360 = ri.skyEnv360;
    in.lightMask = ri.lightMask;
    in.depth = ri.depth;
    in.normal = ri.normal;
    in.waterFog = ri.waterFog;
    in.waterClarity = ri.waterClarity;
    in.fullW = ri.fullW;
    in.fullH = ri.fullH;
    in.halfW = ri.halfW;
    in.halfH = ri.halfH;
    in.eye = ri.eye;
    in.frameIndex = ri.frameIndex;
    in.temporalValid = ri.temporalValid;
    in.frameConstants = ri.frameConstants;
    in.frameTime = ri.frameTime;
    in.carValid = ri.carValid;
    std::memcpy(in.carPos, ri.carPos, sizeof(in.carPos));
    std::memcpy(in.carUp, ri.carUp, sizeof(in.carUp));
    std::memcpy(in.carFwd, ri.carFwd, sizeof(in.carFwd));
    std::memcpy(in.carRight, ri.carRight, sizeof(in.carRight));
    in.carRearZ = ri.carRearZ;
    in.carHalfTrack = ri.carHalfTrack;
    in.carWheelH = ri.carWheelH;
    if (ri.carValid) {
        VehicleTelemetry tel{};
        if (GameHooks::GetVehicleTelemetry(tel) && tel.valid) {
            in.carBraking = tel.isBraking;
            in.carTurbo = tel.isTurbo;
        }
    }
    in.headlightsValid = ri.headlightsValid;
    std::memcpy(in.headlightLeft, ri.headlightLeft, sizeof(in.headlightLeft));
    std::memcpy(in.headlightRight, ri.headlightRight, sizeof(in.headlightRight));
    std::memcpy(in.headlightDir, ri.headlightDir, sizeof(in.headlightDir));
    in.headlightRange = ri.headlightRange;
    in.headlightStrength = ri.headlightStrength;
    in.headlightCosOuter = ri.headlightCosOuter;
    in.outHeadlightVisSrv = ri.outHeadlightVisSrv;
    return VRRtx::Run(in);
}

bool EnsureRenderer() {
    if (g_rendererReady) return true;
    if (g_rendererFailed || !g_device) return false;

    tmvs_mp::hooks::Inside guard;
    if (g_renderer.init(g_device)) {
        g_rendererReady = true;
        bool expSsr = false;
        int rtxMode = VR_RTX_OFF;
        float rtxRefl = 1.0f;
        {
            std::lock_guard<std::mutex> lk(GetVRConfigMutex());
            const VRConfig& cfg = GetVRConfig();
            expSsr = cfg.tmvsExpRoadReflections;
            rtxMode = cfg.rtxMode;
            rtxRefl = cfg.rtxReflectStrength;
        }
        const bool rtxActive = (rtxMode != VR_RTX_OFF);
        g_renderer.effects().setAllowSsr(!rtxActive && expSsr);
        g_renderer.effects().setRtxHook(InvokeVRRtx);
        g_renderer.effects().setRtxActive(rtxActive);
        g_renderer.effects().setRtxHandlesReflections(rtxActive && rtxRefl > 0.01f);
        g_renderer.effects().setSound(!VRAutotest::IsActive());
        g_lookDirty.store(true, std::memory_order_relaxed);
        tmvs_mp::softshadow::init(g_device);
        LOG("TMVS: Initialized single shared dual-eye renderer");
        return true;
    }
    g_renderer.release();
    g_rendererFailed = true;
    LOG("WARNING: TMVS shared renderer init failed");
    return false;
}

void SizeOfResource(ID3D11Resource* res, UINT& w, UINT& h) {
    w = 0;
    h = 0;
    if (!res) return;
    auto it = g_resSizeCache.find(res);
    if (it != g_resSizeCache.end()) {
        w = it->second.first;
        h = it->second.second;
        return;
    }
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex))) && tex) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        w = d.Width;
        h = d.Height;
        tex->Release();
    }
    if (g_resSizeCache.size() > 4096) g_resSizeCache.clear();
    g_resSizeCache[res] = { w, h };
}

ID3D11Resource* ResourceOfView(ID3D11View* view) {
    if (!view) return nullptr;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (res) res->Release(); // identity only; view retains ref
    return res;
}

bool ScreenSized(UINT w, UINT h) {
    if (!g_stats.width || !w || !h) return false;
    if (w * 2u < g_stats.width || h * 2u < g_stats.height) return false;
    const float a = static_cast<float>(w) / static_cast<float>(h);
    const float b = static_cast<float>(g_stats.width) / static_cast<float>(g_stats.height);
    return a > b * 0.97f && a < b * 1.03f;
}

bool ReadsResource(ID3D11DeviceContext* ctx, ID3D11Resource* res) {
    if (!ctx || !res) return false;
    ID3D11ShaderResourceView* srvs[8] = {};
    ctx->PSGetShaderResources(0, 8, srvs);
    bool found = false;
    for (auto* s : srvs) {
        if (!s) continue;
        if (ResourceOfView(s) == res) found = true;
        s->Release();
    }
    return found;
}

bool IsMainContext(ID3D11DeviceContext* ctx) {
    if (!ctx || ctx != g_ctx || t_tmvsInside != 0) return false;
    const DWORD rt = g_renderThread.load(std::memory_order_relaxed);
    if (rt != 0 && rt != GetCurrentThreadId()) return false;
    return true;
}

UINT SceneBufferSize(ID3D11Resource* res) {
    if (!res) return 0;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    D3D11_BUFFER_DESC d{};
    auto it = g_isSceneV.find(res);
    if (it != g_isSceneV.end()) {
        if (!it->second) return 0;
        res->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
            static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        }
        if (d.ByteWidth == it->second) return it->second;
    }
    res->GetType(&dim);
    UINT size = 0;
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        if ((d.ByteWidth == tmvs_mp::kSceneVSize ||
             d.ByteWidth == tmvs_mp::kScenePSize ||
             d.ByteWidth == tmvs_mp::kObjectVCarSize) &&
            (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
            size = d.ByteWidth;
        }
    }
    if (g_isSceneV.size() > 4096) g_isSceneV.clear();
    g_isSceneV[res] = size;
    return size;
}

SceneVCopy* GetSceneVCopy(ID3D11Resource* res, bool create) {
    for (auto& c : g_sceneV) {
        if (c.buffer == res) return &c;
    }
    if (!create) return nullptr;
    for (auto& c : g_sceneV) {
        if (!c.buffer) {
            c.buffer = res;
            return &c;
        }
    }
    g_sceneV[0] = SceneVCopy{};
    g_sceneV[0].buffer = res;
    return &g_sceneV[0];
}

bool ScenePRaster(ID3D11Buffer* buffer, float out[4]) {
    const SceneVCopy* p = GetSceneVCopy(buffer, false);
    if (!p || !p->filled || p->size != tmvs_mp::kScenePSize) return false;
    std::memcpy(out, p->data + tmvs_mp::kScenePRasterPos, sizeof(float) * 4);
    return true;
}

bool CameraUsable() {
    return g_cameraThisFrame || (g_camera.valid && g_cameraMissed < 4);
}

bool PlacesNearCamera(const float* m) {
    float rows[3][3];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) rows[r][c] = m[r * 4 + c];
    }
    for (int r = 0; r < 3; ++r) {
        const float len = rows[r][0] * rows[r][0] + rows[r][1] * rows[r][1] + rows[r][2] * rows[r][2];
        if (!(std::fabs(len - 1.0f) < 0.05f)) return false;
        const int s = (r + 1) % 3;
        const float dot = rows[r][0] * rows[s][0] + rows[r][1] * rows[s][1] + rows[r][2] * rows[s][2];
        if (!(std::fabs(dot) < 0.05f)) return false;
    }
    const float d = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
    return d > 0.25f && d < 400.0f * 400.0f;
}

void TakeShadowPass(ID3D11DeviceContext* ctx) {
    if (!g_device) return;
    ID3D11Buffer* cb = nullptr;
    ctx->PSGetConstantBuffers(0, 1, &cb);
    if (!cb) return;
    D3D11_BUFFER_DESC d{};
    cb->GetDesc(&d);
    if (!g_shadow.constants || g_shadow.constantsSize != d.ByteWidth) {
        if (g_shadow.constants) g_shadow.constants->Release();
        g_shadow.constants = nullptr;
        D3D11_BUFFER_DESC c{};
        c.ByteWidth = d.ByteWidth;
        c.Usage = D3D11_USAGE_DEFAULT;
        c.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(g_device->CreateBuffer(&c, nullptr, &g_shadow.constants))) {
            g_shadow.constants = nullptr;
        }
        g_shadow.constantsSize = d.ByteWidth;
    }
    if (g_shadow.constants) ctx->CopyResource(g_shadow.constants, cb);
    cb->Release();

    ID3D11ShaderResourceView* srv[3] = {};
    ctx->PSGetShaderResources(0, 3, srv);
    for (int i = 0; i < 3; ++i) {
        ID3D11Resource* res = nullptr;
        if (srv[i]) {
            srv[i]->GetResource(&res);
            srv[i]->Release();
        }
        SetTexture(tmvs_mp::kTexShadowDepth + i, res);
        if (res) res->Release();
    }

    ID3D11PixelShader* ps = nullptr;
    ctx->PSGetShader(&ps, nullptr, nullptr);
    const tmvs_mp::softshadow::Variant variant = tmvs_mp::softshadow::variantOf(ps);
    if (ps) ps->Release();
    const int slots[2] = { 3, variant.normalSlot() };
    for (int i = 0; i < 2; ++i) {
        ID3D11ShaderResourceView* view = nullptr;
        if (variant.known) ctx->PSGetShaderResources(slots[i], 1, &view);
        ID3D11Resource* res = nullptr;
        if (view) {
            view->GetResource(&res);
            view->Release();
        }
        SetTexture(tmvs_mp::kTexShadowSplits + i, res);
        if (res) res->Release();
    }

    ID3D11SamplerState* sampler = nullptr;
    ctx->PSGetSamplers(0, 1, &sampler);
    if (g_shadow.sampler) g_shadow.sampler->Release();
    g_shadow.sampler = sampler;

    ID3D11Buffer* pcb = nullptr;
    ctx->PSGetConstantBuffers(13, 1, &pcb);
    if (pcb) {
        if (!ScenePRaster(pcb, g_shadow.raster) && g_camera.hasSceneP) {
            std::memcpy(g_shadow.raster, g_camera.rawP + tmvs_mp::kScenePRasterPos, sizeof(g_shadow.raster));
        }
        pcb->Release();
    }
    g_shadow.valid = g_shadow.constants && g_shadow.sampler &&
                     g_tex[tmvs_mp::kTexShadowMap0] && g_tex[tmvs_mp::kTexShadowMap1] &&
                     (g_shadow.raster[0] != 0.0f || g_shadow.raster[1] != 0.0f);
    g_shadowSeen = g_shadow.valid;
}

void TakeCar(ID3D11DeviceContext* ctx) {
    if (g_carCount >= 8) return;
    ID3D11Buffer* cbs[8] = {};
    ctx->VSGetConstantBuffers(0, 8, cbs);
    const SceneVCopy* found = nullptr;
    for (ID3D11Buffer* cb : cbs) {
        if (!cb || found) continue;
        const SceneVCopy* copy = GetSceneVCopy(cb, false);
        if (copy && copy->filled &&
            copy->size >= tmvs_mp::kObjectVVisualToCamera + 48u &&
            copy->size != tmvs_mp::kSceneVSize &&
            copy->size != tmvs_mp::kScenePSize) {
            found = copy;
        }
    }
    if (!found && cbs[0]) {
        D3D11_BUFFER_DESC d{};
        cbs[0]->GetDesc(&d);
        if (d.ByteWidth >= tmvs_mp::kObjectVVisualToCamera + 48u &&
            d.ByteWidth <= tmvs_mp::kObjectVCarSize &&
            d.ByteWidth != tmvs_mp::kSceneVSize &&
            d.ByteWidth != tmvs_mp::kScenePSize &&
            !GetSceneVCopy(cbs[0], false)) {
            g_isSceneV[cbs[0]] = d.ByteWidth;
        }
    }
    if (found && PlacesNearCamera(reinterpret_cast<const float*>(found->data + tmvs_mp::kObjectVVisualToCamera))) {
        const int bones = std::clamp(
            static_cast<int>(found->size > tmvs_mp::kObjectVBones ? (found->size - tmvs_mp::kObjectVBones) / 48u : 0u),
            0, tmvs_mp::kObjectVBoneCount);
        const float* bone = reinterpret_cast<const float*>(found->data + tmvs_mp::kObjectVBones);
        tmvs_mp::findWheels(bone, bones, g_carWheels[g_carCount]);
        std::memcpy(g_carCandidates[g_carCount++], found->data + tmvs_mp::kObjectVVisualToCamera, sizeof(float) * 12);
    }
    for (ID3D11Buffer* cb : cbs) {
        if (cb) cb->Release();
    }
}

void ResolveCar() {
    if (g_dualEyePass && g_activeEye == 1 && g_eye0ResolvedCarValid) {
        g_car = g_eye0ResolvedCar;
        return;
    }
    g_car.valid = false;
    const int count = CameraUsable() ? g_carCount : 0;
    const float* w = g_camera.worldToCamera;
    auto toWorld = [&](float x, float y, float z, float out[3]) {
        for (int i = 0; i < 3; ++i) out[i] = x * w[i] + y * w[4 + i] + z * w[8 + i];
    };
    tmvs_mp::CarCandidate cars[8];
    int index[8];
    int usable = 0;
    for (int c = 0; c < count; ++c) {
        const float* m = g_carCandidates[c];
        tmvs_mp::CarCandidate& car = cars[usable];
        car.view[0] = m[3];
        car.view[1] = m[7];
        car.view[2] = m[11];
        toWorld(m[3], m[7], m[11], car.world);
        for (int i = 0; i < 3; ++i) car.world[i] += g_camera.eye[i];
        if (!std::isfinite(car.world[0] + car.world[1] + car.world[2])) continue;
        index[usable++] = c;
    }
    const double now = EffectiveFrameTime();
    const int pick = g_carTracker.pick(cars, usable, now);
    if (pick >= 0) {
        const float* m = g_carCandidates[index[pick]];
        g_car.valid = true;
        std::memcpy(g_car.position, cars[pick].world, sizeof(g_car.position));
        toWorld(m[0], m[4], m[8], g_car.right);
        toWorld(m[1], m[5], m[9], g_car.up);
        toWorld(m[2], m[6], m[10], g_car.forward);
        g_car.track = g_carTracker.track();
        g_car.wheels = g_carWheels[index[pick]];
    }
    if (g_activeEye == 0) {
        g_eye0ResolvedCar = g_car;
        g_eye0ResolvedCarValid = g_car.valid;
        g_prevFrameCarValid = g_car.valid;
        if (g_car.valid) {
            std::memcpy(g_prevFrameCarPos, g_car.position, sizeof(g_prevFrameCarPos));
        }
    }
}

void TakeCamera(ID3D11DeviceContext* ctx) {
    ID3D11Buffer* cb = nullptr;
    ctx->VSGetConstantBuffers(13, 1, &cb);
    if (!cb) return;
    const SceneVCopy* copy = GetSceneVCopy(cb, false);
    if (!copy || !copy->filled || copy->size != tmvs_mp::kSceneVSize) {
        cb->Release();
        return;
    }
    cb->Release();
    std::memcpy(g_camera.raw, copy->data, tmvs_mp::kSceneVSize);
    tmvs_mp::decodeCamera(g_camera);
    g_cameraThisFrame = g_camera.valid;

    ID3D11Buffer* pcb = nullptr;
    ctx->PSGetConstantBuffers(13, 1, &pcb);
    if (pcb) {
        const SceneVCopy* p = GetSceneVCopy(pcb, false);
        if (p && p->filled && p->size == tmvs_mp::kScenePSize) {
            std::memcpy(g_camera.rawP, p->data, tmvs_mp::kScenePSize);
            g_camera.hasSceneP = true;
            tmvs_mp::decodeSceneP(g_camera);
        }
        pcb->Release();
    }
}

void TakeSceneTextures(ID3D11DeviceContext* ctx, const tmvs_mp::ShaderInfo& ps, unsigned& taken) {
    static const struct {
        tmvs_mp::Slot slot;
        int tex;
    } kWanted[] = {
        { tmvs_mp::kSlotNormal, tmvs_mp::kTexNormal },
        { tmvs_mp::kSlotDiffuse, tmvs_mp::kTexDiffuse },
        { tmvs_mp::kSlotSpecular, tmvs_mp::kTexSpecular },
        { tmvs_mp::kSlotLightMask, tmvs_mp::kTexLightMask },
        { tmvs_mp::kSlotMotion, tmvs_mp::kTexMotion }
    };
    for (const auto& m : kWanted) {
        if (!ps.reads(m.slot) || (taken & (1u << m.tex))) continue;
        ID3D11ShaderResourceView* srv = nullptr;
        ctx->PSGetShaderResources(ps.slots[m.slot], 1, &srv);
        if (!srv) continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        srv->Release();
        if (res) {
            SetTexture(m.tex, res);
            res->Release();
            taken |= 1u << m.tex;
        }
    }
}

struct VRGateFlags {
    int vrQuality = 1;
    int smaaQuality = 2;
    bool autoSuppressSharpen = true;
    float casSharpening = 0.0f;
    bool expLensDrops = false;
    bool expRoadReflections = false;
    bool expVolumetricClouds = false;
    bool expMotionBlur = false;
    bool expDof = false;
    bool expLensFlare = false;
    bool expChromaticAberration = false;
    bool expVignetteGrain = false;
    bool expEngineTweaks = false;
    bool expDebugView = false;
    int rtxMode = VR_RTX_OFF;
    float rtxGiStrength = 1.0f;
    float rtxReflectStrength = 1.0f;
    float rtxShadowStrength = 0.85f;
};

VRGateFlags ReadVRGates() {
    VRGateFlags f;
    VRRtxSettings rtxS{};
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& cfg = GetVRConfig();
        f.vrQuality = std::clamp(cfg.tmvsVrQuality, 0, 2);
        f.smaaQuality = std::clamp(cfg.tmvsSmaaQuality, 0, 3);
        f.autoSuppressSharpen = cfg.tmvsAutoSuppressSharpenWithCas;
        f.casSharpening = cfg.casSharpening;
        g_cachedVrQuality.store(f.vrQuality, std::memory_order_relaxed);
        g_cachedSmaaQuality.store(f.smaaQuality, std::memory_order_relaxed);
        g_cachedAutoSuppressSharpen.store(f.autoSuppressSharpen, std::memory_order_relaxed);
        f.expLensDrops = cfg.tmvsExpLensDrops;
        f.expRoadReflections = cfg.tmvsExpRoadReflections;
        f.expVolumetricClouds = cfg.tmvsExpVolumetricClouds;
        f.expMotionBlur = cfg.tmvsExpMotionBlur;
        f.expDof = cfg.tmvsExpDof;
        f.expLensFlare = cfg.tmvsExpLensFlare;
        f.expChromaticAberration = cfg.tmvsExpChromaticAberration;
        f.expVignetteGrain = cfg.tmvsExpVignetteGrain;
        f.expEngineTweaks = cfg.tmvsExpEngineTweaks;
        f.expDebugView = cfg.tmvsExpDebugView;
        f.rtxMode = cfg.rtxMode;
        f.rtxGiStrength = cfg.rtxGiStrength;
        f.rtxReflectStrength = cfg.rtxReflectStrength;
        f.rtxShadowStrength = cfg.rtxShadowStrength;
        rtxS.mode = cfg.rtxMode;
        rtxS.quality = cfg.rtxQuality;
        rtxS.reflectQuality = cfg.rtxReflectQuality;
        rtxS.giStrength = cfg.rtxGiStrength;
        rtxS.reflectStrength = cfg.rtxReflectStrength;
        rtxS.shadowStrength = cfg.rtxShadowStrength;
        rtxS.maxRange = cfg.rtxMaxRange;
        rtxS.debugView = cfg.rtxDebugView;
        rtxS.stylePreset = cfg.rtxStylePreset;
        rtxS.clearcoat = cfg.rtxClearcoat;
        rtxS.roadSheen = cfg.rtxRoadSheen;
        rtxS.wetAsphalt = cfg.rtxWetAsphalt;
        rtxS.localSpec = cfg.rtxLocalSpec;
        rtxS.foliageGlow = cfg.rtxFoliageGlow;
        rtxS.atmoGlow = cfg.rtxAtmoGlow;
        rtxS.waterReflections = cfg.rtxWaterReflections;
    }
    if (g_autotestRtxOverrideActive.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> al(g_autotestRtxMutex);
        rtxS = g_autotestRtxOverride;
        f.rtxMode = rtxS.mode;
        f.rtxGiStrength = rtxS.giStrength;
        f.rtxReflectStrength = rtxS.reflectStrength;
        f.rtxShadowStrength = rtxS.shadowStrength;
    }
    VRRtx::SetSettings(rtxS);
    return f;
}

void ApplyVRQualityAndGates(tmshaders::Settings& s, const VRGateFlags& gates) {
    // VR Quality Profile
    if (gates.vrQuality == 1) {
        s.quality = (std::min)(s.quality, 1);
    } else if (gates.vrQuality == 2) {
        s.quality = 0;
        s.globalIllumination *= 0.5f;
        s.volumetricLight *= 0.5f;
    }

    // SMAA quality preset from VRConfig
    s.antiAliasing = (gates.smaaQuality > 0) ? 1 : 0;

    // Unified sharpening: avoid double-sharpen haloing when VR AMD CAS/FSR/NIS sharpen is active
    if (gates.autoSuppressSharpen && gates.casSharpening > 0.01f) {
        s.sharpen = 0.0f;
        g_uiSharpenSuppressedByCas.store(true, std::memory_order_relaxed);
    } else {
        g_uiSharpenSuppressedByCas.store(false, std::memory_order_relaxed);
    }

    // [EXP] VR safety gates (OFF by default). Puddles & dry reflections remain un-gated
    // so both Standard TMVS (sky/glint unless [EXP] SSR is ON) and Voxel/DXR drive them cleanly.
    if (!gates.expLensDrops) s.lensDrops = false;
    if (!gates.expVolumetricClouds) s.volumetricClouds = 0.0f;
    if (!gates.expMotionBlur) s.motionBlur = 0.0f;
    if (!gates.expDof) s.depthOfField = 0.0f;
    if (!gates.expLensFlare) s.lensFlare = 0.0f;
    if (!gates.expChromaticAberration) s.chromaticAberration = 0.0f;
    if (!gates.expVignetteGrain) {
        s.vignette = 0.0f;
        s.filmGrain = 0.0f;
    }
    if (!gates.expDebugView) s.debugView = 0;

    // Non-destructive TMVS <-> RTX/Voxel conflict resolution (skips duplicate GPU passes!)
    const bool rtxActive = (gates.rtxMode != VR_RTX_OFF);
    const bool muteAo = rtxActive && (gates.rtxShadowStrength > 0.01f);
    const bool muteGi = rtxActive && (gates.rtxGiStrength > 0.01f);
    const bool allowSsr = !rtxActive && gates.expRoadReflections;
    const bool rtxHandlesRefl = rtxActive && (gates.rtxReflectStrength > 0.01f);

    if (muteAo) {
        s.aoStrength = 0.0f;
        s.shadowStrength = 0.0f;
    }
    if (muteGi) {
        s.globalIllumination = 0.0f;
        s.neonLight = 0.0f;
    }

    // Dampen screen-space GodRays in VR stereo to prevent binocular leaf-gap eye strobing
    const bool isVrStereo = g_dualEyePass || g_sawDualEyeThisFrame || g_vrFrameStarted;
    if (isVrStereo) {
        s.godRays = (std::min)(s.godRays, 0.18f);
        s.godRayDecay = (std::min)(s.godRayDecay, 0.90f);
    }

    g_uiRtxMutedAoShadows.store(muteAo, std::memory_order_relaxed);
    g_uiRtxMutedGiNeon.store(muteGi, std::memory_order_relaxed);
    g_uiRtxMutedSsr.store(rtxActive, std::memory_order_relaxed);

    // Update SSR & RTX flags directly on shared renderer
    if (g_rendererReady) {
        g_renderer.effects().setAllowSsr(allowSsr);
        g_renderer.effects().setRtxActive(rtxActive);
        g_renderer.effects().setRtxHandlesReflections(rtxHandlesRefl);
    }
}

void PrepareLookForCurrentFrame() {
    tmshaders::Config& config = tmshaders::Config::get();
    g_lookSettings = config.settings;
    g_lookSettings.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    tmshaders::applyAntiAliasing(g_lookSettings);

    const VRGateFlags gates = ReadVRGates();
    g_autoQuality.apply(g_lookSettings);
    ApplyVRQualityAndGates(g_lookSettings, gates);

    g_look.settings = &g_lookSettings;
    g_look.lut = config.lutFile;
    g_look.lutAmount = config.lutAmount;
    if (g_cameraThisFrame) {
        const float* c = g_camera.sunColour;
        const float peak = (std::max)(c[0], (std::max)(c[1], c[2]));
        if (peak > 1e-3f) {
            for (int i = 0; i < 3; ++i) g_look.sun[i] = c[i] / peak;
        }
    }
    g_look.frame = g_frameCounter;
    g_look.split = 0.0f;
    g_look.from = 0.0f;
    g_look.to = 1.0f;
    g_look.line = 0.0f;
    g_look.smaaQuality = gates.smaaQuality;
    g_lookDirty.store(false, std::memory_order_relaxed);
}

tmvs_mp::EngineView BuildEngineView() {
    tmvs_mp::EngineView view{ g_tex, CameraUsable() ? &g_camera : nullptr };
    view.shadow = g_shadow.valid ? &g_shadow : nullptr;
    view.car = g_car.valid ? &g_car : nullptr;
    view.time = EffectiveFrameTime();
    view.photo = false;
    view.video = false;
    view.replay = tmvs_mp::game::replayEditor();
    view.jitter[0] = 0.0f;
    view.jitter[1] = 0.0f;
    view.focus[0] = -1.0f;
    view.focus[1] = -1.0f;
    return view;
}

bool ReplaceToneMap(ID3D11DeviceContext* ctx) {
    if (!GetTmvsEnabledAtomic().load(std::memory_order_relaxed) ||
        !tmvs_mp::options::current().hdrStage ||
        !g_frame.rtv) {
        return false;
    }
    if (!EnsureRenderer()) return false;
    if (g_lookDirty.load(std::memory_order_relaxed)) PrepareLookForCurrentFrame();

    ID3D11ShaderResourceView* in[2] = {};
    ctx->PSGetShaderResources(0, 2, in);
    ID3D11Buffer* constants = nullptr;
    ctx->PSGetConstantBuffers(0, 1, &constants);

    ResolveCar();
    if (g_activeEye == 0 && g_device) {
        if (VRRtx::IsActive()) {
            tmvs_mp::hooks::Inside guard;
            VRRtxScene::TickFrame(g_device, ctx, GameHooks::GetCurrentRootMapPtr());
        } else {
            tmvs_mp::hooks::Inside guard;
            VRRtx::ReleaseInactiveResources();
        }
    }
    tmvs_mp::EngineView view = BuildEngineView();
    bool done = false;
    {
        tmvs_mp::hooks::Inside guard;
        g_renderer.setActiveEye(g_activeEye);
        done = g_renderer.toneMap(ctx, g_frame.rtv, in[0], in[1], constants, g_look, view);
    }

    for (auto* v : in) {
        if (v) v->Release();
    }
    if (constants) constants->Release();
    return done;
}

bool InjectIntoTarget(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* targetRtv,
                      tmvs_mp::hooks::Placed where, ID3D11RenderTargetView* outOverrideRtv = nullptr) {
    if (!ctx || !targetRtv || !GetTmvsEnabledAtomic().load(std::memory_order_relaxed)) return false;
    if (!EnsureRenderer()) return false;
    if (g_lookDirty.load(std::memory_order_relaxed)) PrepareLookForCurrentFrame();
    if (g_activeEye == 0 && !VRRtx::IsActive()) {
        tmvs_mp::hooks::Inside guard;
        VRRtx::ReleaseInactiveResources();
    }

    tmvs_mp::EngineView view = BuildEngineView();
    bool ok = false;
    {
        tmvs_mp::hooks::Inside guard;
        g_renderer.setActiveEye(g_activeEye);
        ok = g_renderer.apply(ctx, targetRtv, view, g_look, tmvs_mp::options::current(), g_frame.toneMapped, outOverrideRtv);
    }
    if (ok) {
        g_frame.placed = where;
        g_frame.injected = true;
    }
    return ok;
}

void ResetPassStateKeepBindings() {
    const tmvs_mp::ShaderInfo ps = g_frame.ps;
    ID3D11RenderTargetView* rtv = g_frame.rtv;
    ID3D11Resource* rt = g_frame.rt;
    ID3D11Resource* ds = g_frame.ds;
    const UINT rtW = g_frame.rtW, rtH = g_frame.rtH, dsW = g_frame.dsW, dsH = g_frame.dsH;
    g_frame = PassState{};
    g_frame.ps = ps;
    g_frame.rtv = rtv;
    g_frame.rt = rt;
    g_frame.ds = ds;
    g_frame.rtW = rtW;
    g_frame.rtH = rtH;
    g_frame.dsW = dsW;
    g_frame.dsH = dsH;
}

void FinishPassAfterDraw(ID3D11DeviceContext* ctx) {
    if (g_waterFogBound) {
        g_waterFogBound = false;
        tmvs_mp::water::endFog(ctx);
    }
    if (g_waterCalmSet) {
        g_waterCalmSet = false;
        tmvs_mp::watercalm::end(ctx);
    }
    if (g_softShadowBound) {
        g_softShadowBound = false;
        tmvs_mp::softshadow::end(ctx);
    }
}

int FindBuiltInPresetIndex(const std::string& name) {
    for (int i = 0; i < kBuiltInPresetCount; ++i) {
        const char* pn = tmshaders::presetName(static_cast<tmshaders::Preset>(i));
        if (pn && _stricmp(pn, name.c_str()) == 0) return i;
    }
    return -1;
}

void NotifySettingMutated() {
    tmshaders::Config& cfg = tmshaders::Config::get();
    cfg.preset = tmshaders::kCustomPreset;
    cfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

} // namespace

// -----------------------------------------------------------------------------
// tmvs_mp::hooks linkage implementation (replaces standalone maniaplanet/hooks.cpp)
// -----------------------------------------------------------------------------
namespace tmvs_mp {
namespace hooks {

Inside::Inside() { ++t_tmvsInside; }
Inside::~Inside() { --t_tmvsInside; }
bool inside() { return t_tmvsInside != 0; }

void onDevice(ID3D11Device*) {}
void onSwapChain(IDXGISwapChain*) {}

const Stats& stats() { return g_stats; }

Effects* effects() {
    if (!g_rendererReady) return nullptr;
    g_renderer.setActiveEye(g_activeEye);
    return &g_renderer.effects();
}

const char* autoQualityReduced() {
    return g_autoQuality.reducedCount() ? g_autoQuality.summary() : nullptr;
}

bool videoExport() { return false; }

} // namespace hooks
} // namespace tmvs_mp

// -----------------------------------------------------------------------------
// Public TMVSBridge API
// -----------------------------------------------------------------------------
namespace TMVSBridge {

void Initialize() {
    bool expected = false;
    if (!g_initialized.compare_exchange_strong(expected, true)) return;

    std::lock_guard<std::mutex> lock(g_stateMutex);
    tmshaders::Config& cfg = tmshaders::Config::get();
    cfg.load();
    tmvs_mp::options::load();

    // Sync initial enabled flag from VRConfig (tm2_vr.ini is authoritative for VR mod)
    {
        std::lock_guard<std::mutex> vLock(GetVRConfigMutex());
        cfg.settings.enabled = GetVRConfig().tmvsEnabled;
        GetTmvsEnabledAtomic().store(GetVRConfig().tmvsEnabled, std::memory_order_relaxed);
        g_cachedVrQuality.store(std::clamp(GetVRConfig().tmvsVrQuality, 0, 2), std::memory_order_relaxed);
        g_cachedSmaaQuality.store(std::clamp(GetVRConfig().tmvsSmaaQuality, 0, 3), std::memory_order_relaxed);
        g_cachedAutoSuppressSharpen.store(GetVRConfig().tmvsAutoSuppressSharpenWithCas, std::memory_order_relaxed);
    }
    PrepareLookForCurrentFrame();
    LOG("TMVS: Integrated ManiaPlanet D3D11 core initialized (preset=%s, enabled=%d)",
        cfg.preset.c_str(), cfg.settings.enabled ? 1 : 0);
}

void Shutdown(bool processTerminating) {
    if (!processTerminating) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        tmshaders::audio::shutdown();
        ReleaseCachedBackBuffer();
        if (g_rendererReady) {
            tmvs_mp::hooks::Inside guard;
            g_renderer.release();
            g_rendererReady = false;
        }
        g_rendererFailed = false;
        VRRtxScene::Shutdown(false);
        VRRtx::Shutdown(false);
        {
            tmvs_mp::hooks::Inside guard;
            tmvs_mp::softshadow::release();
            tmvs_mp::lights::release();
            tmvs_mp::water::release();
        }
        ReleaseTextures();
        ReleaseShadow();
        {
            std::unique_lock<std::shared_mutex> sl(g_shaderLock);
            g_shaders.clear();
        }
        g_isSceneV.clear();
        g_resSizeCache.clear();
        if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
        if (g_device) { g_device->Release(); g_device = nullptr; }
        g_swapChain = nullptr;
        g_initialized.store(false, std::memory_order_release);
    }
}

bool IsEnabled() {
    return GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
}

bool IsInside() {
    return t_tmvsInside != 0;
}

void OnDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* immediateCtx) {
    if (!device) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_device != device) {
        if (g_device) g_device->Release();
        g_device = device;
        g_device->AddRef();
    }
    if (immediateCtx && g_ctx != immediateCtx) {
        if (g_ctx) g_ctx->Release();
        g_ctx = immediateCtx;
        g_ctx->AddRef();
    }
    if (g_device) {
        tmvs_mp::hooks::Inside guard;
        VRRtx::ProbeCapabilities(g_device);
    }
}

void OnSwapChainCreated(IDXGISwapChain* sc) {
    if (!sc) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_swapChain) {
        g_swapChain = sc;
        DXGI_SWAP_CHAIN_DESC sd{};
        if (SUCCEEDED(sc->GetDesc(&sd))) {
            g_stats.width = sd.BufferDesc.Width;
            g_stats.height = sd.BufferDesc.Height;
        }
        if (!g_device) {
            ID3D11Device* dev = nullptr;
            if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
                g_device = dev; // retains ref
                ID3D11DeviceContext* ctx = nullptr;
                g_device->GetImmediateContext(&ctx);
                if (ctx) {
                    if (g_ctx) g_ctx->Release();
                    g_ctx = ctx; // retains ref
                }
            }
        }
        if (g_device) {
            tmvs_mp::hooks::Inside guard;
            VRRtx::ProbeCapabilities(g_device);
        }
        EnsureRenderer();
    }
}

void OnResizeBuffers(UINT width, UINT height) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    tmvs_mp::hooks::Inside guard;
    ReleaseCachedBackBuffer();
    if (g_rendererReady) {
        g_renderer.releaseTargets();
    }
    VRRtx::ReleaseTargets();
    VRRtxScene::OnResizeBuffers();
    tmvs_mp::lights::release();
    tmvs_mp::water::release();
    ReleaseTextures();
    ReleaseShadow();
    g_isSceneV.clear();
    g_resSizeCache.clear();
    g_frame = PassState{};
    g_stats.width = width;
    g_stats.height = height;
    g_cameraThisFrame = false;
    g_depthLockedThisEye = false;
    g_lastLoggedDepthRes = nullptr;
    g_shadowSeen = false;
    g_carCount = 0;
    g_eye0ResolvedCarValid = false;
    g_prevFrameCarValid = false;
}

void OnCreatePixelShader(ID3D11PixelShader* ps, const void* bytecode, SIZE_T size) {
    if (!ps || !bytecode || size == 0 || t_tmvsInside != 0) return;

    tmvs_mp::ShaderInfo info = tmvs_mp::shaderdb::identify(bytecode, size);
    if (info.role == tmvs_mp::Role::Scene || info.role == tmvs_mp::Role::Unknown) {
        if (info.role == tmvs_mp::Role::Scene) {
            info.lightSlot = tmvs_mp::shaderdb::lightTextureSlot(bytecode, size);
        }
        info.rtxDiffuseSlot = tmvs_mp::shaderdb::diffuseTextureSlot(bytecode, size);
        if (tmvs_mp::shaderdb::hasDiscardOpcode(bytecode, size)) {
            info.flags |= tmvs_mp::kShaderFlagRtxHasDiscard;
        }
    }
    if (info.name && std::strcmp(info.name, "Tech3/DeferredShadowPssm_p") == 0) {
        info.flags |= tmvs_mp::kShaderFlagShadowPssm;
        tmvs_mp::softshadow::noteEngineShader(ps, bytecode, size);
    }
    if (info.name && std::strcmp(info.name, "Tech3/CarSkin_DefWrite_p") == 0) {
        info.flags |= tmvs_mp::kShaderFlagCarSkin;
    }
    if (tmvs_mp::water::isFogShader(info.name)) {
        info.flags |= tmvs_mp::kShaderFlagWaterFog;
        info.depthSlot = tmvs_mp::shaderdb::textureSlot(bytecode, size, "TMapDepth");
    }
    if (info.role == tmvs_mp::Role::ToneMap && info.name && std::strncmp(info.name, "Effects/", 8) == 0) {
        info.flags |= tmvs_mp::kShaderFlagEffectsTone;
    }
    if (tmvs_mp::watercalm::isSurfaceShader(info.name)) {
        info.waterNormalSlot = tmvs_mp::shaderdb::textureSlot(bytecode, size, "TMapNormal");
    }
    if (info.name) {
        const char* nm = info.name;
        const bool isCarBody = (std::strstr(nm, "CarSkin") != nullptr ||
                                std::strstr(nm, "CarDetails") != nullptr ||
                                std::strstr(nm, "CarRim") != nullptr ||
                                std::strstr(nm, "CarWheel") != nullptr ||
                                std::strstr(nm, "CarInterior") != nullptr ||
                                std::strstr(nm, "CarPilot") != nullptr ||
                                std::strstr(nm, "BodyAnim") != nullptr ||
                                std::strstr(nm, "CharAnim") != nullptr ||
                                std::strstr(nm, "Vehicle") != nullptr ||
                                std::strstr(nm, "Wheel") != nullptr ||
                                std::strstr(nm, "Rim") != nullptr ||
                                std::strstr(nm, "Dyna_") != nullptr);
        const bool isDefRead = (std::strstr(nm, "DefRead") != nullptr);
        const bool isNonSolidCar = (std::strstr(nm, "CarGlass") != nullptr ||
                                    std::strstr(nm, "CarGhost") != nullptr ||
                                    std::strstr(nm, "PeelDepth") != nullptr ||
                                    std::strstr(nm, "PeelDiff") != nullptr ||
                                    std::strstr(nm, "PeelZ") != nullptr ||
                                    std::strstr(nm, "DriverCrash") != nullptr ||
                                    std::strstr(nm, "LightTrail") != nullptr ||
                                    std::strstr(nm, "GrassMarkFence") != nullptr ||
                                    std::strstr(nm, "Shield") != nullptr);
        if (isDefRead) {
            info.flags |= tmvs_mp::kShaderFlagRtxDefRead;
        }
        if (isCarBody && isDefRead) {
            info.flags |= tmvs_mp::kShaderFlagRtxExclude;
        } else if (isCarBody && !isNonSolidCar) {
            info.flags |= tmvs_mp::kShaderFlagRtxDynamic;
        }
        static const char* const kRtxExcludeSubstr[] = {
            "Shadow", "Fog",
            "Decal2d", "DecalSprite", "DeferredDecal", "Decal3d", "Decal 2d", "Decal Sprite", "_Decal_2d",
            "DecalGeom", "DefDecal", "GrassMarkFence", "SoapBubble", "TAdd", "RenderOverlay", "ReflectLQ",
            "DeferredGeom", "Deferred_", "DeferredFull", "DeferredImageReflects",
            "DeferredCameraMotion", "DeferredDeComp", "DeferredFaceNormal", "DeferredLightFx",
            "LProbe", "DeferredRead",
            "FakeOcc", "LightBall", "LightSpot", "Projector", "GeomLProbe",
            "InvisibleBlack", "EditorHelpers", "TreeSprite", "Impostor",
            "GrassFence", "Alpha01", "PeelDepth", "PeelDiff", "PeelZ",
            "CarGlass", "CarGhost", "SphereShield", "VehicleShield",
            "Sea", "WaterFall", "Clouds", "Sprite", "Particle",
            "Stars", "LightMap/", "TitleCover", "MiniMap", "DriverCrash"
        };
        for (const char* sub : kRtxExcludeSubstr) {
            if (std::strstr(nm, sub) != nullptr) {
                info.flags |= tmvs_mp::kShaderFlagRtxExclude;
                break;
            }
        }
    }

    std::unique_lock<std::shared_mutex> sl(g_shaderLock);
    g_shaders[ps] = info;
    ++g_stats.shadersCreated;
    if (info.name) ++g_stats.shadersKnown;
}

void OnCreateInputLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* descs, UINT count) {
    if (t_tmvsInside != 0) return;
    VRRtxScene::OnCreateInputLayout(il, descs, count);
}

void OnCreateVertexShader(ID3D11VertexShader* vs, const void* bytecode, SIZE_T size) {
    if (t_tmvsInside != 0) return;
    VRRtxScene::OnCreateVertexShader(vs, bytecode, size);
}

void OnPSSetShader(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps) {
    if (!IsMainContext(ctx)) return;
    tmvs_mp::ShaderInfo info;
    if (ps) {
        std::shared_lock<std::shared_mutex> sl(g_shaderLock);
        auto it = g_shaders.find(ps);
        if (it != g_shaders.end()) info = it->second;
    }
    g_frame.ps = info;
}

void OnVSSetShader(ID3D11DeviceContext* ctx, ID3D11VertexShader* vs) {
    if (!IsMainContext(ctx)) return;
    VRRtxScene::OnVSSetShader(ctx, vs);
}

void OnIASetInputLayout(ID3D11DeviceContext* ctx, ID3D11InputLayout* il) {
    if (!IsMainContext(ctx)) return;
    VRRtxScene::OnIASetInputLayout(ctx, il);
}

void OnOMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* bs) {
    if (!IsMainContext(ctx)) return;
    VRRtxScene::OnOMSetBlendState(ctx, bs);
}

void OnClearState(ID3D11DeviceContext* ctx) {
    if (!IsMainContext(ctx)) return;
    VRRtxScene::OnClearState(ctx);
}

void OnOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT count,
                          ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!IsMainContext(ctx)) return;
    g_frame.rtv = (count > 0 && rtvs) ? rtvs[0] : nullptr;
    g_frame.rt = ResourceOfView(g_frame.rtv);
    SizeOfResource(g_frame.rt, g_frame.rtW, g_frame.rtH);
    g_frame.ds = ResourceOfView(dsv);
    SizeOfResource(g_frame.ds, g_frame.dsW, g_frame.dsH);
}

void OnMap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, D3D11_MAP type,
           D3D11_MAPPED_SUBRESOURCE* mapped) {
    if (!IsMainContext(ctx) || !res || !mapped || sub != 0) return;
    if (g_activeEye == 0 && VRRtx::IsActive()) {
        VRRtxScene::OnMap(ctx, res, sub, type, mapped);
    }
    if (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE) {
        const UINT sz = SceneBufferSize(res);
        if (sz > 0) {
            SceneVCopy* copy = GetSceneVCopy(res, true);
            copy->mapped = mapped->pData;
            copy->size = sz;
        }
    }
}

void OnUnmap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub) {
    if (!IsMainContext(ctx) || !res || sub != 0) return;
    VRRtxScene::OnUnmap(ctx, res, sub);
    SceneVCopy* copy = GetSceneVCopy(res, false);
    if (copy && copy->mapped) {
        std::memcpy(copy->data, copy->mapped, copy->size);
        copy->mapped = nullptr;
        copy->filled = true;
    }
}

void OnUpdateSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub,
                         const D3D11_BOX* box, const void* data) {
    if (!IsMainContext(ctx) || !res || sub != 0 || !data) return;
    if (g_activeEye == 0 && VRRtx::IsActive()) {
        VRRtxScene::OnUpdateSubresource(ctx, res, sub, box, data);
    }
    if (box != nullptr) return;
    const UINT sz = SceneBufferSize(res);
    if (sz > 0) {
        SceneVCopy* copy = GetSceneVCopy(res, true);
        std::memcpy(copy->data, data, sz);
        copy->size = sz;
        copy->filled = true;
    }
}

void FlushPendingWater(ID3D11DeviceContext* ctx, ID3D11Resource* srcRes) {
    (void)srcRes;
    if (!tmvs_mp::water::pending() || !IsMainContext(ctx) || !IsEnabled()) return;
    tmvs_mp::hooks::Inside guard;
    tmvs_mp::water::compose(ctx, g_tex[tmvs_mp::kTexDiffuse], g_tex[tmvs_mp::kTexNormal], g_tex[tmvs_mp::kTexLightMask]);
}

void OnDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT instanceCount,
                   UINT startIndex, INT baseVertex, UINT startInstance) {
    if (!IsMainContext(ctx) || g_activeEye != 0 || !VRRtx::IsActive()) return;
    const PassState& f = g_frame;
    const bool skipByPsRole = (f.phase != Phase::Scene ||
                               f.ps.role == tmvs_mp::Role::Post ||
                               f.ps.role == tmvs_mp::Role::ToneMap ||
                               f.ps.role == tmvs_mp::Role::Ui ||
                               (f.ps.flags & tmvs_mp::kShaderFlagWaterFog) != 0 ||
                               (f.ps.flags & tmvs_mp::kShaderFlagRtxExclude) != 0);
    const bool isMainGbufPass = (f.rt != nullptr && g_stats.width > 0 && g_stats.height > 0 &&
                                 f.rtW == g_stats.width && f.rtH == g_stats.height);
    const bool allowDynamic = (f.ps.flags & tmvs_mp::kShaderFlagRtxDynamic) != 0 && isMainGbufPass;
    const bool isDefRead = (f.ps.flags & tmvs_mp::kShaderFlagRtxDefRead) != 0;
    const bool isUnknownPs = (f.ps.name == nullptr);
    const int8_t lightSlot = (f.ps.lightSlot != tmvs_mp::kNoSlot)
                                 ? static_cast<int8_t>(f.ps.lightSlot)
                                 : int8_t(-1);
    const int8_t diffuseSlot = (f.ps.rtxDiffuseSlot != tmvs_mp::kNoSlot)
                                   ? static_cast<int8_t>(f.ps.rtxDiffuseSlot)
                                   : int8_t(-1);
    const bool isAdditive = (f.light.kind == tmvs_mp::lights::Kind::Added);
    const bool psHasDiscard = (f.ps.flags & tmvs_mp::kShaderFlagRtxHasDiscard) != 0;
    tmvs_mp::hooks::Inside guard;
    VRRtxScene::OnDrawIndexed(ctx, indexCount, instanceCount, startIndex, baseVertex, startInstance,
                              true, skipByPsRole, lightSlot, isAdditive, allowDynamic, isMainGbufPass,
                              isUnknownPs, isDefRead, diffuseSlot, psHasDiscard);
}

bool PreDraw(ID3D11DeviceContext* ctx) {
    if (!IsMainContext(ctx) || !IsEnabled()) return false;

    PassState& f = g_frame;
    ++f.draws;
    f.light = tmvs_mp::lights::Draw{};
    tmvs_mp::Role role = f.ps.role;
    if (role == tmvs_mp::Role::ToneMap && !(f.ps.flags & tmvs_mp::kShaderFlagEffectsTone)) {
        role = tmvs_mp::Role::Scene;
    }

    // Compose pending water fog before any non-fog draw
    if (tmvs_mp::water::pending() && !(f.ps.flags & tmvs_mp::kShaderFlagWaterFog)) {
        tmvs_mp::hooks::Inside guard;
        tmvs_mp::water::compose(ctx, g_tex[tmvs_mp::kTexDiffuse], g_tex[tmvs_mp::kTexNormal], g_tex[tmvs_mp::kTexLightMask]);
    }

    if (role == tmvs_mp::Role::ToneMap && f.rt && ScreenSized(f.rtW, f.rtH)) {
        ID3D11ShaderResourceView* tmIn[2] = {};
        ctx->PSGetShaderResources(0, 2, tmIn);
        for (int i = 0; i < 2; ++i) {
            if (!tmIn[i]) continue;
            ID3D11Resource* res = nullptr;
            tmIn[i]->GetResource(&res);
            tmIn[i]->Release();
            SetTexture(i == 0 ? tmvs_mp::kTexHdr : tmvs_mp::kTexExposure, res);
            if (res) res->Release();
        }
        if (tmvs_mp::options::current().engineLightDraws) {
            SetTexture(tmvs_mp::kTexLights, tmvs_mp::lights::frameTexture(g_tex[tmvs_mp::kTexHdr]));
        } else {
            SetTexture(tmvs_mp::kTexLights, nullptr);
        }
        f.phase = Phase::Post;
        f.postImage = f.rt;
        f.postRtv = f.rtv;
        f.toneMapSeen = true;
        f.toneMapped = ReplaceToneMap(ctx);
        tmvs_mp::water::endRender();
        return f.toneMapped;
    }

    if (f.phase == Phase::Scene) {
        if (f.ds && !g_depthLockedThisEye && ScreenSized(f.dsW, f.dsH)) {
            const bool exactFull = (f.dsW == g_stats.width && f.dsH == g_stats.height);
            const bool rtMatches = (!f.rt) || (f.rtW == f.dsW && f.rtH == f.dsH);
            if (exactFull && rtMatches) {
                UINT dw = 0, dh = 0;
                DXGI_FORMAT df = DXGI_FORMAT_UNKNOWN;
                if (IsReadableDepthResource(f.ds, dw, dh, df)) {
                    SetTexture(tmvs_mp::kTexDepth, f.ds);
                    g_depthLockedThisEye = true;
                    if (g_lastLoggedDepthRes != f.ds) {
                        g_lastLoggedDepthRes = f.ds;
                        LOG("TMVS: Locked main scene depth buffer (%ux%u, fmt=%d)", dw, dh, static_cast<int>(df));
                    }
                }
            } else if (!g_tex[tmvs_mp::kTexDepth]) {
                UINT dw = 0, dh = 0;
                DXGI_FORMAT df = DXGI_FORMAT_UNKNOWN;
                if (IsReadableDepthResource(f.ds, dw, dh, df)) {
                    SetTexture(tmvs_mp::kTexDepth, f.ds);
                }
            }
        }
        if (f.ps.flags & tmvs_mp::kShaderFlagShadowPssm) {
            TakeShadowPass(ctx);
            const float lightSize = tmvs_mp::options::current().softShadows;
            if (lightSize > 0.0f) {
                tmvs_mp::softshadow::Params sp;
                sp.lightSize = lightSize;
                g_softShadowBound = tmvs_mp::softshadow::begin(ctx, sp);
            }
        }
        if ((f.ps.flags & tmvs_mp::kShaderFlagCarSkin) && f.rt && ScreenSized(f.rtW, f.rtH)) {
            TakeCar(ctx);
        }
        if (tmvs_mp::options::current().engineLightDraws && g_device) {
            f.light = tmvs_mp::lights::classify(g_device, ctx, f.ps, f.rtv, f.rt, f.rt && ScreenSized(f.rtW, f.rtH));
        }

        const bool lightingRead = f.ps.reads(tmvs_mp::kSlotNormal) || f.ps.reads(tmvs_mp::kSlotDiffuse);
        if (lightingRead && !g_cameraThisFrame && f.rt && ScreenSized(f.rtW, f.rtH)) {
            TakeCamera(ctx);
        }
        if ((lightingRead || f.ps.reads(tmvs_mp::kSlotSpecular) || f.ps.reads(tmvs_mp::kSlotLightMask) || f.ps.reads(tmvs_mp::kSlotMotion)) &&
            f.rt && ScreenSized(f.rtW, f.rtH)) {
            TakeSceneTextures(ctx, f.ps, f.texturesTaken);
            if (!(f.texturesTaken & (1u << tmvs_mp::kTexMotion))) {
                ID3D11RenderTargetView* rtv[2] = {};
                ctx->OMGetRenderTargets(2, rtv, nullptr);
                if (rtv[1]) {
                    D3D11_RENDER_TARGET_VIEW_DESC d{};
                    rtv[1]->GetDesc(&d);
                    if (d.Format == DXGI_FORMAT_R16G16_FLOAT) {
                        SetTexture(tmvs_mp::kTexMotion, ResourceOfView(rtv[1]));
                        f.texturesTaken |= 1u << tmvs_mp::kTexMotion;
                    }
                }
                for (auto* v : rtv) {
                    if (v) v->Release();
                }
            }
        }

        if (role == tmvs_mp::Role::Scene && (f.ps.flags & tmvs_mp::kShaderFlagWaterFog) && f.rt && ScreenSized(f.rtW, f.rtH) && g_device) {
            tmvs_mp::water::Params wp;
            wp.clarity = std::clamp(g_lookSettings.waterClarity, 0.0f, 1.0f);
            wp.splash = (g_lookSettings.waterSplash > 0.0f || VRRtx::IsActive()) && tmvs_mp::options::current().hdrStage;
            wp.time = EffectiveFrameTime();
            g_waterFogBound = tmvs_mp::water::beginFog(g_device, ctx, f.ps, wp);
        }
        if (role == tmvs_mp::Role::Scene && f.ps.waterNormalSlot != tmvs_mp::kNoSlot &&
            g_lookSettings.waterLook == 3 && g_lookSettings.waterCalm > 0.0f) {
            g_waterCalmSet = tmvs_mp::watercalm::begin(ctx, f.ps.waterNormalSlot, g_lookSettings.waterCalm);
        }
        return false;
    }

    if (f.phase != Phase::Post) return false;
    if (role == tmvs_mp::Role::Post || role == tmvs_mp::Role::ToneMap) {
        if (f.rt && ScreenSized(f.rtW, f.rtH)) {
            f.postImage = f.rt;
            f.postRtv = f.rtv;
        }
        return false;
    }
    const bool full = f.rt && ScreenSized(f.rtW, f.rtH);
    if (full && f.rt != f.postImage) {
        if (ReadsResource(ctx, f.postImage)) {
            f.postImage = f.rt;
            f.postRtv = f.rtv;
        }
        return false;
    }
    if (!full && !ReadsResource(ctx, f.postImage)) return false;

    f.phase = Phase::Done;
    f.hudShader = f.ps.name ? f.ps.name : "(unknown)";
    if (!f.injected && f.postRtv) {
        InjectIntoTarget(ctx, f.postRtv, tmvs_mp::hooks::Placed::BeforeHud);
    }
    return false;
}

void PostDraw(ID3D11DeviceContext* ctx, bool skipped, void (*redrawFn)(void*), void* userData) {
    if (!IsMainContext(ctx)) return;
    FinishPassAfterDraw(ctx);

    const tmvs_mp::lights::Draw d = g_frame.light;
    g_frame.light = tmvs_mp::lights::Draw{};
    if (!skipped && d.kind != tmvs_mp::lights::Kind::None && redrawFn) {
        tmvs_mp::hooks::Inside guard;
        tmvs_mp::lights::Saved saved;
        tmvs_mp::lights::save(ctx, saved);
        for (int pass = 0; tmvs_mp::lights::setup(ctx, d, pass, saved); ++pass) {
            redrawFn(userData);
        }
        tmvs_mp::lights::restore(ctx, saved);
    }
}

void BeginVrFrame() {
    g_vrFrameTime = NowSeconds();
    g_vrFrameStarted = true;
    ++g_frameCounter;
    g_eye0ResolvedCarValid = false;
    g_dualEyePass = false;
    g_sawDualEyeThisFrame = false;
}

void BeginEyePass(int eyeIdx, bool isDualEye) {
    g_activeEye = (eyeIdx == 1) ? 1 : 0;
    if (g_activeEye == 0) {
        VRRtxScene::BeginEye0Frame(g_prevFrameCarValid, g_prevFrameCarPos);
    }
    g_dualEyePass = isDualEye;
    if (isDualEye && g_activeEye == 1) g_sawDualEyeThisFrame = true;
    g_renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);

    ResetPassStateKeepBindings();
    g_cameraThisFrame = false;
    g_depthLockedThisEye = false;
    g_shadowSeen = false;
    g_carCount = 0;
    g_car.valid = false;
    {
        tmvs_mp::hooks::Inside guard;
        tmvs_mp::lights::endFrame();
        tmvs_mp::water::endFrame();
    }
    if (g_device && IsEnabled()) {
        EnsureRenderer();
    }
    if (g_rendererReady) {
        g_renderer.setActiveEye(g_activeEye);
    }
    PrepareLookForCurrentFrame();
}

bool FinishEyePass(int eyeIdx, ID3D11DeviceContext* ctx, ID3D11Texture2D* backBuffer,
                   ID3D11RenderTargetView* outOverrideRtv) {
    if (!IsEnabled() || !ctx || !backBuffer) return false;
    if (g_frame.injected || !g_frame.toneMapSeen) return false;

    g_activeEye = (eyeIdx == 1) ? 1 : 0;
    if (!g_device) {
        ID3D11Device* dev = nullptr;
        backBuffer->GetDevice(&dev);
        if (dev) {
            g_device = dev;
        }
    }
    if (!g_device) return false;

    bool applied = false;
    ID3D11RenderTargetView* targetRtv = nullptr;
    bool ownsRtv = false;
    if (backBuffer == g_cachedBackBuffer && g_cachedBackBufferRtv) {
        targetRtv = g_cachedBackBufferRtv;
    } else if (SUCCEEDED(g_device->CreateRenderTargetView(backBuffer, nullptr, &targetRtv)) && targetRtv) {
        ownsRtv = true;
    }
    if (targetRtv) {
        applied = InjectIntoTarget(ctx, targetRtv, tmvs_mp::hooks::Placed::BeforeHud, outOverrideRtv);
        g_frame.phase = Phase::Done;
        if (ownsRtv) targetRtv->Release();
    }

    if (g_rendererReady) {
        const float ms = g_renderer.effects().profilerForEye(g_activeEye).total();
        if (g_activeEye == 0) g_uiGpuMs0.store(ms, std::memory_order_relaxed);
        else g_uiGpuMs1.store(ms, std::memory_order_relaxed);
    }
    return applied;
}

void OnPresent(IDXGISwapChain* sc, ID3D11Texture2D* backBuffer) {
    if (!g_initialized.load(std::memory_order_acquire) || !sc) return;
    if (g_swapChain && sc != g_swapChain) return;
    if (!g_swapChain) OnSwapChainCreated(sc);
    if (!g_ctx || !g_device) return;

    g_renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    EnsureCachedBackBuffer(sc);

    const bool enabled = IsEnabled();
    if (enabled && !g_frame.injected && g_frame.toneMapSeen && backBuffer) {
        FinishEyePass(g_activeEye, g_ctx, backBuffer, nullptr);
    }

    // Update live stats snapshot
    const bool effectsRan = enabled && g_frame.toneMapped && g_rendererReady && g_renderer.effectsRan();
    g_stats.toneMapSeen = g_frame.toneMapSeen;
    g_stats.placed = g_frame.placed;
    g_stats.hudShader = g_frame.hudShader;
    g_stats.toneMapped = g_frame.toneMapped;
    g_stats.effectsRan = effectsRan;
    g_stats.cameraFound = g_cameraThisFrame;
    g_stats.depthFound = g_rendererReady && g_renderer.hasDepthView();
    g_stats.depthFormat = g_rendererReady ? g_renderer.depthFormat() : DXGI_FORMAT_UNKNOWN;

    g_uiEffectsRan.store(effectsRan, std::memory_order_relaxed);
    g_uiHdrStageRan.store(g_frame.toneMapped, std::memory_order_relaxed);
    g_uiCameraFound.store(g_cameraThisFrame, std::memory_order_relaxed);
    g_uiDepthFound.store(g_stats.depthFound, std::memory_order_relaxed);
    g_uiCarValid.store(g_car.valid || g_eye0ResolvedCarValid, std::memory_order_relaxed);

    if (g_rendererReady) {
        const tmvs_mp::Profiler& p0 = g_renderer.effects().profilerForEye(0);
        const tmvs_mp::Profiler& p1 = g_renderer.effects().profilerForEye(1);
        g_uiGpuMs0.store(p0.total(), std::memory_order_relaxed);
        g_uiGpuMs1.store(g_sawDualEyeThisFrame ? p1.total() : 0.0f, std::memory_order_relaxed);

        tmvs_mp::Profiler combined;
        const tmvs_mp::Profiler* evalProf = &p0;
        if (g_sawDualEyeThisFrame) {
            combined.setCombined(p0, p1);
            evalProf = &combined;
        } else if (g_activeEye == 1) {
            evalProf = &p1;
        }

        if (enabled) {
            g_autoQuality.onFrame(NowSeconds(), effectsRan, *evalProf, tmshaders::Config::get().settings);
        }

        // Top-3 heaviest GPU passes (updated every 15 frames)
        if ((g_frameCounter % 15u) == 0u) {
            int topIdx[3] = { -1, -1, -1 };
            float topMs[3] = { 0.0f, 0.0f, 0.0f };
            for (int p = 0; p < tmvs_mp::kPassCount; ++p) {
                const float ms = evalProf->time(p);
                if (ms < 0.05f) continue;
                for (int slot = 0; slot < 3; ++slot) {
                    if (ms > topMs[slot]) {
                        for (int k = 2; k > slot; --k) {
                            topMs[k] = topMs[k - 1];
                            topIdx[k] = topIdx[k - 1];
                        }
                        topMs[slot] = ms;
                        topIdx[slot] = p;
                        break;
                    }
                }
            }
            char tmp[128] = {};
            size_t pos = 0;
            for (int i = 0; i < 3; ++i) {
                if (topIdx[i] < 0) break;
                const int written = snprintf(tmp + pos, sizeof(tmp) - pos, "%s%s %.1fms",
                                             pos > 0 ? " | " : "", tmvs_mp::passName(topIdx[i]), topMs[i]);
                if (written > 0 && static_cast<size_t>(written) < sizeof(tmp) - pos) {
                    pos += static_cast<size_t>(written);
                } else {
                    break;
                }
            }
            std::lock_guard<std::mutex> tl(g_topPassesMutex);
            std::memcpy(g_topPassesBuf, tmp, sizeof(g_topPassesBuf));
        }
    }

    // Mood detection (day / sunset / night)
    if (g_cameraThisFrame && g_frame.toneMapSeen) {
        static const tmshaders::Mood kByDayTime[] = { tmshaders::Mood::Night, tmshaders::Mood::Dusk, tmshaders::Mood::Day };
        const int dayMood = tmvs_mp::dayTimeMood(g_camera);
        const tmshaders::Mood mood = dayMood >= 0 ? kByDayTime[dayMood] : tmshaders::classifyMood(g_camera.sunColour);
        g_moodFrames = (mood == g_seenMood) ? (g_moodFrames + 1) : 0;
        g_seenMood = mood;
        if (g_moodFrames == 60) {
            tmshaders::Config::get().onMoodDetected(mood);
            g_lookDirty.store(true, std::memory_order_relaxed);
        }
    }

    // Periodic TMVS helpers (NEVER call gamecamera!)
    tmvs_mp::maplook::tick();
    tmvs_mp::game::tick();
    OnEnvOrMapTick();

    const VRGateFlags gates = ReadVRGates();
    if (gates.expEngineTweaks && enabled) {
        tmvs_mp::tweaks::tick(tmshaders::Config::get().settings, false);
        g_tweaksWereActive = true;
    } else if (g_tweaksWereActive) {
        tmshaders::Settings restore{};
        restore.viewDistance = 0;
        restore.blockDetail = 0;
        tmvs_mp::tweaks::tick(restore, false);
        g_tweaksWereActive = false;
    }

    tmshaders::Config::get().tick();
    {
        tmvs_mp::hooks::Inside guard;
        tmvs_mp::lights::endFrame();
        tmvs_mp::water::endFrame();
    }

    // Advance clock/state for next frame
    g_cameraMissed = g_cameraThisFrame ? 0 : g_cameraMissed + 1;
    g_cameraThisFrame = false;
    g_shadowMissed = g_shadowSeen ? 0 : g_shadowMissed + 1;
    if (g_shadowMissed >= 4) g_shadow.valid = false;
    g_shadowSeen = false;
    g_car.valid = false;
    g_carCount = 0;
    g_eye0ResolvedCarValid = false;
    g_vrFrameStarted = false;
    g_dualEyePass = false;
    g_sawDualEyeThisFrame = false;
    g_activeEye = 0;
    ++g_frameCounter;
    if ((g_frameCounter % 600u) == 0u) g_resSizeCache.clear();
    ResetPassStateKeepBindings();
    PrepareLookForCurrentFrame();
}

void GetUiSnapshot(TMVSUiSnapshot& out) {
    out = {};
    out.initialized = g_initialized.load(std::memory_order_relaxed);
    out.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    out.effectsRan = g_uiEffectsRan.load(std::memory_order_relaxed);
    out.hdrStageRan = g_uiHdrStageRan.load(std::memory_order_relaxed);
    out.cameraFound = g_uiCameraFound.load(std::memory_order_relaxed);
    out.depthFound = g_uiDepthFound.load(std::memory_order_relaxed);
    out.gpuMsEye0 = g_uiGpuMs0.load(std::memory_order_relaxed);
    out.gpuMsEye1 = g_uiGpuMs1.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> tl(g_topPassesMutex);
        snprintf(out.topPassesSummary, sizeof(out.topPassesSummary), "%s", g_topPassesBuf);
    }

    out.vrQuality = g_cachedVrQuality.load(std::memory_order_relaxed);
    out.smaaQuality = g_cachedSmaaQuality.load(std::memory_order_relaxed);
    out.autoSuppressSharpenWithCas = g_cachedAutoSuppressSharpen.load(std::memory_order_relaxed);
    out.sharpenSuppressedByCas = g_uiSharpenSuppressedByCas.load(std::memory_order_relaxed);
    out.rtxMutedAoShadows = g_uiRtxMutedAoShadows.load(std::memory_order_relaxed);
    out.rtxMutedGiNeon = g_uiRtxMutedGiNeon.load(std::memory_order_relaxed);
    out.rtxMutedSsr = g_uiRtxMutedSsr.load(std::memory_order_relaxed);

    const char* aq = g_autoQuality.reducedCount() ? g_autoQuality.summary() : "";
    snprintf(out.autoQualSummary, sizeof(out.autoQualSummary), "%s", aq ? aq : "");

    const tmshaders::Config& cfg = tmshaders::Config::get();
    const tmshaders::Settings& s = cfg.settings;
    const tmvs_mp::Options& o = tmvs_mp::options::current();

    snprintf(out.activePresetName, sizeof(out.activePresetName), "%s", cfg.preset.c_str());
    const char* moodStr = (cfg.mood == tmshaders::Mood::Unknown) ? "Auto" : tmshaders::moodName(cfg.mood);
    snprintf(out.detectedMoodName, sizeof(out.detectedMoodName), "%s", moodStr ? moodStr : "Auto");
    out.mapLookActive = cfg.mapLookActive();

    out.presetIndex = FindBuiltInPresetIndex(cfg.preset);
    out.intensity = static_cast<int>(cfg.intensity);
    out.autoMood = cfg.autoMood;
    out.useMapLooks = cfg.useMapLooks;
    out.autoQuality = s.autoQuality;
    out.targetFps = s.targetFps;
    out.hdrStage = o.hdrStage;
    out.softShadows = o.softShadows;
    out.engineLightDraws = o.engineLightDraws;
    out.engineMoon = s.engineMoon;
    out.blackHoleMoon = o.blackHoleMoon;
    out.antiAliasing = s.antiAliasing;
    out.sharpen = s.sharpen;

    out.aoStrength = s.aoStrength;
    out.shadowStrength = s.shadowStrength;
    out.globalIllumination = s.globalIllumination;
    out.neonLight = s.neonLight;
    out.floodlights = s.floodlights;
    out.bloom = s.bloom;
    out.volumetricLight = s.volumetricLight;
    out.godRays = s.godRays;
    out.carHeadlights = s.carHeadlights;
    out.neonTrail = s.neonTrail;

    out.skyMode = s.skyMode;
    out.gameNight = s.gameNight;
    out.nightDepth = s.nightDepth;
    out.skyBrightness = s.skyBrightness;
    out.skyRotation = s.skyRotation;
    out.fogDensity = s.fogDensity;

    out.rain = s.rain;
    out.snow = s.snow;
    out.snowCover = s.snowCover;
    out.wetness = s.wetness;
    out.lightning = s.lightning;
    out.spray = s.spray;
    out.weatherSound = s.weatherSound;
    out.waterClarity = s.waterClarity;
    out.waterLook = s.waterLook;

    out.exposure = s.exposure;
    out.contrast = s.contrast;
    out.saturation = s.saturation;
    out.vibrance = s.vibrance;
    out.temperature = s.temperature;
    out.toneCurve = s.toneCurve;

    out.lensDrops = s.lensDrops;
    out.puddles = s.puddles;
    out.reflections = s.reflections;
    out.volumetricClouds = s.volumetricClouds;
    out.cloudCoverage = s.cloudCoverage;
    out.motionBlur = s.motionBlur;
    out.depthOfField = s.depthOfField;
    out.lensFlare = s.lensFlare;
    out.chromaticAberration = s.chromaticAberration;
    out.vignette = s.vignette;
    out.filmGrain = s.filmGrain;
    out.viewDistance = s.viewDistance;
    out.blockDetail = s.blockDetail;
    out.debugView = s.debugView;
}

void SetEnabled(bool on) {
    tmshaders::Config::get().settings.enabled = on;
    tmshaders::Config::get().markDirty();
    GetTmvsEnabledAtomic().store(on, std::memory_order_relaxed);
    g_lookDirty.store(true, std::memory_order_relaxed);
    if (!on) {
        // Silence weather sound cleanly when disabled
        tmshaders::audio::shutdown();
    }
}

void SetVrQuality(int q) {
    q = std::clamp(q, 0, 2);
    g_cachedVrQuality.store(q, std::memory_order_relaxed);
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void SetSmaaQuality(int q) {
    q = std::clamp(q, 0, 3);
    g_cachedSmaaQuality.store(q, std::memory_order_relaxed);
    tmshaders::Config::get().settings.antiAliasing = (q > 0) ? 1 : 0;
    tmshaders::Config::get().markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void SetAutoSuppressSharpen(bool on) {
    g_cachedAutoSuppressSharpen.store(on, std::memory_order_relaxed);
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void UpdateRtxSettings(const VRRtxSettings& s) {
    VRRtx::SetSettings(s);
    const bool rtxActive = (s.mode != 0);
    if (g_rendererReady) {
        g_renderer.effects().setRtxActive(rtxActive);
        g_renderer.effects().setRtxHandlesReflections(rtxActive && s.reflectStrength > 0.01f);
        if (rtxActive) {
            g_renderer.effects().setAllowSsr(false);
        }
    }
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void MarkLookDirty() {
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void SetPresetByIndex(int idx) {
    idx = ((idx % kBuiltInPresetCount) + kBuiltInPresetCount) % kBuiltInPresetCount;
    const char* name = tmshaders::presetName(static_cast<tmshaders::Preset>(idx));
    if (!name) return;
    tmshaders::Config::get().selectPreset(name);
    tmshaders::Config::get().settings.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    tmshaders::Config::get().markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void StepPreset(int delta) {
    tmshaders::Config& cfg = tmshaders::Config::get();
    int cur = FindBuiltInPresetIndex(cfg.preset);
    if (cur < 0) cur = 0;
    SetPresetByIndex(cur + delta);
}

void StepIntensity(int delta) {
    tmshaders::Config& cfg = tmshaders::Config::get();
    const int n = static_cast<int>(tmshaders::Intensity::Count);
    int cur = ((static_cast<int>(cfg.intensity) + delta) % n + n) % n;
    cfg.setIntensity(static_cast<tmshaders::Intensity>(cur));
    cfg.settings.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    cfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ToggleAutoMood() {
    tmshaders::Config& cfg = tmshaders::Config::get();
    cfg.autoMood = !cfg.autoMood;
    cfg.markDirty();
}

void ToggleUseMapLooks() {
    tmshaders::Config& cfg = tmshaders::Config::get();
    cfg.setUseMapLooks(!cfg.useMapLooks);
    cfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ResetCurrentPreset() {
    tmshaders::Config& cfg = tmshaders::Config::get();
    const bool keepEnabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    if (!cfg.revertToBase()) {
        int idx = FindBuiltInPresetIndex(cfg.basePreset());
        if (idx < 0) idx = 0;
        SetPresetByIndex(idx);
        return;
    }
    cfg.settings.enabled = keepEnabled;
    cfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ResetExpDefaultsToSafe() {
    tmshaders::Settings& s = tmshaders::Config::get().settings;
    s.viewDistance = 0;
    s.blockDetail = 0;
    s.debugView = 0;
    tmshaders::Config::get().markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

bool CopyShareCode(wchar_t* outStatus, size_t cap, bool ru) {
    const std::string code = tmshaders::shareCodeFor(tmshaders::Config::get().settings);
    const bool ok = tmshaders::copyTextToClipboard(code);
    if (outStatus && cap > 0) {
        swprintf_s(outStatus, cap, ok
            ? (ru ? L"Код TMVS1 скопирован в буфер обмена" : L"TMVS1 share code copied to clipboard")
            : (ru ? L"Ошибка копирования кода TMVS1" : L"Failed to copy TMVS1 share code"));
    }
    return ok;
}

bool PasteShareCode(wchar_t* outStatus, size_t cap, bool ru) {
    std::string text, err;
    if (!tmshaders::textFromClipboard(text, err)) {
        if (outStatus && cap > 0) {
            std::wstring errW(err.begin(), err.end());
            swprintf_s(outStatus, cap, ru ? L"Буфер обмена: %ls" : L"Clipboard: %ls", errW.c_str());
        }
        return false;
    }
    tmshaders::Config& cfg = tmshaders::Config::get();
    tmshaders::Settings look = cfg.settings;
    tmshaders::ShareStats st{};
    if (!tmshaders::decodeShareCode(text, look, st, err)) {
        if (outStatus && cap > 0) {
            std::wstring errW(err.begin(), err.end());
            swprintf_s(outStatus, cap, ru ? L"Код не распознан: %ls" : L"Invalid share code: %ls", errW.c_str());
        }
        return false;
    }
    look.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    cfg.settings = look;
    cfg.preset = tmshaders::kCustomPreset;
    cfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
    if (outStatus && cap > 0) {
        swprintf_s(outStatus, cap, ru ? L"Загружен код TMVS1 (%d парам.)" : L"Loaded TMVS1 code (%d settings)", st.applied);
    }
    return true;
}

void AdjustFloatSetting(const char* key, float delta, float minV, float maxV) {
    if (!key) return;
    tmshaders::Settings& s = tmshaders::Config::get().settings;
    for (const tmshaders::Field& f : tmshaders::fields()) {
        if (_stricmp(key, f.key) == 0 && f.kind == tmshaders::Field::Float) {
            float* p = reinterpret_cast<float*>(reinterpret_cast<char*>(&s) + f.offset);
            *p = std::clamp(std::roundf((*p + delta) * 1000.0f) / 1000.0f, minV, maxV);
            NotifySettingMutated();
            return;
        }
    }
}

void StepIntSetting(const char* key, int delta, int minV, int maxV, bool wrap) {
    if (!key) return;
    tmshaders::Settings& s = tmshaders::Config::get().settings;
    if (_stricmp(key, "DebugView") == 0) {
        int span = (maxV - minV) + 1;
        int nv = s.debugView + delta;
        if (wrap && span > 0) nv = minV + ((((nv - minV) % span) + span) % span);
        else nv = std::clamp(nv, minV, maxV);
        s.debugView = nv;
        g_lookDirty.store(true, std::memory_order_relaxed);
        return;
    }
    for (const tmshaders::Field& f : tmshaders::fields()) {
        if (_stricmp(key, f.key) == 0 && f.kind == tmshaders::Field::Int) {
            int* p = reinterpret_cast<int*>(reinterpret_cast<char*>(&s) + f.offset);
            int span = (maxV - minV) + 1;
            int nv = *p + delta;
            if (wrap && span > 0) {
                nv = minV + ((((nv - minV) % span) + span) % span);
            } else {
                nv = std::clamp(nv, minV, maxV);
            }
            *p = nv;
            if (_stricmp(key, "SkyMode") == 0) {
                switch (nv) {
                    case 0: s.skyColor[0] = 0.55f; s.skyColor[1] = 0.72f; s.skyColor[2] = 1.00f; s.tint = 0.0f; break;
                    case 1: s.skyColor[0] = 0.50f; s.skyColor[1] = 0.68f; s.skyColor[2] = 1.00f; s.tint = 0.0f; break;
                    case 2: s.skyColor[0] = 0.22f; s.skyColor[1] = 0.34f; s.skyColor[2] = 0.62f; s.tint = 0.0f; break;
                    case 3:
                        s.skyColor[0] = 0.28f; s.skyColor[1] = 0.32f; s.skyColor[2] = 0.48f;
                        s.tint = 0.0f;
                        if (s.skyEffectSize < 0.1f) s.skyEffectSize = 1.5f;
                        break;
                    case 4: s.skyColor[0] = 0.25f; s.skyColor[1] = 0.78f; s.skyColor[2] = 0.68f; break;
                    case 5: s.skyColor[0] = 0.36f; s.skyColor[1] = 0.46f; s.skyColor[2] = 0.72f; s.tint = 0.0f; break;
                    default: break;
                }
            }
            NotifySettingMutated();
            return;
        }
    }
}

void ToggleBoolSetting(const char* key) {
    if (!key) return;
    tmshaders::Settings& s = tmshaders::Config::get().settings;
    for (const tmshaders::Field& f : tmshaders::fields()) {
        if (_stricmp(key, f.key) == 0 && f.kind == tmshaders::Field::Bool) {
            bool* p = reinterpret_cast<bool*>(reinterpret_cast<char*>(&s) + f.offset);
            *p = !(*p);
            NotifySettingMutated();
            return;
        }
    }
}

void ApplyVisualStyleTmvsPairing(int stylePreset) {
    tmshaders::Settings& s = tmshaders::Config::get().settings;
    if (stylePreset == VR_RTX_STYLE_CLASSIC) {
        s.toneCurve = 1;
        s.contrast = 1.06f;
        s.saturation = 1.08f;
        s.vibrance = 0.25f;
        s.temperature = 0.08f;
        s.shadowTint = 0.25f;
        s.bloom = 0.09f;
    } else if (stylePreset == VR_RTX_STYLE_PHOTOREAL) {
        s.toneCurve = 3; // AgX
        s.contrast = 1.04f;
        s.saturation = 1.05f;
        s.vibrance = 0.22f;
        s.temperature = 0.04f;
        s.shadowTint = 0.15f;
        s.bloom = 0.06f;
    } else if (stylePreset == VR_RTX_STYLE_CINEMATIC) {
        s.toneCurve = 3; // AgX
        s.contrast = 1.11f;
        s.saturation = 1.18f;
        s.vibrance = 0.36f;
        s.temperature = -0.06f;
        s.shadowTint = 0.55f;
        s.bloom = 0.16f;
    } else {
        return;
    }
    NotifySettingMutated();
}

void AdjustOptionFloat(const char* key, float delta, float minV, float maxV) {
    if (!key) return;
    tmvs_mp::Options& o = tmvs_mp::options::current();
    if (_stricmp(key, "SoftShadows") == 0) {
        o.softShadows = std::clamp(std::roundf((o.softShadows + delta) * 100.0f) / 100.0f, minV, maxV);
    } else if (_stricmp(key, "BlackHoleMoon") == 0) {
        o.blackHoleMoon = std::clamp(std::roundf((o.blackHoleMoon + delta) * 100.0f) / 100.0f, minV, maxV);
    } else {
        return;
    }
    tmvs_mp::options::save();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ToggleOptionBool(const char* key) {
    if (!key) return;
    tmvs_mp::Options& o = tmvs_mp::options::current();
    if (_stricmp(key, "HdrStage") == 0) {
        o.hdrStage = !o.hdrStage;
    } else if (_stricmp(key, "EngineLightDraws") == 0) {
        o.engineLightDraws = !o.engineLightDraws;
    } else {
        return;
    }
    tmvs_mp::options::save();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ApplyAutotestLook(int skyMode, float skyRotationDeg, float fogDensity,
                       float bhMoon, float carHeadlights, bool keepStaleAuroraSkyColor,
                       int toneCurve, float contrast, float saturation,
                       float vibrance, float bloom, float temperature, float shadowTint) {
    tmshaders::Config& cfg = tmshaders::Config::get();
    tmshaders::Settings& s = cfg.settings;
    tmvs_mp::Options& o = tmvs_mp::options::current();

    cfg.autoMood = false;
    cfg.useMapLooks = false;

    s.enabled = true;
    s.autoQuality = false;
    s.weatherSound = 0.0f;
    s.skyMode = skyMode;
    s.skyRotation = skyRotationDeg;
    s.fogDensity = fogDensity;
    s.carHeadlights = carHeadlights;
    s.engineMoon = 1;
    s.rain = 0.0f;
    s.snow = 0.0f;
    s.puddles = 0.0f;
    s.debugView = 0;
    s.gameNight = true;
    s.nightDepth = 0.35f;
    s.floodlights = 1.0f;
    s.globalIllumination = 0.5f;
    s.neonLight = 0.6f;
    s.toneCurve = std::clamp(toneCurve, 0, 3);
    s.contrast = std::clamp(contrast, 0.7f, 1.5f);
    s.saturation = std::clamp(saturation, 0.0f, 2.0f);
    s.vibrance = std::clamp(vibrance, -0.5f, 1.0f);
    s.bloom = std::clamp(bloom, 0.0f, 1.0f);
    s.temperature = std::clamp(temperature, -1.0f, 1.0f);
    s.shadowTint = std::clamp(shadowTint, 0.0f, 1.0f);

    if (keepStaleAuroraSkyColor) {
        s.skyColor[0] = 0.30f;
        s.skyColor[1] = 0.85f;
        s.skyColor[2] = 0.75f;
    } else {
        switch (skyMode) {
            case 0: s.skyColor[0] = 0.55f; s.skyColor[1] = 0.72f; s.skyColor[2] = 1.00f; s.tint = 0.0f; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f; break;
            case 1:
                s.skyColor[0] = 0.50f; s.skyColor[1] = 0.68f; s.skyColor[2] = 1.00f; s.tint = 0.0f;
                s.volumetricClouds = 0.85f; s.cloudCoverage = 0.48f;
                if (skyRotationDeg >= 200.0f && skyRotationDeg <= 260.0f) {
                    s.sunElevationOverride = 10.0f;
                    s.skyColor[0] = 0.78f; s.skyColor[1] = 0.52f; s.skyColor[2] = 0.42f;
                } else {
                    s.sunElevationOverride = 36.0f;
                }
                break;
            case 2: s.skyColor[0] = 0.22f; s.skyColor[1] = 0.34f; s.skyColor[2] = 0.62f; s.tint = 0.0f; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f; break;
            case 3:
                s.skyColor[0] = 0.28f; s.skyColor[1] = 0.32f; s.skyColor[2] = 0.48f;
                s.tint = 0.0f;
                s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f;
                if (s.skyEffectSize < 0.1f) s.skyEffectSize = 1.5f;
                break;
            case 4: s.skyColor[0] = 0.25f; s.skyColor[1] = 0.78f; s.skyColor[2] = 0.68f; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f; break;
            case 5: s.skyColor[0] = 0.36f; s.skyColor[1] = 0.46f; s.skyColor[2] = 0.72f; s.tint = 0.0f; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f; break;
            default: break;
        }
    }

    o.hdrStage = true;
    o.engineLightDraws = true;
    o.blackHoleMoon = bhMoon;

    GetTmvsEnabledAtomic().store(true, std::memory_order_relaxed);
    if (g_rendererReady) {
        g_renderer.effects().setSound(false);
    }
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void SetAutotestRtxOverride(const VRRtxSettings& s) {
    {
        std::lock_guard<std::mutex> al(g_autotestRtxMutex);
        g_autotestRtxOverride = s;
    }
    g_autotestRtxOverrideActive.store(true, std::memory_order_release);
    VRRtx::SetSettings(s);
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void ClearAutotestRtxOverride() {
    g_autotestRtxOverrideActive.store(false, std::memory_order_release);
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void GetAutotestSceneInfo(bool& outEffectsRan, bool& outCameraFound, bool& outDepthFound,
                          bool& outCarValid, float& outGpuMs0, float& outGpuMs1) {
    outEffectsRan = g_uiEffectsRan.load(std::memory_order_relaxed);
    outCameraFound = g_uiCameraFound.load(std::memory_order_relaxed);
    outDepthFound = g_uiDepthFound.load(std::memory_order_relaxed);
    outCarValid = g_uiCarValid.load(std::memory_order_relaxed);
    outGpuMs0 = g_uiGpuMs0.load(std::memory_order_relaxed);
    outGpuMs1 = g_uiGpuMs1.load(std::memory_order_relaxed);
}

// ============================================================================
// Step 4: PNG Photo helper, Per-Mode Lighting Persistence & Harmonious Random
// ============================================================================
namespace {
std::mutex  g_lookEnvMutex;
std::string g_lastLookEnvKey;
uint32_t    g_lastLookMapSeq = 0;
bool        g_lookEnvInited = false;
int         g_lastRandomIdx = -1;
char        g_lastLookLabel[64] = {};

struct HarmoniousLook {
    const char* label;
    tmshaders::Preset preset;
    int   skyMode;
    float sunElev;
    float skyRot;
    float clouds;
    float rain;
    float wetness;
    float fog;
    int   rtxStyle;
};

static const HarmoniousLook kHarmoniousLooks[] = {
    { "Day Photoreal",     tmshaders::Preset::Vibrant,    1, 38.0f,  25.0f, 0.70f, 0.0f, 0.0f, 0.25f, VR_RTX_STYLE_PHOTOREAL },
    { "Clear Noon",        tmshaders::Preset::Realistic,  1, 52.0f, 110.0f, 0.40f, 0.0f, 0.0f, 0.18f, VR_RTX_STYLE_PHOTOREAL },
    { "Golden Sunset",     tmshaders::Preset::GoldenHour, 1, 10.0f, 230.0f, 0.85f, 0.0f, 0.0f, 0.32f, VR_RTX_STYLE_PHOTOREAL },
    { "Amber Dusk",        tmshaders::Preset::Dreamy,     1,  8.0f, 195.0f, 0.65f, 0.0f, 0.0f, 0.38f, VR_RTX_STYLE_CINEMATIC },
    { "Starry Night",      tmshaders::Preset::Night,      2, -1.0f,  40.0f, 0.00f, 0.0f, 0.0f, 0.24f, VR_RTX_STYLE_CINEMATIC },
    { "Neon Night",        tmshaders::Preset::Neon,       2, -1.0f, 150.0f, 0.00f, 0.0f, 0.25f,0.28f, VR_RTX_STYLE_CINEMATIC },
    { "Black Hole Gold",   tmshaders::Preset::Horizon,    3, -1.0f, 150.0f, 0.00f, 0.0f, 0.15f,0.26f, VR_RTX_STYLE_CINEMATIC },
    { "Aurora Borealis",   tmshaders::Preset::Aurora,     4, -1.0f,  80.0f, 0.00f, 0.0f, 0.10f,0.28f, VR_RTX_STYLE_PHOTOREAL },
    { "Ring World",        tmshaders::Preset::Realistic,  5, -1.0f, 210.0f, 0.00f, 0.0f, 0.00f,0.22f, VR_RTX_STYLE_PHOTOREAL },
    { "Crisp Rain",        tmshaders::Preset::RainyDay,   1, 28.0f,  60.0f, 0.90f, 0.55f,0.55f,0.34f, VR_RTX_STYLE_CINEMATIC },
};

void SanitizeVrSafeLook(tmshaders::Settings& s) {
    s.lensDrops = false;
    s.puddles = 0.0f;
    s.reflections = 0.0f;
    s.motionBlur = 0.0f;
    s.depthOfField = 0.0f;
    s.lensFlare = 0.0f;
    s.chromaticAberration = 0.0f;
    s.vignette = 0.0f;
    s.filmGrain = 0.0f;
}
} // namespace

bool WriteRgbPng(const wchar_t* fullPath, const unsigned char* rgb, int width, int height) {
    if (!fullPath || !fullPath[0] || !rgb || width <= 0 || height <= 0) return false;
    return tmshaders::image::writePng(std::wstring(fullPath), rgb, width, height);
}

bool GetLastAppliedLookName(char* outBuf, size_t cap) {
    if (!outBuf || cap == 0) return false;
    std::lock_guard<std::mutex> lk(g_lookEnvMutex);
    snprintf(outBuf, cap, "%s", g_lastLookLabel);
    return g_lastLookLabel[0] != '\0';
}

void ApplyRandomHarmoniousLook(const char* envKey) {
    constexpr int kCount = static_cast<int>(sizeof(kHarmoniousLooks) / sizeof(kHarmoniousLooks[0]));
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    unsigned int seed = static_cast<unsigned int>(qpc.QuadPart ^ (GetTickCount64() << 5));
    int pick = static_cast<int>(seed % kCount);
    if (pick == g_lastRandomIdx && kCount > 1) {
        pick = (pick + 1 + static_cast<int>((seed >> 7) % (kCount - 1))) % kCount;
    }
    g_lastRandomIdx = pick;
    const HarmoniousLook& lk = kHarmoniousLooks[pick];

    tmshaders::Config& tcfg = tmshaders::Config::get();
    const bool keepEnabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
    const float keepWater = tcfg.settings.waterClarity;
    const int keepAa = tcfg.settings.antiAliasing;
    const float keepSound = tcfg.settings.weatherSound;
    const bool keepAutoQ = tcfg.settings.autoQuality;
    const float keepTargetFps = tcfg.settings.targetFps;

    tcfg.selectPreset(tmshaders::presetName(lk.preset));
    tmshaders::Settings& s = tcfg.settings;
    s.enabled = keepEnabled;
    s.waterClarity = keepWater;
    s.antiAliasing = keepAa;
    s.weatherSound = keepSound;
    s.autoQuality = keepAutoQ;
    s.targetFps = keepTargetFps;
    s.skyMode = lk.skyMode;
    s.sunElevationOverride = lk.sunElev;
    s.skyRotation = lk.skyRot;
    s.volumetricClouds = lk.clouds;
    s.cloudCoverage = (lk.clouds > 0.1f) ? 0.48f : 0.0f;
    s.rain = lk.rain;
    s.wetness = lk.wetness;
    s.fogDensity = lk.fog;
    s.tint = 0.0f;
    if (lk.skyMode == 1 && lk.sunElev < 15.0f) {
        s.skyColor[0] = 0.78f; s.skyColor[1] = 0.52f; s.skyColor[2] = 0.42f;
    } else if (lk.skyMode == 1) {
        s.skyColor[0] = 0.50f; s.skyColor[1] = 0.68f; s.skyColor[2] = 1.00f;
    } else if (lk.skyMode == 3) {
        s.skyColor[0] = 0.28f; s.skyColor[1] = 0.32f; s.skyColor[2] = 0.48f;
        if (s.skyEffectSize < 0.5f) s.skyEffectSize = 1.25f;
    } else if (lk.skyMode == 4) {
        s.skyColor[0] = 0.25f; s.skyColor[1] = 0.78f; s.skyColor[2] = 0.68f;
    } else if (lk.skyMode == 5) {
        s.skyColor[0] = 0.36f; s.skyColor[1] = 0.46f; s.skyColor[2] = 0.72f;
    } else {
        s.skyColor[0] = 0.22f; s.skyColor[1] = 0.34f; s.skyColor[2] = 0.62f;
    }
    SanitizeVrSafeLook(s);
    tcfg.markDirty();

    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& vc = GetVRConfig();
        if (vc.rtxMode != VR_RTX_OFF) {
            ApplyRtxStylePresetToConfigUnlocked(vc, lk.rtxStyle);
        }
    }
    {
        std::lock_guard<std::mutex> lkM(g_lookEnvMutex);
        snprintf(g_lastLookLabel, sizeof(g_lastLookLabel), "%s", lk.label);
    }
    g_lookDirty.store(true, std::memory_order_relaxed);
    LOG("TMVS: Random look applied for [%s] -> '%s' (sky=%d, elev=%.0f, rtxStyle=%d)",
        envKey && envKey[0] ? envKey : "global", lk.label, lk.skyMode, lk.sunElev, lk.rtxStyle);
}

void SaveCurrentLookForEnv(const char* envKey) {
    if (!envKey || envKey[0] == '\0') return;
    std::string key = SanitizeProfileKey(envKey);
    if (key.empty()) return;
    const std::string code = tmshaders::shareCodeFor(tmshaders::Config::get().settings);
    if (code.empty()) return;
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    VRConfig& vc = GetVRConfig();
    ModeLookProfile lp{};
    lp.hasSaved = true;
    lp.tmvsCode = code;
    lp.rtxStylePreset = std::clamp(vc.rtxStylePreset, 0, VR_RTX_STYLE_COUNT - 1);
    vc.modeLooks[key] = lp;
    SaveVRConfigUnlocked(vc);
    LOG("TMVS: Saved custom look for mode [%s] (rtxStyle=%d, codeLen=%zu)",
        key.c_str(), lp.rtxStylePreset, lp.tmvsCode.size());
}

void ClearSavedLookForEnv(const char* envKey) {
    if (!envKey || envKey[0] == '\0') return;
    std::string key = SanitizeProfileKey(envKey);
    if (key.empty()) return;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& vc = GetVRConfig();
        vc.modeLooks.erase(key);
        SaveVRConfigUnlocked(vc);
    }
    ApplyRandomHarmoniousLook(key.c_str());
}

void ApplyQuickPhotoSky(int presetKind) {
    if (presetKind == 6) {
        ApplyRandomHarmoniousLook("photo");
        return;
    }
    tmshaders::Config& tcfg = tmshaders::Config::get();
    tmshaders::Settings& s = tcfg.settings;
    s.tint = 0.0f;
    switch (presetKind) {
        case 0: // Day
            s.skyMode = 1; s.sunElevationOverride = 38.0f; s.volumetricClouds = 0.75f; s.cloudCoverage = 0.48f;
            s.skyColor[0] = 0.50f; s.skyColor[1] = 0.68f; s.skyColor[2] = 1.00f;
            break;
        case 1: // Sunset
            s.skyMode = 1; s.sunElevationOverride = 10.0f; s.skyRotation = 230.0f; s.volumetricClouds = 0.85f; s.cloudCoverage = 0.50f;
            s.skyColor[0] = 0.78f; s.skyColor[1] = 0.52f; s.skyColor[2] = 0.42f;
            break;
        case 2: // Stars
            s.skyMode = 2; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f;
            s.skyColor[0] = 0.22f; s.skyColor[1] = 0.34f; s.skyColor[2] = 0.62f;
            break;
        case 3: // Black Hole
            s.skyMode = 3; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f;
            if (s.skyEffectSize < 0.5f) s.skyEffectSize = 1.35f;
            s.skyColor[0] = 0.28f; s.skyColor[1] = 0.32f; s.skyColor[2] = 0.48f;
            break;
        case 4: // Aurora
            s.skyMode = 4; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f;
            s.skyColor[0] = 0.25f; s.skyColor[1] = 0.78f; s.skyColor[2] = 0.68f;
            break;
        case 5: // Ring World
            s.skyMode = 5; s.sunElevationOverride = -1.0f; s.volumetricClouds = 0.0f;
            s.skyColor[0] = 0.36f; s.skyColor[1] = 0.46f; s.skyColor[2] = 0.72f;
            break;
        default: break;
    }
    tcfg.markDirty();
    g_lookDirty.store(true, std::memory_order_relaxed);
}

void OnEnvOrMapTick() {
    if (VRAutotest::IsActive()) return;
    if (!GetTmvsEnabledAtomic().load(std::memory_order_relaxed)) return;

    static ULONGLONG s_lastEnvTickMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - s_lastEnvTickMs < 250ull) return;
    s_lastEnvTickMs = nowMs;

    char envKey[64] = {};
    uint32_t mapSeq = 0;
    if (!GameHooks::GetActiveEnvKey(envKey, sizeof(envKey), &mapSeq) || envKey[0] == '\0') {
        return;
    }
    const std::string curEnv(envKey);
    bool envChanged = false;
    bool mapChanged = false;
    {
        std::lock_guard<std::mutex> lk(g_lookEnvMutex);
        if (!g_lookEnvInited || curEnv != g_lastLookEnvKey) {
            envChanged = true;
            g_lastLookEnvKey = curEnv;
            g_lastLookMapSeq = mapSeq;
            g_lookEnvInited = true;
        } else if (mapSeq != g_lastLookMapSeq) {
            mapChanged = true;
            g_lastLookMapSeq = mapSeq;
        }
    }
    if (!envChanged && !mapChanged) return;

    bool randomMode = false;
    ModeLookProfile saved{};
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        const VRConfig& vc = GetVRConfig();
        randomMode = vc.randomLookMode;
        auto it = vc.modeLooks.find(curEnv);
        if (it != vc.modeLooks.end() && it->second.hasSaved && !it->second.tmvsCode.empty()) {
            saved = it->second;
        }
    }

    if (randomMode) {
        ApplyRandomHarmoniousLook(curEnv.c_str());
    } else if (envChanged) {
        if (saved.hasSaved) {
            tmshaders::Settings look = tmshaders::Config::get().settings;
            tmshaders::ShareStats stats{};
            std::string err;
            if (tmshaders::decodeShareCode(saved.tmvsCode, look, stats, err)) {
                look.enabled = GetTmvsEnabledAtomic().load(std::memory_order_relaxed);
                tmshaders::Config::get().settings = look;
                tmshaders::Config::get().markDirty();
                {
                    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                    VRConfig& vc = GetVRConfig();
                    if (saved.rtxStylePreset != VR_RTX_STYLE_CUSTOM) {
                        ApplyRtxStylePresetToConfigUnlocked(vc, saved.rtxStylePreset);
                    }
                }
                {
                    std::lock_guard<std::mutex> lkM(g_lookEnvMutex);
                    snprintf(g_lastLookLabel, sizeof(g_lastLookLabel), "Saved (%s)", curEnv.c_str());
                }
                g_lookDirty.store(true, std::memory_order_relaxed);
                LOG("TMVS: Restored saved look for mode [%s] (applied=%d, rtxStyle=%d)",
                    curEnv.c_str(), stats.applied, saved.rtxStylePreset);
            } else {
                ApplyRandomHarmoniousLook(curEnv.c_str());
            }
        } else {
            ApplyRandomHarmoniousLook(curEnv.c_str());
        }
    }
}

} // namespace TMVSBridge
