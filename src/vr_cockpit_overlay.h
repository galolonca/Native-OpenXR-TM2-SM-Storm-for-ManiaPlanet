#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <mutex>
#include <vector>

#include "game_hooks.h"
#include "vr_config.h"

struct VRPerfMetrics {
    float fps = 0.0f;
    float frameMs = 0.0f;
    float cpuMs = 0.0f;
    float gpuMs = 0.0f;
    float targetMs = 11.11f;
    bool  gpuValid = false;
    bool  dualEyeActive = false;
    bool  reprojecting = false;
};

class VRCockpitOverlay {
public:
    static constexpr uint32_t kWidth = 512;
    static constexpr uint32_t kHeight = 256;
    static constexpr uint32_t kChatW = 768;
    static constexpr uint32_t kChatH = 416;
    static constexpr uint32_t kSmHitSize = 384;
    static constexpr int kSlotCount = HUD_PANEL_COUNT + 2; // 0..HUD_PANEL_COUNT-1 = Race HUD, +0 = Editor hints, +1 = Perf monitor

    static VRCockpitOverlay& Get();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();

    bool RenderRacePanelToRTV(int panelId,
                              ID3D11RenderTargetView* targetRTV,
                              uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                              const VehicleTelemetry& tel,
                              const RaceHudData& hud,
                              bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                              bool repositioning,
                              float bgOpacity = 1.0f,
                              bool minimalStyle = false);

    bool RenderEditorHintsToRTV(ID3D11RenderTargetView* targetRTV,
                                uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                EditorKind kind, bool ru);

    bool RenderPerfMonitorToRTV(ID3D11RenderTargetView* targetRTV,
                                uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                const VRPerfMetrics& perf, bool ru);

    bool RenderSmPanelToRTV(int panelId,
                            ID3D11RenderTargetView* targetRTV,
                            uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                            const ShootManiaHudData& smHud,
                            bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                            bool repositioning,
                            float bgOpacity = 0.88f,
                            bool minimalStyle = false);

    bool RenderChatPanelToRTV(ID3D11RenderTargetView* targetRTV,
                              uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                              const VRChatSnapshot& chat,
                              bool ru, bool repositioning,
                              float opacity, float fadeAlpha);

    bool RenderSmHitIndicatorToRTV(ID3D11RenderTargetView* targetRTV,
                                   uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                   const ShootManiaHudData& smHud,
                                   uint64_t nowMs);

private:
    VRCockpitOverlay() = default;
    ~VRCockpitOverlay() { Shutdown(); }

    bool InitD3DResources();
    void ReleaseD3DResources();
    bool InitGdiResources();
    void ReleaseGdiResources();

    void ApplyRoundedCardAlphaAndUploadLocked(int slot, float bgOpacity = 1.0f, bool minimalStyle = false, bool slimBanner = false);
    void DrawRacePanelCanvasLocked(int panelId,
                                   const VehicleTelemetry& tel,
                                   const RaceHudData& hud,
                                   bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                   bool repositioning,
                                   float bgOpacity, bool minimalStyle);
    void DrawEditorHintsCanvasLocked(EditorKind kind, bool ru, bool aIsMenu);
    void DrawPerfMonitorCanvasLocked(const VRPerfMetrics& perf, bool ru);
    void DrawSmPanelCanvasLocked(int panelId,
                                 const ShootManiaHudData& smHud,
                                 bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                 bool repositioning,
                                 float bgOpacity, bool minimalStyle);
    void BlitToRTV(int slot, ID3D11RenderTargetView* rtv, uint32_t targetW, uint32_t targetH, bool targetIsSrgb);
    void BlitSrvToRTV(ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv, uint32_t targetW, uint32_t targetH);

    std::mutex m_mutex;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11SamplerState* m_sampler = nullptr;
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11DepthStencilState* m_dss = nullptr;
    ID3D11BlendState* m_blendReplace = nullptr;
    struct SlotCache {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srvSrgb = nullptr;
        ID3D11ShaderResourceView* srvUnorm = nullptr;
        int lastMode = 0; // 0=none, 1..7=Race HUD panels, 2=Editor hints
        ULONGLONG lastRedrawMs = 0;
        int lastIntA = -999;
        int lastIntB = -999;
        int lastIntC = -999;
        uint32_t lastFlags = 0;
        bool lastRepos = false;
        bool lastRu = false;
        int lastOpacityPct = -1;
        bool lastMinimal = false;
        EditorKind lastEditorKind = EDITOR_NONE;
    };
    SlotCache m_slots[kSlotCount]{};

    HDC m_dibDC = nullptr;
    HBITMAP m_dibBitmap = nullptr;
    HGDIOBJ m_oldBitmap = nullptr;
    void* m_dibPixels = nullptr;
    HFONT m_fontSpeed = nullptr;
    HFONT m_fontGear = nullptr;
    HFONT m_fontChrono = nullptr;
    HFONT m_fontMed = nullptr;
    HFONT m_fontTitle = nullptr;
    HFONT m_fontRow = nullptr;
    HFONT m_fontSmall = nullptr;

    // Dedicated Custom 3D Chat HUD target & DIB
    ID3D11Texture2D* m_chatTex = nullptr;
    ID3D11ShaderResourceView* m_chatSrvSrgb = nullptr;
    ID3D11ShaderResourceView* m_chatSrvUnorm = nullptr;
    HDC m_chatDC = nullptr;
    HBITMAP m_chatBmp = nullptr;
    HGDIOBJ m_chatOldBmp = nullptr;
    void* m_chatPixels = nullptr;
    HFONT m_chatFont = nullptr;
    uint32_t m_chatLastSeq = 0xFFFFFFFFu;
    bool m_chatLastRepos = false;
    bool m_chatLastRu = false;
    int m_chatLastOpacityPct = -1;
    int m_chatLastFadePct = -1;

    // Dedicated ShootMania 3D Hit / Damage Direction target & pixel buffer
    ID3D11Texture2D* m_smHitTex = nullptr;
    ID3D11ShaderResourceView* m_smHitSrvSrgb = nullptr;
    ID3D11ShaderResourceView* m_smHitSrvUnorm = nullptr;
    std::vector<uint32_t> m_smHitPixels;

    float m_observedMaxRpm = 9000.0f;
};
