#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "xinput_hook.h"
#include "vr_controller_renderer.h"
#include "game_hooks.h"
#include "vr_config.h"

struct OpenXRSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::vector<XrSwapchainImageD3D11KHR> images;
    std::vector<ID3D11RenderTargetView*> rtvs;
};

struct OpenXRDepthSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::vector<XrSwapchainImageD3D11KHR> images;
    std::vector<ID3D11DepthStencilView*> dsvs;
};

struct VRPerfMetrics;

struct EditorPanelLayout {
    bool visible = false;
    bool useSlateBacking = false;
    bool isDeskMode = false;
    bool isWristMode = false;
    bool isDragging = false;
    XrPosef pose{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.5f} };
    float width = 2.20f;
    float height = 1.24f;
    float uMin = 0.0f;
    float vMin = 0.0f;
    float uSize = 1.0f;
    float vSize = 1.0f;
};

class OpenXRManager {
public:
    struct UIOverlayCaptureState {
        ID3D11RenderTargetView* gameRTV = nullptr;
        ID3D11Texture2D* gameBB = nullptr;
        ID3D11BlendState* prevBlend = nullptr;
        FLOAT prevFactor[4] = {};
        UINT prevMask = 0xFFFFFFFFu;
    };

    static OpenXRManager& Get();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();
    void OnResizeBuffers();
    void SetGameSwapChain(IDXGISwapChain* swapChain, HWND hwnd);

    // Called from IDXGISwapChain::Present
    void OnPresent(ID3D11Texture2D* gameBackBuffer, bool& outDisableVsync);

    bool IsInitialized() const { return m_initialized.load(std::memory_order_relaxed); }
    bool IsStereoOverrideActive() const { return m_stereoOverrideActive.load(std::memory_order_relaxed); }
    bool IsDepthLayerSupported() const {
        return m_extCompositionLayerDepth && m_depthSwapchainFormat != DXGI_FORMAT_UNKNOWN && m_depthRuntimeOk;
    }

    // Called from Hooked_BeginCamRender on ManiaPlanet's render thread
    void NotifyWorldRendered();
    void UpdateMenuCameraFrustum(float tanLeft, float tanRight, float tanBottom, float tanTop);
    bool GetEyeRenderData(uint32_t& outEyeIdx, XrPosef& outPose, XrFovf& outFov,
                          XrVector3f& outHeadPos, XrVector3f& outRecenterPos, float& outRecenterYaw);
    void NotifyEyeRendered(uint32_t eyeIdx);
    uint32_t GetCurrentTargetEye() const;
    void BeginNonDualEyeTMVSFrame();
    void FinishTMVSEyePass(int eyeIdx);
    bool ShouldUseDualEyeThisFrame() const;
    void BeginDualEyeFrame();
    bool WasDualEyeLeftWorldRendered() const;
    bool IsDualEyeLeftCaptured() const;
    bool CaptureDualEyeLeftFromBackBuffer();
    bool FinishDualEyeLeftPass();
    bool ShouldRenderRearMirrorThisFrame();
    bool CaptureRearMirrorFromBackBuffer();

    // Called from Hooked_RenderOverlaysInner and Hooked_OMSetBlendState
    bool ShouldSeparateUI() const;
    bool BeginUIOverlayCapture(UIOverlayCaptureState& outState);
    void EndUIOverlayCapture(UIOverlayCaptureState& state);
    bool IsCapturingUIOnThisThread(ID3D11DeviceContext* ctx) const;
    ID3D11BlendState* GetUIBlendState(ID3D11BlendState* orig);

    // Native Virtual Desktop VR resolution control
    bool GetDesiredRenderSize(uint32_t& outW, uint32_t& outH) const;
    bool ShouldPreventFullscreen() const;
    bool IsNativeVrResolutionActive() const;
    void DisableNativeVrResolutionRuntime();
    void ResetNativeResRuntimeOk() { m_nativeResRuntimeOk.store(true, std::memory_order_relaxed); }
    void NotifyFullscreenBlocked();
    void RecenterAll();

    struct ShootManiaVRInput {
        bool active = false;
        bool allowHmdPose = false;
        bool hasRightAimPose = false;
        bool hasLeftHandPose = false;
        float hmdYawRad = 0.0f;
        float hmdPitchRad = 0.0f;
        float rightHandYawRad = 0.0f;
        float rightHandPitchRad = 0.0f;
        float leftHandYawRad = 0.0f;
        float moveStickX = 0.0f;
        float moveStickY = 0.0f;
        bool btnFire = false;
        bool btnAction = false;
        bool btnJump = false;
        bool btnSlot1 = false;
        bool btnSlot2 = false;
        bool btnSlot3 = false;
        bool btnSlot4 = false;

        // Full 6DoF poses in OpenXR m_localSpace + recenter frame for driving original CSceneCharVis skeleton
        bool hasLeftGripPose = false;
        bool hasRightGripPose = false;
        XrPosef hmdPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrPosef leftHandPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrPosef rightAimPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrPosef rightGripPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrVector3f recenterPosLocal{ 0.0f, 0.0f, 0.0f };
        float recenterYawRad = 0.0f;
    };

