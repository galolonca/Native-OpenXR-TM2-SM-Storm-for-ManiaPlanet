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

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

class VRSettingsUI {
public:
    static constexpr uint32_t kWidth = 1200;
    static constexpr uint32_t kHeight = 760;

    static VRSettingsUI& Get();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();
    void AttachWindow(HWND hwnd);

    bool IsOpen() const { return m_open.load(std::memory_order_acquire); }
    void SetOpen(bool open);
    bool ToggleOpen();

    bool IsCapturingKey() const { return m_capturingAction.load(std::memory_order_acquire) >= 0; }
    bool WasKeyCaptureJustFinished() const;

    void MarkDirty() { m_dirty.store(true, std::memory_order_release); }

    // VR laser pointer interaction (u, v in [0..1] over panel quad) + optional right-stick scroll
    bool UpdateVRPointer(bool hitValid, float u, float v, bool triggerDown,
                         bool& outHapticClick, bool& outHapticHover,
                         float scrollStickY = 0.0f);
    void ClearVRPointer();

    // Fallback polling during keybind capture
    void PollKeyCaptureFallback();

    // Render onto OpenXR swapchain RTV (1200x760 full target)
    bool RenderToRTV(ID3D11RenderTargetView* targetRTV, uint32_t targetW, uint32_t targetH, bool targetIsSrgb);

    // Render centered translucent overlay onto backbuffer (VR desktop mirror & Flat desktop mode)
    void RenderToBackBuffer(ID3D11Texture2D* backBuffer);

    // Called from D3D11Hook::Hooked_Present when VR headset is not initialized (flat monitor mode)
    void TickFlatMode(IDXGISwapChain* swapChain, ID3D11Texture2D* backBuffer);

    struct Widget {
        int id = 0;
        RECT rc{};
        int action = 0;
        int param = 0;
        bool isButton = true;
        const wchar_t* tipTitleRu = nullptr;
        const wchar_t* tipTitleEn = nullptr;
        const wchar_t* tipRu = nullptr;
        const wchar_t* tipEn = nullptr;
    };

private:
    VRSettingsUI() = default;
    ~VRSettingsUI() { Shutdown(); }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool InitD3DResources();
    void ReleaseD3DResources();
    bool InitGdiResources();
    void ReleaseGdiResources();
    void RebuildCanvasAndUploadLocked();
    void BlitToRTV(ID3D11RenderTargetView* rtv, uint32_t vpX, uint32_t vpY, uint32_t vpW, uint32_t vpH,
                   bool targetIsSrgb, bool clearTargetBeforeDraw, float ptrU, float ptrV, bool ptrVisible);

    int HitTestLocked(int px, int py) const;
    int HitTestTipLocked(int px, int py) const;
    void ExecuteWidgetActionLocked(int action, int param, bool& outNeedRecenter, int& outStartReposMode);
    void SetStatusLocked(const std::wstring& msg);
    bool CompleteKeyCaptureLocked(int vk, uint8_t mods);

    void UpdateDesktopOverlayRect(uint32_t bbW, uint32_t bbH);
    bool ClientPointToPanelUV(HWND hwnd, int clientX, int clientY, float& outU, float& outV, bool& outInside) const;

    std::atomic<bool> m_open{ false };
    std::atomic<int>  m_capturingAction{ -1 };
    std::atomic<ULONGLONG> m_captureStartMs{ 0 };
    std::atomic<ULONGLONG> m_captureFinishMs{ 0 };
    std::atomic<bool> m_dirty{ true };

    mutable std::mutex m_uiMutex;
    int m_page = 0;              // Unified sidebar SettingsPage index (0 = Quick Start)
    int m_shaderSubTab = 0;      // 0=Overview/Engine, 1=Lighting/RTX, 2=Sky/Weather/Water, 3=Color/[EXP]
    int m_scrollY = 0;
    int m_maxScrollY = 0;
    ULONGLONG m_lastScrollQpcMs = 0;
    int m_lastAutoGameMode = -1; // -1=none, 0=TM, 1=SM
    int m_hoverWidgetId = -1;
    int m_hoverTipWidgetId = -1;
    int m_pressedWidgetId = -1;
    std::vector<Widget> m_widgets;
    std::wstring m_statusMsg;
    ULONGLONG m_statusMsgMs = 0;

    // VR laser state
    bool m_vrPtrValid = false;
    float m_vrPtrU = 0.5f;
    float m_vrPtrV = 0.5f;
    bool m_prevVrTrig = false;
    int m_vrRepeatWidgetId = -1;
    ULONGLONG m_vrRepeatNextMs = 0;

    // Desktop mouse pointer state
    bool m_mousePtrValid = false;
    float m_mousePtrU = 0.5f;
    float m_mousePtrV = 0.5f;
    POINT m_lastDeskCursorPt{ 0, 0 };
    bool m_hasDeskCursorPt = false;
    float m_deskRectL = 0.1f;
    float m_deskRectT = 0.1f;
    float m_deskRectW = 0.8f;
    float m_deskRectH = 0.8f;

    // Flat mode hotkey edge tracking
    bool m_prevFlatMenuKeyDown = false;

    // Window subclassing
    std::mutex m_hwndMutex;
    HWND m_attachedHwnd = nullptr;
    WNDPROC m_origWndProc = nullptr;

    // D3D11 resources (independent from OpenXRManager teardown if flat mode uses them)
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11SamplerState* m_sampler = nullptr;
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11DepthStencilState* m_dss = nullptr;
    ID3D11BlendState* m_blendReplace = nullptr;
    ID3D11BlendState* m_blendAlpha = nullptr;
    ID3D11Buffer* m_cb = nullptr;
    ID3D11Texture2D* m_tex = nullptr;
    ID3D11ShaderResourceView* m_srvSrgb = nullptr;
    ID3D11ShaderResourceView* m_srvUnorm = nullptr;

    // GDI offscreen canvas
    HDC m_dibDC = nullptr;
    HBITMAP m_dibBitmap = nullptr;
    HGDIOBJ m_oldBitmap = nullptr;
    void* m_dibPixels = nullptr;
    HFONT m_fontTitle = nullptr;
    HFONT m_fontTab = nullptr;
    HFONT m_fontRow = nullptr;
    HFONT m_fontSection = nullptr;
    HFONT m_fontSmall = nullptr;
};
