#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstddef>

struct TMVSUiSnapshot {
    // Live status
    bool initialized = false;
    bool enabled = true;
    bool effectsRan = false;
    bool hdrStageRan = false;
    bool cameraFound = false;
    bool depthFound = false;
    float gpuMsEye0 = 0.0f;
    float gpuMsEye1 = 0.0f;
    char topPassesSummary[128] = {};
    char autoQualSummary[128] = {};
    char activePresetName[64] = {};
    char detectedMoodName[16] = {};
    bool mapLookActive = false;

    // Preset & global options
    int presetIndex = 0; // 0..14 built-in, -1 = Custom/User
    int intensity = 1;   // 0=Low, 1=Medium, 2=High, 3=Extreme
    bool autoMood = true;
    bool useMapLooks = true;
    int vrQuality = 1;   // 0=Full, 1=Balanced VR, 2=Fast VR
    bool autoQuality = true;
    float targetFps = 60.0f;
    bool hdrStage = true;
    float softShadows = 1.0f;
    bool engineLightDraws = true;
    int engineMoon = 1;  // 0=Game, 1=BlackHole, 2=Off
    float blackHoleMoon = 1.0f;
    int antiAliasing = 1; // 0=Off, 1=SMAA
    int smaaQuality = 2;  // 0=Off, 1=Medium, 2=High, 3=Ultra
    bool autoSuppressSharpenWithCas = true;
    bool sharpenSuppressedByCas = false;
    float sharpen = 0.8f;

    // Automatic TMVS <-> RTX/Voxel conflict resolution status
    bool rtxMutedAoShadows = false;
    bool rtxMutedGiNeon = false;
    bool rtxMutedSsr = false;

    // VR-Safe Lighting
    float aoStrength = 1.0f;
    float shadowStrength = 0.95f;
    float globalIllumination = 0.5f;
    float neonLight = 0.6f;
    float floodlights = 1.0f;
    float bloom = 0.09f;
    float volumetricLight = 0.6f;
    float godRays = 1.5f;
    float carHeadlights = 0.0f;
    float neonTrail = 0.0f;

    // VR-Safe Sky
    int skyMode = 0; // 0=Game, 1=Clear, 2=Stars, 3=BlackHole, 4=Aurora, 5=RingWorld
    bool gameNight = true;
    float nightDepth = 0.25f;
    float skyBrightness = 1.0f;
    float skyRotation = 0.0f;
    float fogDensity = 0.35f;

    // VR-Safe Weather & Water
    float rain = 0.0f;
    float snow = 0.0f;
    float snowCover = 0.0f;
    float wetness = 0.0f;
    float lightning = 0.0f;
    float spray = 0.0f;
    float weatherSound = 0.45f;
    float waterClarity = 0.5f;
    int waterLook = 3; // 0=Game, 1=Clear, 2=Reflective, 3=Calm

    // VR-Safe Color
    float exposure = 0.0f;
    float contrast = 1.06f;
    float saturation = 1.08f;
    float vibrance = 0.25f;
    float temperature = 0.08f;
    int toneCurve = 1; // 0=Engine, 1=TMVS, 2=ACES

    // [EXP] Risky VR effects (raw underlying TMVS values)
    bool lensDrops = false;
    float puddles = 0.0f;
    float reflections = 0.0f;
    float volumetricClouds = 0.0f;
    float cloudCoverage = 0.45f;
    float motionBlur = 0.0f;
    float depthOfField = 0.0f;
    float lensFlare = 0.25f;
    float chromaticAberration = 0.05f;
    float vignette = 0.25f;
    float filmGrain = 0.012f;
    int viewDistance = 0;
    int blockDetail = 0;
    int debugView = 0;
};

struct VRRtxSettings;