    struct ShootManiaBodyPoses {
        bool valid = false;
        bool hasHmd = false;
        bool hasLeftHand = false;
        bool hasRightHand = false;
        XrPosef hmdPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrPosef leftAimPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrPosef rightAimPoseLocal{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f} };
        XrVector3f recenterPosLocal{ 0.0f, 0.0f, 0.0f };
        float recenterYawRad = 0.0f;
    };

    // Called from XInputHook for VR controller driving & haptic rumble
    void GetControllerInput(VRControllerInput& outInput);
    void GetShootManiaVRInput(ShootManiaVRInput& outInput);
    bool GetShootManiaBodyPoses(ShootManiaBodyPoses& outPoses);
    float PeekShootManiaTurnDelta();
    float ConsumeShootManiaTurnDelta();
    bool ConsumeShootManiaRecenterFlag();
    void SetGameVibration(float left, float right);
    void NotifyNonVrDriveInput();
    void StartRepositionMode(int mode); // 1..HUD_PANEL_COUNT = Race HUD panel (mode-1), REPOS_MODE_WHEEL = Air Wheel, REPOS_MODE_CHAT, REPOS_MODE_PASSTHROUGH
    bool IsRepositionModeActive() const { return m_repositionMode.load(std::memory_order_relaxed) != 0; }
    int  GetRepositionMode() const { return m_repositionMode.load(std::memory_order_relaxed); }
    void GetPassthroughCapabilities(bool& outFb, bool& outAlphaBlend, bool& outRuntimeOk) const;
    void RequestCleanPhotoCapture();
    bool GetLastPhotoToast(wchar_t* outBuf, size_t cap) const;
    void SendReplayPauseToggle();
    int  GetEffectiveControllerProfile(int& outDetected,
                                       char* outSysName, size_t sysCap,
                                       char* outXrPath, size_t pathCap) const;

    // Called from GameHooks when Map Editor / Car Painter / Mesh Modeler is active
    bool IsEditorWorldPickActive() const;
    bool IsEditorUiHoverActive() const;
    bool GetEditorWorldPickRay(XrPosef& outAimPose) const;
    void ReportEditorWorldPickHit(bool hasHit, float distXR);
    bool ConsumeEditorCameraDelta(EditorCameraDelta& outDelta);
    bool ConsumePainterCommand(PainterCommand& outCmd);

