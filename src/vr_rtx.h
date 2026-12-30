#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>

struct VRRtxSettings {
    int   mode = 0;            // 0=Off, 1=Voxel GI/Reflections (D3D11), 2=Hardware DXR (RTX RT Cores)
    int   quality = 1;         // 0=Perf, 1=Balanced, 2=High
    int   reflectQuality = 1;  // 0=Low (RTX res), 1=Medium (1280p), 2=High (up to 1920p native)
    float giStrength = 1.00f;
    float reflectStrength = 1.00f;
    float shadowStrength = 0.85f;
    float maxRange = 64.0f;
    int   debugView = 0;       // 0=Final, 1=Split A|B, 2=RT Reflections, 3=RT GI, 4=RT Shadows/AO
    int   stylePreset = 1;     // 0=Classic, 1=Photoreal, 2=Cinematic Neon, 3=Custom
    float clearcoat = 0.85f;
    float roadSheen = 0.55f;
    float wetAsphalt = 0.00f;
    float localSpec = 0.70f;
    float foliageGlow = 0.55f;
    float atmoGlow = 0.25f;
    bool  waterReflections = true;
};

inline void ApplyRtxStylePreset(VRRtxSettings& s, int preset) {
    if (preset < 0) preset = 0;
    if (preset > 3) preset = 3;
    s.stylePreset = preset;
    if (preset == 0) {
        s.clearcoat = 0.0f;
        s.roadSheen = 0.0f;
        s.wetAsphalt = 0.0f;
        s.localSpec = 0.0f;
        s.foliageGlow = 0.0f;
        s.atmoGlow = 0.0f;
    } else if (preset == 1) {
        s.clearcoat = 0.90f;
        s.roadSheen = 0.65f;
        s.wetAsphalt = 0.00f;
        s.localSpec = 0.75f;
        s.foliageGlow = 0.55f;
        s.atmoGlow = 0.30f;
    } else if (preset == 2) {
        s.clearcoat = 1.15f;
        s.roadSheen = 0.95f;
        s.wetAsphalt = 0.65f;
        s.localSpec = 1.45f;
        s.foliageGlow = 0.80f;
        s.atmoGlow = 0.65f;
    }
}

struct VRRtxStatus {
    int  requestedMode = 0;
    int  activeMode = 0;
    bool dxrProbed = false;
    bool dxrSupported = false;
    bool dxrInitialized = false;
    bool voxelInitialized = false;
    int  activeBlasCount = 0;
    int  activeTriCountK = 0;
    char gpuName[64] = {};
    char statusText[128] = {};
};

struct VRRtxFrameInput {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11ShaderResourceView* hdrIn = nullptr;
    ID3D11RenderTargetView* hdrOutRtv = nullptr;
    ID3D11ShaderResourceView* ndHalf = nullptr;
    ID3D11ShaderResourceView* colHalf = nullptr;
    ID3D11ShaderResourceView* albedo = nullptr;
    ID3D11ShaderResourceView* specular = nullptr;
    ID3D11ShaderResourceView* motion = nullptr;
    ID3D11ShaderResourceView* engineLights = nullptr;
    ID3D11ShaderResourceView* skyEnv360 = nullptr;
    ID3D11ShaderResourceView* lightMask = nullptr;
    ID3D11ShaderResourceView* depth = nullptr;
    ID3D11ShaderResourceView* normal = nullptr;
    ID3D11ShaderResourceView* waterFog = nullptr;
    float waterClarity = 0.0f;
    UINT fullW = 0;
    UINT fullH = 0;
    UINT halfW = 0;
    UINT halfH = 0;
    int eye = 0;
    unsigned frameIndex = 0;
    bool temporalValid = false;
    const float* frameConstants = nullptr; // 50 x float4 from Effects::frameConstants()
    double frameTime = 0.0;
    bool carValid = false;
    float carPos[3] = {};
    float carUp[3] = { 0.0f, 1.0f, 0.0f };
    float carFwd[3] = { 0.0f, 0.0f, 1.0f };
    float carRight[3] = { 1.0f, 0.0f, 0.0f };
    float carRearZ = -2.0f;
    float carHalfTrack = 0.85f;
    float carWheelH = 0.45f;
    bool carBraking = false;
    bool carTurbo = false;
    bool headlightsValid = false;
    float headlightLeft[3] = {};
    float headlightRight[3] = {};
    float headlightDir[3] = {};
    float headlightRange = 60.0f;
    float headlightStrength = 0.0f;
    float headlightCosOuter = 0.89f;
    ID3D11ShaderResourceView** outHeadlightVisSrv = nullptr;
};

namespace VRRtx {

// Thread-safe; never locks GetVRConfigMutex()
void SetSettings(const VRRtxSettings& s);
bool IsActive();
void GetStatus(VRRtxStatus& out);
void ProbeCapabilities(ID3D11Device* dev);
void TriggerSelfTestLog();

// Called from Effects::scene right after kLighting on linear HDR
bool Run(const VRRtxFrameInput& in);

// Lifecycle
void ReleaseInactiveResources();
void ReleaseTargets();
void Shutdown(bool processTerminating = false);

} // namespace VRRtx