namespace TMVSBridge {

// Lifecycle
void Initialize();
void Shutdown(bool processTerminating = false);
bool IsEnabled();
bool IsInside();

// D3D11/DXGI unified hook callbacks
void OnDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* immediateCtx);
void OnSwapChainCreated(IDXGISwapChain* sc);
void OnResizeBuffers(UINT width, UINT height);
void OnCreatePixelShader(ID3D11PixelShader* ps, const void* bytecode, SIZE_T size);
void OnCreateInputLayout(ID3D11InputLayout* il, const D3D11_INPUT_ELEMENT_DESC* descs, UINT count);
void OnCreateVertexShader(ID3D11VertexShader* vs, const void* bytecode, SIZE_T size);
void OnPSSetShader(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps);
void OnVSSetShader(ID3D11DeviceContext* ctx, ID3D11VertexShader* vs);
void OnIASetInputLayout(ID3D11DeviceContext* ctx, ID3D11InputLayout* il);
void OnOMSetBlendState(ID3D11DeviceContext* ctx, ID3D11BlendState* bs);
void OnClearState(ID3D11DeviceContext* ctx);
void OnOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT count,
                          ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv);
void OnMap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, D3D11_MAP type,
           D3D11_MAPPED_SUBRESOURCE* mapped);
void OnUnmap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub);
void OnUpdateSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub,
                         const D3D11_BOX* box, const void* data);
void FlushPendingWater(ID3D11DeviceContext* ctx, ID3D11Resource* srcRes = nullptr);
void OnDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT instanceCount,
                   UINT startIndex, INT baseVertex, UINT startInstance);
bool PreDraw(ID3D11DeviceContext* ctx);
void PostDraw(ID3D11DeviceContext* ctx, bool skipped, void (*redrawFn)(void*), void* userData);

// VR Dual-Eye / AER / Present lifecycle
void BeginVrFrame();
void BeginEyePass(int eyeIdx, bool isDualEye);
bool FinishEyePass(int eyeIdx, ID3D11DeviceContext* ctx, ID3D11Texture2D* backBuffer,
                   ID3D11RenderTargetView* outOverrideRtv = nullptr);
void OnPresent(IDXGISwapChain* sc, ID3D11Texture2D* backBuffer);

// VR Settings UI API
void GetUiSnapshot(TMVSUiSnapshot& out);
void SetEnabled(bool on);
void SetVrQuality(int q);
void SetSmaaQuality(int q);
void SetAutoSuppressSharpen(bool on);
void UpdateRtxSettings(const VRRtxSettings& s);
void ApplyVisualStyleTmvsPairing(int stylePreset);
void MarkLookDirty();
void StepPreset(int delta);
void SetPresetByIndex(int idx);
void StepIntensity(int delta);
void ToggleAutoMood();
void ToggleUseMapLooks();
void ResetCurrentPreset();
void ResetExpDefaultsToSafe();
bool CopyShareCode(wchar_t* outStatus, size_t cap, bool ru);
bool PasteShareCode(wchar_t* outStatus, size_t cap, bool ru);
bool WriteRgbPng(const wchar_t* fullPath, const unsigned char* rgb, int width, int height);
void ApplyRandomHarmoniousLook(const char* envKey);
void SaveCurrentLookForEnv(const char* envKey);
void ClearSavedLookForEnv(const char* envKey);
void ApplyQuickPhotoSky(int presetKind);
void OnEnvOrMapTick();
bool GetLastAppliedLookName(char* outBuf, size_t cap);

// Typed setting adjusters (persist + live refresh)
void AdjustFloatSetting(const char* key, float delta, float minV, float maxV);
void StepIntSetting(const char* key, int delta, int minV, int maxV, bool wrap);
void ToggleBoolSetting(const char* key);
void AdjustOptionFloat(const char* key, float delta, float minV, float maxV);
void ToggleOptionBool(const char* key);

// Autotest-only in-memory look control (never writes user INI files)
void ApplyAutotestLook(int skyMode, float skyRotationDeg, float fogDensity,
                       float bhMoon, float carHeadlights, bool keepStaleAuroraSkyColor,
                       int toneCurve = 1, float contrast = 1.06f, float saturation = 1.08f,
                       float vibrance = 0.25f, float bloom = 0.09f,
                       float temperature = 0.08f, float shadowTint = 0.25f);
void SetAutotestRtxOverride(const VRRtxSettings& s);
void ClearAutotestRtxOverride();
void GetAutotestSceneInfo(bool& outEffectsRan, bool& outCameraFound, bool& outDepthFound,
                          bool& outCarValid, float& outGpuMs0, float& outGpuMs1);

} // namespace TMVSBridge