private:
    OpenXRManager() = default;
    ~OpenXRManager() { Shutdown(); }

    bool LoadOpenXRRuntime();
    bool CreateInstance();
    bool CreateSession(ID3D11Device* device);
    bool InitBlitResources();
    void ReleaseBlitResources();
    void ReleaseCopyTexture();
    void ReleaseDualLeftTexture();
    void ReleaseUpscaleTexture();
    void ReleaseDepthResources();
    void ReleaseRearMirrorTexture();
    void ReleaseMirrorTexture();
    void ReleaseOverlayTextures();
    void ReleaseUIBlendCache();

    bool EnsureCopyTexture(const D3D11_TEXTURE2D_DESC& bbDesc);
    bool EnsureDualLeftTexture(const D3D11_TEXTURE2D_DESC& bbDesc);
    bool EnsureUpscaleTexture(uint32_t width, uint32_t height, DXGI_FORMAT format);
    bool EnsureDepthCopyTexture(uint32_t width, uint32_t height, uint32_t sampleCount, DXGI_FORMAT srcFmt);
    bool EnsureDualLeftDepthTexture(uint32_t width, uint32_t height);
    bool EnsureRearMirrorTexture();
    bool EnsureMirrorTexture(const D3D11_TEXTURE2D_DESC& bbDesc, DXGI_FORMAT rtvFmt);
    bool EnsureOverlayTextures(const D3D11_TEXTURE2D_DESC& bbDesc, DXGI_FORMAT rtvFmt);
    bool EnsureSwapchain(OpenXRSwapchain& sc, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void DestroySwapchain(OpenXRSwapchain& sc);
    bool EnsureDepthSwapchain(OpenXRDepthSwapchain& sc, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void DestroyDepthSwapchain(OpenXRDepthSwapchain& sc);
    void DestroyAllSwapchains();

    void ComputeEyeSwapchainSize(uint32_t bbW, uint32_t bbH, int upscalerMode, uint32_t& outW, uint32_t& outH) const;
    bool ResolveSceneDepthToRTV(ID3D11RenderTargetView* dstRtv, uint32_t dstW, uint32_t dstH, float& outNearZ, float& outFarZ);
    bool BlitDepthSRVToDepthSwapchain(OpenXRDepthSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                                      uint32_t srcW, uint32_t srcH, bool isMsaa, bool invertZ);
    bool CaptureLiveSceneDepthToSwapchain(OpenXRDepthSwapchain& sc, float& outNearZ, float& outFarZ);

    bool BlitSRVToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                            float uMin, float vMin, float uSize, float vSize,
                            float vigStrength = 0.0f, float vigInner = 0.55f, float vigOuter = 1.25f,
                            float casStrength = 0.0f, uint32_t srcW = 0, uint32_t srcH = 0,
                            float fadeBlack = 0.0f, int upscalerMode = VR_UPSCALE_OFF_CAS,
                            bool allowPassthroughMask = false, int eyeIdx = 0,
                            const XrView* eyeView = nullptr, const VRConfig* ptCfg = nullptr,
                            bool ptHighlightBorder = false);
    bool EnsurePassthroughState(bool wantActive);
    void DestroyPassthroughResources();
    bool CaptureCleanPhotoPng(ID3D11ShaderResourceView* srcSrv, uint32_t w, uint32_t h, DXGI_FORMAT fmt);
    XrPosef ComputeChatPose(const VRConfig& cfg) const;
    XrPosef ComputePassthroughPose(const VRConfig& cfg) const;
    bool BlitRearMirrorToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* srcSRV,
                                   bool repositioning, float fadeBlack = 0.0f);
    bool BlitToSwapchain(OpenXRSwapchain& sc, ID3D11Texture2D* gameBackBuffer,
                         float uMin, float vMin, float uSize, float vSize,
                         float vigStrength = 0.0f, float vigInner = 0.55f, float vigOuter = 1.25f,
                         float casStrength = 0.0f, float fadeBlack = 0.0f);
    void RenderDesktopMirror(ID3D11Texture2D* gameBackBuffer, VRDesktopMirrorMode mode, float zoom, bool crop16x9 = false);
    bool BlitUIQuadToSwapchain(OpenXRSwapchain& sc, ID3D11ShaderResourceView* uiSRV,
                               uint32_t texW, uint32_t texH,
                               float cursorU, float cursorV, bool cursorVisible,
                               bool isOpaqueMode, bool isLaser = false,
                               float uMin = 0.0f, float vMin = 0.0f, float uSize = 1.0f, float vSize = 1.0f,
                               bool slateBacking = false, bool deskGrabBar = false, bool isDragging = false,
                               float fadeBlack = 0.0f, float uiOpacity = 1.0f);
    void CompositeWorldAndUIToRTV(ID3D11RenderTargetView* targetRTV, uint32_t width, uint32_t height);
    void BlitSRVToRTV(ID3D11RenderTargetView* targetRTV, ID3D11ShaderResourceView* srcSRV, uint32_t width, uint32_t height);

    bool EnsureGpuPerfQueries();
    void ReleaseGpuPerfQueries();
    void BeginGpuFrameTiming();
    void EndAndPollGpuFrameTiming();
    void UpdatePerfTimingsOnSubmit();
    VRPerfMetrics BuildPerfMetrics(const VRConfig& cfg) const;
    bool BuildPerfMonitorQuadLayer(const VRPerfMetrics& perf, bool ru, XrCompositionLayerQuad& outLayer);

    void QueryCursorState(bool inRace, float& outU, float& outV, bool& outVisible);

    bool InitActions();
    void DestroyActions();
    void UpdateControllers(bool inRace, bool inShootMania, bool quadInteractive, const XrPosef& quadPose, float quadW, float quadH);
    void UpdateEditorControls(EditorKind kind, bool hasModalMenus, bool quadInteractive,
                              const XrPosef& quadPose, float quadW, float quadH,
                              bool gripL, bool gripR, float trigL, float trigR,
                              float stickLX, float stickLY, float stickRX, float stickRY,
                              bool btnA, bool btnB, bool btnX, bool btnY,
                              bool btnMenu, bool btnL3, bool btnR3,
                              bool deferBtnAToRelease, bool btnAConsumedByMenu,
                              bool deferBtnMenuToRelease, bool btnMenuConsumedByMenu);
    void UpdateLaserPointer(bool quadInteractive, const XrPosef& quadPose, float quadW, float quadH, float trigL, float trigR, float curveDeg = 0.0f);
    bool RenderControllerOverlayLayer(const XrView views[2], XrCompositionLayerProjection& outLayer,
                                      XrCompositionLayerProjectionView outProjViews[2],
                                      bool hideCtrlShells = false);
    void ComputeMenuQuadGeometry(float fallbackW, float fallbackH, XrPosef& outPose, float& outW, float& outH);
    void ComputeEditorQuadGeometry(float fallbackW, float fallbackH, XrPosef& outPose, float& outW, float& outH);
    EditorPanelLayout ComputeEditorPanelLayout(EditorKind kind, bool hasModalMenus, float fallbackW, float fallbackH);
    bool SampleEditorUIAlphaAt(float u, float v, uint8_t& outAlpha);
    void UpdateEditorCenterDialogProbe();
    void EnsureBorderlessWindowFit(HWND hwnd);
    void ReleaseLaserMouseIfHeld();
    void ReleaseAllEditorInputs();
    void TriggerHapticPulse(int hand, float amplitude, int durationMs, float freqHz = 0.0f);
    void TriggerDelayedHapticCue(int hand, ULONGLONG delayMs, float amplitude, int durationMs, float freqHz = 0.0f);
    void FlushHaptics(bool inRace, bool inShootMania);
    void RefreshDetectedControllerProfile();
    void UpdateMockHmdViews();

    bool BeginNextXRFrame();
    void EndXRFrameEmpty();
    void SubmitEndFrame(const XrFrameEndInfo& endInfo);
    void ResetOpenXRResources(bool unloadRuntime);
    void RecenterQuadUnlocked(const XrVector3f& headPos, const XrQuaternionf& headQuat);
    void AnchorSettingsQuadToHead();
    void UpdateSettingsMenuVRPointer(float trigL, float trigR, float scrollStickY = 0.0f);
    void PollHotkeys();
    void PollNonVrDriveInputs(bool inRace, bool settingsOpen);
    bool IsVrDrivingActive(ULONGLONG now) const;
    void UpdateAirSteeringWheel(float dt, bool gripL, bool gripR, float stickLX, float stickDeadzone,
                                const VRConfig& cfg, const VehicleTelemetry& tel, float& outSteerX);
    void UpdateRepositionControls(bool inRace, bool inShootMania, bool gripL, bool gripR, float trigL, float trigR,
                                  float stickRY, bool btnX, bool btnB, bool btnMenu);
    void UpdateTabletopReplayControls(bool gripL, bool gripR, float stickLX, float stickLY,
                                      float stickRX, float stickRY, bool btnX, bool btnB, float deadzone);
    XrPosef ComputeHudPanelPose(const VRConfig& cfg, int panelIdx) const;
    bool GetSmHudAnchorFrame(int anchorMode, XrPosef& outFrame, bool& outIsViewSpace) const;
    XrPosef ComputeSmHudPanelPose(const VRConfig& cfg, int panelIdx, bool forceLocalSpace, bool& outUseViewSpace) const;
    XrPosef ComputeAirWheelPose(const VRConfig& cfg) const;
    XrPosef ComputeMirrorPose(const VRConfig& cfg) const;

    HMODULE m_runtimeModule = nullptr;
    PFN_xrGetInstanceProcAddr m_pfnGetInstanceProcAddr = nullptr;

    // OpenXR function pointers
    PFN_xrCreateInstance m_xrCreateInstance = nullptr;
    PFN_xrDestroyInstance m_xrDestroyInstance = nullptr;
    PFN_xrGetSystem m_xrGetSystem = nullptr;
    PFN_xrGetSystemProperties m_xrGetSystemProperties = nullptr;
    PFN_xrCreateSession m_xrCreateSession = nullptr;
    PFN_xrDestroySession m_xrDestroySession = nullptr;
    PFN_xrBeginSession m_xrBeginSession = nullptr;
    PFN_xrEndSession m_xrEndSession = nullptr;
    PFN_xrWaitFrame m_xrWaitFrame = nullptr;
    PFN_xrBeginFrame m_xrBeginFrame = nullptr;
    PFN_xrEndFrame m_xrEndFrame = nullptr;
    PFN_xrLocateViews m_xrLocateViews = nullptr;
    PFN_xrCreateReferenceSpace m_xrCreateReferenceSpace = nullptr;
    PFN_xrDestroySpace m_xrDestroySpace = nullptr;
    PFN_xrEnumerateViewConfigurationViews m_xrEnumerateViewConfigurationViews = nullptr;
    PFN_xrEnumerateSwapchainFormats m_xrEnumerateSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain m_xrCreateSwapchain = nullptr;
    PFN_xrDestroySwapchain m_xrDestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages m_xrEnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage m_xrAcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage m_xrWaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage m_xrReleaseSwapchainImage = nullptr;
    PFN_xrPollEvent m_xrPollEvent = nullptr;
    PFN_xrGetD3D11GraphicsRequirementsKHR m_xrGetD3D11GraphicsRequirementsKHR = nullptr;

    // Optional OpenXR Actions / Haptics function pointers
    PFN_xrStringToPath m_xrStringToPath = nullptr;
    PFN_xrCreateActionSet m_xrCreateActionSet = nullptr;
    PFN_xrDestroyActionSet m_xrDestroyActionSet = nullptr;
    PFN_xrCreateAction m_xrCreateAction = nullptr;
    PFN_xrDestroyAction m_xrDestroyAction = nullptr;
    PFN_xrSuggestInteractionProfileBindings m_xrSuggestInteractionProfileBindings = nullptr;
    PFN_xrAttachSessionActionSets m_xrAttachSessionActionSets = nullptr;
    PFN_xrCreateActionSpace m_xrCreateActionSpace = nullptr;
    PFN_xrSyncActions m_xrSyncActions = nullptr;
    PFN_xrGetActionStateBoolean m_xrGetActionStateBoolean = nullptr;
    PFN_xrGetActionStateFloat m_xrGetActionStateFloat = nullptr;
    PFN_xrGetActionStateVector2f m_xrGetActionStateVector2f = nullptr;
    PFN_xrLocateSpace m_xrLocateSpace = nullptr;
    PFN_xrApplyHapticFeedback m_xrApplyHapticFeedback = nullptr;
    PFN_xrGetCurrentInteractionProfile m_xrGetCurrentInteractionProfile = nullptr;
    PFN_xrPathToString m_xrPathToString = nullptr;
    PFN_xrEnumerateEnvironmentBlendModes m_xrEnumerateEnvironmentBlendModes = nullptr;
    PFN_xrCreatePassthroughFB m_xrCreatePassthroughFB = nullptr;
    PFN_xrDestroyPassthroughFB m_xrDestroyPassthroughFB = nullptr;
    PFN_xrPassthroughStartFB m_xrPassthroughStartFB = nullptr;
    PFN_xrPassthroughPauseFB m_xrPassthroughPauseFB = nullptr;
    PFN_xrCreatePassthroughLayerFB m_xrCreatePassthroughLayerFB = nullptr;
    PFN_xrDestroyPassthroughLayerFB m_xrDestroyPassthroughLayerFB = nullptr;
    PFN_xrPassthroughLayerPauseFB m_xrPassthroughLayerPauseFB = nullptr;
    PFN_xrPassthroughLayerResumeFB m_xrPassthroughLayerResumeFB = nullptr;

    XrInstance m_instance = XR_NULL_HANDLE;
    XrSystemId m_systemId = XR_NULL_SYSTEM_ID;
    XrSession m_session = XR_NULL_HANDLE;
    XrSpace m_localSpace = XR_NULL_HANDLE;
    XrSpace m_viewSpace = XR_NULL_HANDLE;
    XrSessionState m_sessionState = XR_SESSION_STATE_UNKNOWN;
    bool m_extBdController = false;
    bool m_extHpReverb = false;
    bool m_extFbTouchPro = false;
    bool m_extMetaTouchPlus = false;
    bool m_extCompositionLayerDepth = false;
    bool m_depthRuntimeOk = true;
    bool m_loggedFirstDepthSubmit = false;
    bool m_extCompositionLayerCylinder = false;
    bool m_cylinderRuntimeOk = true;
    bool m_loggedFirstCylinder = false;
    bool m_extFbPassthrough = false;
    bool m_supportsFbPassthrough = false;
    bool m_supportsAlphaBlend = false;
    bool m_passthroughRuntimeOk = true;
    XrPassthroughFB m_fbPassthrough = XR_NULL_HANDLE;
    XrPassthroughLayerFB m_fbPassthroughLayer = XR_NULL_HANDLE;
    bool m_fbPassthroughActive = false;
    DXGI_FORMAT m_depthSwapchainFormat = DXGI_FORMAT_UNKNOWN;
    char m_systemName[256] = {};
    char m_xrProfileStr[128] = {};
    int  m_detectedCtrlProfile = VR_CTRL_PROF_OCULUS_TOUCH;
    int  m_lastEffCtrlProfile = VR_CTRL_PROF_OCULUS_TOUCH;

    // OpenXR Actions & Controller Spaces
    XrActionSet m_actionSet = XR_NULL_HANDLE;
    XrPath m_handPaths[2] = { XR_NULL_PATH, XR_NULL_PATH };
    XrAction m_actAimPose = XR_NULL_HANDLE;
    XrAction m_actGripPose = XR_NULL_HANDLE;
    XrAction m_actTrigger = XR_NULL_HANDLE;
    XrAction m_actGrip = XR_NULL_HANDLE;
    XrAction m_actThumbstick = XR_NULL_HANDLE;
    XrAction m_actThumbstickClick = XR_NULL_HANDLE;
    XrAction m_actBtnA = XR_NULL_HANDLE;
    XrAction m_actBtnB = XR_NULL_HANDLE;
    XrAction m_actBtnX = XR_NULL_HANDLE;
    XrAction m_actBtnY = XR_NULL_HANDLE;
    XrAction m_actBtnMenu = XR_NULL_HANDLE;
    XrAction m_actHaptic = XR_NULL_HANDLE;
    XrSpace m_aimSpace[2] = { XR_NULL_HANDLE, XR_NULL_HANDLE };
    XrSpace m_gripSpace[2] = { XR_NULL_HANDLE, XR_NULL_HANDLE };
    bool m_actionsInitialized = false;

    ID3D11Device* m_d3d11Device = nullptr;
    ID3D11DeviceContext* m_d3d11Context = nullptr;
    std::atomic<IDXGISwapChain*> m_gameSwapChain{ nullptr };
    std::atomic<HWND> m_gameHwnd{ nullptr };

    // D3D11 Blit & Composite Pipelines
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11PixelShader* m_psUiBlit = nullptr;
    ID3D11PixelShader* m_psComposite = nullptr;
    ID3D11PixelShader* m_psMirror = nullptr;
    ID3D11PixelShader* m_psRearMirror = nullptr;
    ID3D11PixelShader* m_psFsrEasu = nullptr;
    ID3D11PixelShader* m_psFsrRcas = nullptr;
    ID3D11PixelShader* m_psNis = nullptr;
    ID3D11PixelShader* m_psDepthToRtv = nullptr;
    ID3D11PixelShader* m_psDepthToRtvMsaa = nullptr;
    ID3D11PixelShader* m_psDepthToDsv = nullptr;
    ID3D11PixelShader* m_psDepthToDsvMsaa = nullptr;
    ID3D11SamplerState* m_sampler = nullptr;
    ID3D11RasterizerState* m_rsState = nullptr;
    ID3D11DepthStencilState* m_dsState = nullptr;
    ID3D11DepthStencilState* m_dsDepthWriteState = nullptr;
    ID3D11BlendState* m_blendState = nullptr;
    ID3D11Buffer* m_cbParams = nullptr;
    ID3D11Buffer* m_cbUiParams = nullptr;
    ID3D11Buffer* m_cbMirrorParams = nullptr;
    ID3D11Buffer* m_cbPassthroughParams = nullptr;

    ID3D11Texture2D* m_copyTex = nullptr;
    ID3D11ShaderResourceView* m_copySRV = nullptr;
    uint32_t m_copyW = 0;
    uint32_t m_copyH = 0;
    DXGI_FORMAT m_copySrcFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_copySrvFmt = DXGI_FORMAT_UNKNOWN;

    ID3D11Texture2D* m_mirrorTex = nullptr;
    ID3D11ShaderResourceView* m_mirrorSRV = nullptr;
    uint32_t m_mirrorW = 0;
    uint32_t m_mirrorH = 0;
    DXGI_FORMAT m_mirrorFmt = DXGI_FORMAT_UNKNOWN;
    bool m_mirrorHasFrame = false;
    bool m_mirrorSmoothValid = false;
    XrQuaternionf m_mirrorSmoothQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
    XrQuaternionf m_mirrorEyeQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
    XrFovf m_mirrorEyeFov{};
    ULONGLONG m_mirrorLastTickMs = 0;

    // Separated 3D World & Transparent UI capture textures
    ID3D11Texture2D* m_worldCleanTex = nullptr;
    ID3D11ShaderResourceView* m_worldCleanSRV = nullptr;
    ID3D11ShaderResourceView* m_worldMirrorSRV = nullptr;
    ID3D11Texture2D* m_uiCleanTex = nullptr;
    ID3D11ShaderResourceView* m_uiCleanSRV = nullptr;
    ID3D11ShaderResourceView* m_uiMirrorSRV = nullptr;
    uint32_t m_ovW = 0;
    uint32_t m_ovH = 0;
    DXGI_FORMAT m_ovBbFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_ovXrSrvFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_ovMirrorSrvFmt = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* m_uiPickStaging[2] = { nullptr, nullptr };
    bool m_uiPickValid[2] = { false, false };
    int m_uiPickWriteIdx = 0;
    uint8_t m_lastUiProbeAlpha = 0;
    ID3D11Texture2D* m_uiDialogStaging[2] = { nullptr, nullptr };
    bool m_uiDialogValid[2] = { false, false };
    int m_uiDialogWriteIdx = 0;
    bool m_editorCenterDialogActive = false;
    ULONGLONG m_editorCenterDialogLastSeenMs = 0;

    std::mutex m_blendCacheMutex;
    std::vector<std::pair<D3D11_BLEND_DESC, ID3D11BlendState*>> m_uiBlendCache;

    // Swapchains
    DXGI_FORMAT m_swapchainFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    OpenXRSwapchain m_eyeSwapchains[2];
    OpenXRDepthSwapchain m_depthSwapchains[2];
    OpenXRSwapchain m_ctrlEyeSwapchains[2];
    OpenXRSwapchain m_quadSwapchain;
    OpenXRSwapchain m_settingsSwapchain;
    OpenXRSwapchain m_overlaySwapchain;
    OpenXRSwapchain m_perfSwapchain;
    OpenXRSwapchain m_rearMirrorSwapchain;
    OpenXRSwapchain m_chatSwapchain;
    OpenXRSwapchain m_smHitSwapchain;
    OpenXRSwapchain m_hudSwapchains[HUD_PANEL_COUNT];
    VRControllerRenderer m_ctrlRenderer;

    XrViewConfigurationView m_viewConfigs[2] = {};
    XrView m_views[2] = {};
    XrFrameState m_frameState{ XR_TYPE_FRAME_STATE };

    // Thread-safe pose & AER handoff between Present and GameHooks
    mutable std::mutex m_poseMutex;
    XrView m_latchedViews[2] = {};
    XrVector3f m_headPos{ 0.0f, 0.0f, 0.0f };
    XrQuaternionf m_headQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
    bool m_hasValidPose = false;
    bool m_hasRecentered = false;
    XrVector3f m_recenterPos{ 0.0f, 0.0f, 0.0f };
    float m_recenterYaw = 0.0f;
    uint32_t m_targetEye = 0;
    uint32_t m_appliedEye = 0xFFFFFFFFu;
    bool m_menuFrustumValid = false;
    float m_menuTanLeft = -0.7f;
    float m_menuTanRight = 0.7f;
    float m_menuTanBottom = -0.4f;
    float m_menuTanTop = 0.4f;
    bool m_loggedMenuFrustum = false;
    float m_lastLoggedMenuSpanX = 0.0f;
    float m_lastLoggedMenuSpanY = 0.0f;
    float m_lastLoggedMenuMidX = 0.0f;
    float m_lastLoggedMenuMidY = 0.0f;

    // AER frame state
    bool m_frameActive = false;
    bool m_aerCaptured[2] = { false, false };
    bool m_aerDepthCaptured[2] = { false, false };
    float m_aerDepthNearZ[2] = { 0.03f, 0.03f };
    float m_aerDepthFarZ[2] = { 50000.0f, 50000.0f };
    XrView m_aerViews[2] = {};
    int m_aerStaleCount = 0;
    bool m_aerHadUI = false;

    // Simultaneous Dual-Eye frame state + Stage 3 Upscaler & Depth cache
    ID3D11Texture2D* m_dualLeftTex = nullptr;
    ID3D11RenderTargetView* m_dualLeftRTV = nullptr;
    ID3D11ShaderResourceView* m_dualLeftSRV = nullptr;
    uint32_t m_dualLeftW = 0;
    uint32_t m_dualLeftH = 0;
    DXGI_FORMAT m_dualLeftSrcFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT m_dualLeftSrvFmt = DXGI_FORMAT_UNKNOWN;
    XrView m_dualLeftView{};

    ID3D11Texture2D* m_upscaleTex = nullptr;
    ID3D11RenderTargetView* m_upscaleRTV = nullptr;
    ID3D11ShaderResourceView* m_upscaleSRV = nullptr;
    uint32_t m_upscaleW = 0;
    uint32_t m_upscaleH = 0;
    DXGI_FORMAT m_upscaleFmt = DXGI_FORMAT_UNKNOWN;

    ID3D11Texture2D* m_depthCopyTex = nullptr;
    ID3D11ShaderResourceView* m_depthCopySRV = nullptr;
    uint32_t m_depthCopyW = 0;
    uint32_t m_depthCopyH = 0;
    uint32_t m_depthCopySamples = 1;
    DXGI_FORMAT m_depthCopySrcFmt = DXGI_FORMAT_UNKNOWN;

    ID3D11Texture2D* m_dualLeftDepthTex = nullptr;
    ID3D11RenderTargetView* m_dualLeftDepthRTV = nullptr;
    ID3D11ShaderResourceView* m_dualLeftDepthSRV = nullptr;
    uint32_t m_dualLeftDepthW = 0;
    uint32_t m_dualLeftDepthH = 0;
    float m_dualLeftDepthNearZ = 0.03f;
    float m_dualLeftDepthFarZ = 50000.0f;
    std::atomic<bool> m_dualLeftDepthValid{ false };
    std::atomic<bool> m_frameActiveAtomic{ false };
    std::atomic<bool> m_xrShouldRender{ false };
    std::atomic<bool> m_dualLeftWorldRendered{ false };
    std::atomic<bool> m_dualLeftCaptured{ false };
    bool m_loggedFirstDualEye = false;
    int m_lastLoggedStereoMethod = -1;

    // Virtual 3D Rearview Mirror state ([EXP])
    static constexpr uint32_t kRearMirrorW = 512u;
    static constexpr uint32_t kRearMirrorH = 192u;
    ID3D11Texture2D* m_rearMirrorTex = nullptr;
    ID3D11RenderTargetView* m_rearMirrorRTV = nullptr;
    ID3D11ShaderResourceView* m_rearMirrorSRV = nullptr;
    DXGI_FORMAT m_rearMirrorFmt = DXGI_FORMAT_UNKNOWN;
    std::atomic<bool> m_rearMirrorHasFrame{ false };
    std::atomic<uint32_t> m_rearMirrorFrameCounter{ 0 };

    // UI separation / 3D world presence per frame
    std::atomic<bool> m_worldRenderedThisFrame{ false };
    std::atomic<bool> m_uiCapturedThisFrame{ false };
    std::atomic<bool> m_loggedFirstUICapture{ false };
    uint32_t m_noWorldFrameCount = 0;

    // Menu Quad anchor
    bool m_quadAnchorInitialized = false;
    XrPosef m_quadAnchorPose{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -2.2f} };

    // Cursor tracking for auto-hide during race
    POINT m_lastCursorPt{ 0, 0 };
    ULONGLONG m_lastCursorMoveMs = 0;
    bool m_hasLastCursorPt = false;

    // Hotkey edge-detection state
    bool m_prevKeyState[HK_COUNT] = {};

    // Native VR resolution fallback & logging state
    std::atomic<bool> m_nativeResRuntimeOk{ true };
    std::atomic<bool> m_blockedFullscreen{ false };
    bool m_borderlessApplied = false;
    int m_borderlessRecheckFrames = 120;
    bool m_loggedFullscreenExitAttempt = false;
    bool m_loggedFirstLaserHit = false;
    bool m_loggedFocusWarning = false;
    bool m_loggedWindowClientRect = false;
    uint32_t m_modePollCounter = 0;
    bool m_prevInRaceForProfile = false;
    uint32_t m_lastCarModelVersion = 0;

    // Controller, UI laser & haptics state
    std::mutex m_ctrlMutex;
    VRControllerInput m_ctrlInput{};
    bool m_ctrlSyncedThisFrame = false;
    float m_lastTrigL = 0.0f;
    float m_lastTrigR = 0.0f;
    bool m_prevCtrlShortcut[5] = { false, false, false, false, false };
    bool m_peekHudHeld = false;
    bool m_prevPhotoBtnA = false;
    ULONGLONG m_lastPhotoTickMs = 0;
    std::atomic<bool> m_photoCapturePending{ false };
    mutable std::mutex m_photoToastMutex;
    wchar_t m_lastPhotoToast[128] = {};
    ULONGLONG m_lastPhotoToastMs = 0;
    ULONGLONG m_menuComboDownMs = 0;
    bool m_menuComboLatched = false;
    bool m_prevRawBtnA = false;
    bool m_btnAConsumedByMenu = false;
    ULONGLONG m_tapBtnAPulseUntilMs = 0;
    bool m_prevRawBtnMenu = false;
    bool m_btnMenuConsumedByMenu = false;
    ULONGLONG m_tapBtnMenuPulseUntilMs = 0;
    int m_lastLoggedRaceUiSuppress = -1;
    int m_lastLoggedSmUiSuppress = -1;
    bool m_settingsTriggerLatch[2] = { false, false };
    bool m_settingsQuadValid = false;
    XrPosef m_settingsQuadPose{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.25f} };
    bool m_prevSettingsOpen = false;
    int m_activePointerHand = 1; // 0=Left, 1=Right
    bool m_handHadHit[2] = { false, false };
    float m_handLastU[2] = { 0.5f, 0.5f };
    float m_handLastV[2] = { 0.5f, 0.5f };
    float m_handHitDist[2] = { 0.0f, 0.0f };
    VRControllerHandVisual m_ctrlVisuals[2] = {};
    VRSteeringWheelVisual m_wheelVisual{};
    ULONGLONG m_handLastMoveMs[2] = { 0, 0 };
    ULONGLONG m_activeOffQuadSinceMs = 0;
    bool m_laserHitValid = false;
    float m_laserU = 0.5f;
    float m_laserV = 0.5f;
    bool m_hasPrevLaserUV = false;
    float m_prevLaserU = 0.5f;
    float m_prevLaserV = 0.5f;
    bool m_laserMouseDown = false;

    mutable std::mutex m_editorMutex;
    std::atomic<bool> m_editorWorldPickActive{ false };
    std::atomic<bool> m_editorUiHoverActive{ false };
    bool m_editorShowUiQuad = true;
    EditorPanelLayout m_activeEditorPanel{};
    bool m_hasPrevWorldAim = false;
    XrVector3f m_prevWorldAimPos{};
    XrVector3f m_prevWorldAimDir{};
    int m_worldCursorJitterParity = 0;
    int m_editorWorldWakeFrames = 0;
    bool m_editorDeskCustomPose = false;
    XrPosef m_editorDeskPose{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, -0.36f, -1.25f} };
    bool m_editorDeskDragging = false;
    int m_editorDeskDragHand = 1;
    XrVector3f m_editorDeskDragRelPos{};
    XrQuaternionf m_editorDeskDragRelOri{ 0.0f, 0.0f, 0.0f, 1.0f };
    bool m_editorWasActive = false;
    EditorKind m_prevEditorKind = EDITOR_NONE;
    bool m_editorTriggerLatch[2] = { false, false };
    bool m_laserTriggerLatch[2] = { false, false };
    bool m_editorBtnLatchA = false;
    bool m_editorBtnLatchB = false;
    bool m_editorBtnLatchX = false;
    bool m_editorBtnLatchY = false;
    bool m_editorBtnLatchMenu = false;
    bool m_editorBtnLatchL3 = false;
    bool m_editorBtnLatchR3 = false;
    bool m_prevEditorForceFullUi = false;
    ULONGLONG m_editorClickBlockUntilMs = 0;
    bool m_prevEditorBtnA = false;
    bool m_prevEditorBtnB = false;
    bool m_prevEditorBtnX = false;
    bool m_prevEditorBtnY = false;
    bool m_prevEditorBtnMenu = false;
    bool m_prevEditorBtnL3 = false;
    bool m_prevEditorBtnR3 = false;
    bool m_prevEditorWorldDown = false;
    bool m_prevEditorGripHeld[2] = { false, false };
    XrVector3f m_prevEditorGripPos[2] = {};
    bool m_prevEditorPinchActive = false;
    float m_prevEditorPinchDist = 0.0f;
    bool m_editorRmbDown = false;
    bool m_editorDeleteKeyDown = false;
    bool m_editorShiftKeyDown = false;
    bool m_prevEditorOffTrigDown = false;
    float m_editorWheelAccum = 0.0f;
    bool m_editorWorldHitValid = false;
    float m_editorWorldHitDist = 0.0f;
    ULONGLONG m_editorWorldHitMs = 0;
    ULONGLONG m_editorLastTickMs = 0;
    XrPosef m_editorWorldAimPose{};
    bool m_editorWorldAimValid = false;
    EditorCameraDelta m_pendingEditorCamDelta{};
    PainterCommand m_pendingPainterCmd{};

    std::mutex m_vibMutex;
    float m_gameVibLeft = 0.0f;
    float m_gameVibRight = 0.0f;
    ULONGLONG m_lastGameVibMs = 0;
    bool m_prevHapticActive[2] = { false, false };
    ULONGLONG m_pulseEndMs[2] = { 0, 0 };
    float m_pulseAmp[2] = { 0.0f, 0.0f };
    float m_pulseFreq[2] = { 0.0f, 0.0f };
    ULONGLONG m_cue2StartMs[2] = { 0, 0 };
    ULONGLONG m_cue2EndMs[2] = { 0, 0 };
    float m_cue2Amp[2] = { 0.0f, 0.0f };
    float m_cue2Freq[2] = { 0.0f, 0.0f };
    int m_prevCueCountdownSec = -1;
    ULONGLONG m_prevCueCpCrossMs = 0;
    int m_prevCueRaceState = -1;
    uint32_t m_smPrevShotSeq = 0;
    uint32_t m_smPrevHitTakenSeq = 0;
    uint32_t m_smPrevHitInflictedSeq = 0;
    uint32_t m_smPrevElimSeq = 0;
    bool m_smHapticsSeqInited = false;

    // Active driving device detection (VR vs Keyboard / Wheel / Gamepad)
    std::atomic<uint64_t> m_lastVrDriveMs{ 0 };
    std::atomic<uint64_t> m_lastNonVrDriveMs{ 0 };
    ULONGLONG m_lastJoyPollMs = 0;
    bool m_joyHasBaseline[3] = { false, false, false };
    DWORD m_joyPrevAxes[3][4] = {};

    // Air Steering Wheel runtime state
    bool m_airWheelGrabbed[2] = { false, false };
    bool m_airWheelPrevNear[2] = { false, false };
    bool m_airWheelPrevGripBtn[2] = { false, false };
    float m_airWheelAngleRad = 0.0f;
    float m_airWheelPrevPairAngle = 0.0f;
    float m_airWheelPrevHandAngle[2] = { 0.0f, 0.0f };
    float m_airWheelHandRimAngle[2] = { 3.14159265f, 0.0f };
    int m_airWheelPrevGrabCount = 0;
    ULONGLONG m_lastWheelUpdateMs = 0;

    // Tabletop Replay Diorama hand interaction state ([EXP])
    bool m_prevTabletopGrip[2] = { false, false };
    XrVector3f m_prevTabletopGripPos[2] = {};
    bool m_prevTabletopPinch = false;
    float m_prevTabletopPinchDist = 0.0f;
    float m_prevTabletopPinchYaw = 0.0f;
    bool m_prevTabletopBtnX = false;
    bool m_prevTabletopBtnB = false;
    ULONGLONG m_lastTabletopMs = 0;

    // Hand Grab-to-Place Repositioning (1..HUD_PANEL_COUNT = Race HUD panels, REPOS_MODE_WHEEL = Air Wheel)
    std::atomic<int> m_repositionMode{ 0 };
    bool m_reposDragging = false;
    bool m_reposDirty = false;
    int m_reposDragHand = 1;
    XrPosef m_reposLivePose{ {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, -0.2f, -0.6f} };
    XrVector3f m_reposDragRelPos{};
    XrQuaternionf m_reposDragRelOri{ 0.0f, 0.0f, 0.0f, 1.0f };
    bool m_prevReposGrip[2] = { false, false };
    bool m_reposExitLatch = false;
    bool m_prevReposBtnX = false;
    bool m_prevReposBtnB = false;
    bool m_prevReposBtnMenu = false;
    ULONGLONG m_lastReposUpdateMs = 0;

    // Perf FPS / CPU / GPU monitor, Comfort Vignette & Smooth Fade-to-Black
    static constexpr int kGpuQueryRing = 4;
    std::atomic<bool> m_perfStatsActive{ false };
    ID3D11Query* m_gpuDisjointQ[kGpuQueryRing] = {};
    ID3D11Query* m_gpuStartQ[kGpuQueryRing] = {};
    ID3D11Query* m_gpuEndQ[kGpuQueryRing] = {};
    bool m_gpuQueryIssued[kGpuQueryRing] = {};
    int  m_gpuQueryWriteIdx = 0;
    int  m_gpuActiveSlot = -1;
    bool m_gpuQueriesFailed = false;

    LARGE_INTEGER m_perfLastFrameQpc{};
    LARGE_INTEGER m_perfAfterSubmitQpc{};
    LARGE_INTEGER m_perfFrameWorkStartQpc{};
    int64_t m_perfPreWaitCpuTicks = 0;
    float m_smoothedFps = 0.0f;
    float m_smoothedFrameMs = 0.0f;
    float m_smoothedCpuMs = 0.0f;
    float m_smoothedGpuMs = 0.0f;
    bool  m_gpuMsValid = false;
    float m_targetFrameMs = 11.11f;
    int   m_reprojStreak = 0;
    bool  m_isReprojecting = false;

    float m_vignetteAmount = 0.0f;
    float m_fadeAmount = 0.0f;
    ULONGLONG m_fadeHoldUntilMs = 0;
    LARGE_INTEGER m_fadeLastQpc{};
    int   m_prevFadeMode = -1;
    bool  m_prevFadeInRace = false;
    bool  m_prevFadeHudValid = false;
    int32_t m_prevFadeRespawns = 0;
    int32_t m_prevFadeRaceState = -1;
    bool  m_prevFadeCamValid = false;
    float m_prevFadeCamPos[3] = { 0.0f, 0.0f, 0.0f };

    // ShootMania VR state
    mutable std::mutex m_smMutex;
    ShootManiaVRInput m_smInput{};
    ShootManiaBodyPoses m_smBodyPoses{};
    float m_smPendingTurnDeltaYaw = 0.0f;
    bool m_smRecenterRequested = false;
    bool m_smSnapTurnLatch = false;
    ULONGLONG m_smLastTurnQpc = 0;
    ULONGLONG m_smLastFireHapticMs = 0;
    bool m_prevInSmForProfile = false;
    bool m_smUiQuadAnchored = false;
    XrPosef m_smUiQuadPose{};

    std::atomic<bool> m_initialized{ false };
    std::atomic<bool> m_stereoOverrideActive{ false };
    std::atomic<bool> m_sessionRunning{ false };
    bool m_mockHmdMode = false;
    uint32_t m_getSystemFailCount = 0;
    uint32_t m_endFrameFailCount = 0;
    int m_lastLoggedVrMode = -1;
};
