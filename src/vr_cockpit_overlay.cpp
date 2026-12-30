#include "vr_cockpit_overlay.h"
#include "vr_config.h"
#include "d3d11_hook.h"
#include "log.h"

static_assert(VRCockpitOverlay::kSlotCount >= HUD_PANEL_COUNT + 1, "Overlay slot count too small");

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

const char* g_overlayVS = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv = uv;
    return o;
}
)";

const char* g_overlayPS = R"(
Texture2D overlayTex : register(t0);
SamplerState linSamp : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return overlayTex.Sample(linSamp, uv);
}
)";

namespace {

class OverlayStateBackup {
public:
    explicit OverlayStateBackup(ID3D11DeviceContext* ctx) : m_ctx(ctx) {
        if (!m_ctx) return;
        m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, &m_dsv);
        m_ctx->RSGetViewports(&m_numViewports, m_viewports);
        m_ctx->RSGetState(&m_rs);
        m_ctx->OMGetBlendState(&m_blend, m_blendFactor, &m_sampleMask);
        m_ctx->OMGetDepthStencilState(&m_dss, &m_stencilRef);
        m_ctx->VSGetShader(&m_vs, nullptr, nullptr);
        m_ctx->PSGetShader(&m_ps, nullptr, nullptr);
        m_ctx->GSGetShader(&m_gs, nullptr, nullptr);
        m_ctx->HSGetShader(&m_hs, nullptr, nullptr);
        m_ctx->DSGetShader(&m_ds, nullptr, nullptr);
        m_ctx->IAGetInputLayout(&m_inputLayout);
        m_ctx->IAGetPrimitiveTopology(&m_topology);
        m_ctx->PSGetShaderResources(0, 1, &m_psSrv);
        m_ctx->PSGetSamplers(0, 1, &m_psSampler);
    }

    ~OverlayStateBackup() {
        if (!m_ctx) return;
        m_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_rtvs, m_dsv);
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (m_rtvs[i]) m_rtvs[i]->Release();
        }
        if (m_dsv) m_dsv->Release();

        m_ctx->RSSetViewports(m_numViewports, m_viewports);
        m_ctx->RSSetState(m_rs);
        if (m_rs) m_rs->Release();

        D3D11Hook::CallOriginalOMSetBlendState(m_ctx, m_blend, m_blendFactor, m_sampleMask);
        if (m_blend) m_blend->Release();

        m_ctx->OMSetDepthStencilState(m_dss, m_stencilRef);
        if (m_dss) m_dss->Release();

        m_ctx->VSSetShader(m_vs, nullptr, 0);
        if (m_vs) m_vs->Release();
        m_ctx->PSSetShader(m_ps, nullptr, 0);
        if (m_ps) m_ps->Release();
        m_ctx->GSSetShader(m_gs, nullptr, 0);
        if (m_gs) m_gs->Release();
        m_ctx->HSSetShader(m_hs, nullptr, 0);
        if (m_hs) m_hs->Release();
        m_ctx->DSSetShader(m_ds, nullptr, 0);
        if (m_ds) m_ds->Release();

        m_ctx->IASetInputLayout(m_inputLayout);
        if (m_inputLayout) m_inputLayout->Release();
        m_ctx->IASetPrimitiveTopology(m_topology);

        m_ctx->PSSetShaderResources(0, 1, &m_psSrv);
        if (m_psSrv) m_psSrv->Release();
        m_ctx->PSSetSamplers(0, 1, &m_psSampler);
        if (m_psSampler) m_psSampler->Release();
    }

private:
    ID3D11DeviceContext* m_ctx = nullptr;
    ID3D11RenderTargetView* m_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* m_dsv = nullptr;
    UINT m_numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT m_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11RasterizerState* m_rs = nullptr;
    ID3D11BlendState* m_blend = nullptr;
    FLOAT m_blendFactor[4] = {};
    UINT m_sampleMask = 0xFFFFFFFFu;
    ID3D11DepthStencilState* m_dss = nullptr;
    UINT m_stencilRef = 0;
    ID3D11VertexShader* m_vs = nullptr;
    ID3D11PixelShader* m_ps = nullptr;
    ID3D11GeometryShader* m_gs = nullptr;
    ID3D11HullShader* m_hs = nullptr;
    ID3D11DomainShader* m_ds = nullptr;
    ID3D11InputLayout* m_inputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY m_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11ShaderResourceView* m_psSrv = nullptr;
    ID3D11SamplerState* m_psSampler = nullptr;
};

void DrawBox(HDC hdc, const RECT& r, COLORREF fill, COLORREF border, int radius = 8) {
    HGDIOBJ oldPen = SelectObject(hdc, GetStockObject(DC_PEN));
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(DC_BRUSH));
    SetDCPenColor(hdc, border);
    SetDCBrushColor(hdc, fill);
    if (radius > 0) {
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    } else {
        Rectangle(hdc, r.left, r.top, r.right, r.bottom);
    }
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
}

void DrawStr(HDC hdc, HFONT font, const RECT& r, const wchar_t* text, COLORREF color, UINT fmt) {
    if (!text) return;
    HGDIOBJ oldFont = SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, color);
    RECT rr = r;
    DrawTextW(hdc, text, -1, &rr, fmt | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(hdc, oldFont);
}

void DrawStrOpt(HDC hdc, HFONT font, const RECT& r, const wchar_t* text, COLORREF color, UINT fmt, bool withShadow) {
    if (!text) return;
    if (withShadow) {
        RECT rs{ r.left + 2, r.top + 2, r.right + 2, r.bottom + 2 };
        DrawStr(hdc, font, rs, text, RGB(2, 4, 8), fmt);
    }
    DrawStr(hdc, font, r, text, color, fmt);
}

const wchar_t* GetSurfaceNameW(uint32_t mat, bool ru) {
    if (mat == 0xFFFFu) return ru ? L"ВОЗДУХ" : L"AIRBORNE";
    switch (mat) {
        case 0:  return ru ? L"БЕТОН" : L"CONCRETE";
        case 1:  return ru ? L"ПЛИТКА" : L"PAVEMENT";
        case 2:  return ru ? L"ТРАВА" : L"GRASS";
        case 3:  return ru ? L"ЛЁД" : L"ICE";
        case 4:  return ru ? L"МЕТАЛЛ" : L"METAL";
        case 5:  return ru ? L"ПЕСОК" : L"SAND";
        case 6:  return ru ? L"ГРЯЗЬ" : L"DIRT";
        case 7:
        case 26:
        case 30: return L"TURBO";
        case 8:  return ru ? L"ГРУНТ" : L"DIRT ROAD";
        case 9:
        case 10: return ru ? L"РЕЗИНА" : L"RUBBER";
        case 12: return ru ? L"КАМЕНЬ" : L"ROCK";
        case 13: return ru ? L"ВОДА" : L"WATER";
        case 14:
        case 37: return ru ? L"ДЕРЕВО" : L"WOOD";
        case 16: return ru ? L"АСФАЛЬТ" : L"ASPHALT";
        case 17: return ru ? L"МОКР.ГРУНТ" : L"WET DIRT";
        case 18: return ru ? L"МОКР.АСФ." : L"WET ASPHALT";
        case 19: return ru ? L"МОКР.ПЛИТ." : L"WET PAVEMENT";
        case 20: return ru ? L"МОКР.ТРАВА" : L"WET GRASS";
        case 21: return ru ? L"СНЕГ" : L"SNOW";
        case 22:
        case 32: return ru ? L"МЕТАЛЛ" : L"METAL";
        case 29: return ru ? L"НАКАТ" : L"FREEWHEEL";
        case 33: return ru ? L"КАМЕНЬ" : L"STONE";
        case 49: return ru ? L"ЛЕС" : L"FOREST";
        case 50: return ru ? L"ПШЕНИЦА" : L"WHEAT";
        case 55:
        case 62:
        case 64: return ru ? L"МАГНИТ" : L"MAGNETIC";
        default: return ru ? L"ТРАССА" : L"TRACK";
    }
}

void FormatRaceTimeW(int32_t ms, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    if (ms < 0) {
        wcscpy_s(out, cap, L"--:--.--");
        return;
    }
    const int64_t totalCs = static_cast<int64_t>(ms) / 10;
    const int cs = static_cast<int>(totalCs % 100);
    const int64_t totalSec = totalCs / 100;
    const int sec = static_cast<int>(totalSec % 60);
    const int64_t min = totalSec / 60;
    if (min >= 60) {
        const int hr = static_cast<int>(min / 60);
        const int m = static_cast<int>(min % 60);
        swprintf_s(out, cap, L"%d:%02d:%02d.%02d", hr, m, sec, cs);
    } else {
        swprintf_s(out, cap, L"%02d:%02d.%02d", static_cast<int>(min), sec, cs);
    }
}

void FormatSplitDeltaW(int32_t deltaMs, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    const wchar_t sign = (deltaMs > 0) ? L'+' : L'-';
    const int64_t absMs = (deltaMs >= 0) ? static_cast<int64_t>(deltaMs) : -static_cast<int64_t>(deltaMs);
    const int wholeSec = static_cast<int>(absMs / 1000);
    const int cs = static_cast<int>((absMs % 1000) / 10);
    swprintf_s(out, cap, L"%c%d.%02d", sign, wholeSec, cs);
}

} // namespace

VRCockpitOverlay& VRCockpitOverlay::Get() {
    static VRCockpitOverlay inst;
    return inst;
}

bool VRCockpitOverlay::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_device == device && m_context == context && m_vs && m_ps && m_slots[0].tex) {
        return true;
    }

    ReleaseD3DResources();
    m_device = device;
    m_context = context;
    m_device->AddRef();
    m_context->AddRef();

    if (!InitGdiResources() || !InitD3DResources()) {
        ReleaseD3DResources();
        if (m_context) { m_context->Release(); m_context = nullptr; }
        if (m_device)  { m_device->Release();  m_device = nullptr; }
        return false;
    }

    for (auto& s : m_slots) {
        s.lastMode = 0;
        s.lastRedrawMs = 0;
    }
    return true;
}

void VRCockpitOverlay::Shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& s : m_slots) {
        s.lastMode = 0;
        s.lastRedrawMs = 0;
    }
    ReleaseD3DResources();
    ReleaseGdiResources();
    if (m_context) { m_context->Release(); m_context = nullptr; }
    if (m_device)  { m_device->Release();  m_device = nullptr; }
}

bool VRCockpitOverlay::InitGdiResources() {
    if (m_dibDC && m_dibBitmap && m_dibPixels) return true;
    ReleaseGdiResources();

    m_dibDC = CreateCompatibleDC(nullptr);
    if (!m_dibDC) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(kWidth);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(kHeight);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    m_dibBitmap = CreateDIBSection(m_dibDC, &bmi, DIB_RGB_COLORS, &m_dibPixels, nullptr, 0);
    if (!m_dibBitmap || !m_dibPixels) {
        ReleaseGdiResources();
        return false;
    }
    m_oldBitmap = SelectObject(m_dibDC, m_dibBitmap);

    auto makeFont = [](int height, int weight) -> HFONT {
        return CreateFontW(
            -height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    m_fontSpeed  = makeFont(74, FW_BOLD);
    m_fontGear   = makeFont(62, FW_BOLD);
    m_fontChrono = makeFont(64, FW_BOLD);
    m_fontMed    = makeFont(28, FW_BOLD);
    m_fontTitle  = makeFont(18, FW_BOLD);
    m_fontRow    = makeFont(15, FW_SEMIBOLD);
    m_fontSmall  = makeFont(13, FW_NORMAL);

    m_chatDC = CreateCompatibleDC(nullptr);
    if (m_chatDC) {
        BITMAPINFO cbmi{};
        cbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        cbmi.bmiHeader.biWidth = static_cast<LONG>(kChatW);
        cbmi.bmiHeader.biHeight = -static_cast<LONG>(kChatH);
        cbmi.bmiHeader.biPlanes = 1;
        cbmi.bmiHeader.biBitCount = 32;
        cbmi.bmiHeader.biCompression = BI_RGB;
        m_chatBmp = CreateDIBSection(m_chatDC, &cbmi, DIB_RGB_COLORS, &m_chatPixels, nullptr, 0);
        if (m_chatBmp && m_chatPixels) {
            m_chatOldBmp = SelectObject(m_chatDC, m_chatBmp);
        }
        m_chatFont = makeFont(20, FW_SEMIBOLD);
    }
    return true;
}

void VRCockpitOverlay::ReleaseGdiResources() {
    if (m_chatFont)   { DeleteObject(m_chatFont);   m_chatFont = nullptr; }
    if (m_chatDC && m_chatOldBmp) { SelectObject(m_chatDC, m_chatOldBmp); m_chatOldBmp = nullptr; }
    if (m_chatBmp)    { DeleteObject(m_chatBmp);    m_chatBmp = nullptr; }
    if (m_chatDC)     { DeleteDC(m_chatDC);         m_chatDC = nullptr; }
    m_chatPixels = nullptr;
    if (m_fontSmall)  { DeleteObject(m_fontSmall);  m_fontSmall = nullptr; }
    if (m_fontRow)    { DeleteObject(m_fontRow);    m_fontRow = nullptr; }
    if (m_fontTitle)  { DeleteObject(m_fontTitle);  m_fontTitle = nullptr; }
    if (m_fontMed)    { DeleteObject(m_fontMed);    m_fontMed = nullptr; }
    if (m_fontChrono) { DeleteObject(m_fontChrono); m_fontChrono = nullptr; }
    if (m_fontGear)   { DeleteObject(m_fontGear);   m_fontGear = nullptr; }
    if (m_fontSpeed)  { DeleteObject(m_fontSpeed);  m_fontSpeed = nullptr; }
    if (m_dibDC && m_oldBitmap) {
        SelectObject(m_dibDC, m_oldBitmap);
        m_oldBitmap = nullptr;
    }
    if (m_dibBitmap) {
        DeleteObject(m_dibBitmap);
        m_dibBitmap = nullptr;
    }
    if (m_dibDC) {
        DeleteDC(m_dibDC);
        m_dibDC = nullptr;
    }
    m_dibPixels = nullptr;
}

bool VRCockpitOverlay::InitD3DResources() {
    if (!m_device) return false;

    auto compile = [](const char* src, const char* dbg, const char* prof, ID3DBlob** outBlob) -> bool {
        ID3DBlob* err = nullptr;
        HRESULT hr = D3DCompile(src, strlen(src), dbg, nullptr, nullptr, "main", prof, 0, 0, outBlob, &err);
        if (FAILED(hr)) {
            LOG("ERROR: %s compile failed: %s", dbg,
                err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown");
            if (err) err->Release();
            return false;
        }
        if (err) err->Release();
        return true;
    };

    ID3DBlob* vsB = nullptr;
    ID3DBlob* psB = nullptr;
    if (!compile(g_overlayVS, "TM2VR_OverlayVS", "vs_5_0", &vsB)) return false;
    if (!compile(g_overlayPS, "TM2VR_OverlayPS", "ps_5_0", &psB)) {
        vsB->Release();
        return false;
    }

    HRESULT hr = m_device->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &m_vs);
    vsB->Release();
    if (FAILED(hr)) { psB->Release(); return false; }

    hr = m_device->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &m_ps);
    psB->Release();
    if (FAILED(hr)) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_device->CreateSamplerState(&sd, &m_sampler))) return false;

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = FALSE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(m_device->CreateRasterizerState(&rd, &m_rs))) return false;

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dsd.StencilEnable = FALSE;
    if (FAILED(m_device->CreateDepthStencilState(&dsd, &m_dss))) return false;

    D3D11_BLEND_DESC bdRep{};
    bdRep.RenderTarget[0].BlendEnable = FALSE;
    bdRep.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&bdRep, &m_blendReplace))) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kWidth;
    td.Height = kHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;

    for (int i = 0; i < kSlotCount; ++i) {
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_slots[i].tex))) return false;
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if (FAILED(m_device->CreateShaderResourceView(m_slots[i].tex, &srvd, &m_slots[i].srvSrgb))) return false;
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        if (FAILED(m_device->CreateShaderResourceView(m_slots[i].tex, &srvd, &m_slots[i].srvUnorm))) return false;
    }

    // Chat HUD texture (768x416)
    td.Width = kChatW;
    td.Height = kChatH;
    if (SUCCEEDED(m_device->CreateTexture2D(&td, nullptr, &m_chatTex)) && m_chatTex) {
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        m_device->CreateShaderResourceView(m_chatTex, &srvd, &m_chatSrvSrgb);
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        m_device->CreateShaderResourceView(m_chatTex, &srvd, &m_chatSrvUnorm);
    }
    m_chatLastSeq = 0xFFFFFFFFu;

    // ShootMania Hit Indicator texture (384x384)
    td.Width = kSmHitSize;
    td.Height = kSmHitSize;
    if (SUCCEEDED(m_device->CreateTexture2D(&td, nullptr, &m_smHitTex)) && m_smHitTex) {
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        m_device->CreateShaderResourceView(m_smHitTex, &srvd, &m_smHitSrvSrgb);
        srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        m_device->CreateShaderResourceView(m_smHitTex, &srvd, &m_smHitSrvUnorm);
    }
    m_smHitPixels.assign(size_t(kSmHitSize) * size_t(kSmHitSize), 0u);

    return true;
}

void VRCockpitOverlay::ReleaseD3DResources() {
    if (m_smHitSrvUnorm) { m_smHitSrvUnorm->Release(); m_smHitSrvUnorm = nullptr; }
    if (m_smHitSrvSrgb)  { m_smHitSrvSrgb->Release();  m_smHitSrvSrgb = nullptr; }
    if (m_smHitTex)      { m_smHitTex->Release();      m_smHitTex = nullptr; }
    if (m_chatSrvUnorm)  { m_chatSrvUnorm->Release();  m_chatSrvUnorm = nullptr; }
    if (m_chatSrvSrgb)   { m_chatSrvSrgb->Release();   m_chatSrvSrgb = nullptr; }
    if (m_chatTex)       { m_chatTex->Release();       m_chatTex = nullptr; }
    m_smHitPixels.clear();
    for (int i = 0; i < kSlotCount; ++i) {
        if (m_slots[i].srvUnorm) { m_slots[i].srvUnorm->Release(); m_slots[i].srvUnorm = nullptr; }
        if (m_slots[i].srvSrgb)  { m_slots[i].srvSrgb->Release();  m_slots[i].srvSrgb = nullptr; }
        if (m_slots[i].tex)      { m_slots[i].tex->Release();      m_slots[i].tex = nullptr; }
    }
    if (m_blendReplace) { m_blendReplace->Release(); m_blendReplace = nullptr; }
    if (m_dss)          { m_dss->Release(); m_dss = nullptr; }
    if (m_rs)           { m_rs->Release(); m_rs = nullptr; }
    if (m_sampler)      { m_sampler->Release(); m_sampler = nullptr; }
    if (m_ps)           { m_ps->Release(); m_ps = nullptr; }
    if (m_vs)           { m_vs->Release(); m_vs = nullptr; }
}

void VRCockpitOverlay::ApplyRoundedCardAlphaAndUploadLocked(int slot, float bgOpacity, bool minimalStyle, bool slimBanner) {
    if (slot < 0 || slot >= kSlotCount) return;
    if (!m_dibPixels || !m_slots[slot].tex || !m_context) return;

    auto* pixels = static_cast<uint32_t*>(m_dibPixels);
    const float kRad = slimBanner ? 22.0f : 14.0f;
    const float kCenterX = static_cast<float>(kWidth) * 0.5f;
    const float kCenterY = static_cast<float>(kHeight) * 0.5f;
    const float kHalfW = (slimBanner ? (kCenterX - 24.0f) : kCenterX) - kRad;
    const float kHalfH = (slimBanner ? 64.0f : kCenterY) - kRad;
    const uint32_t bgAlpha = static_cast<uint32_t>(std::lround(232.0f * std::clamp(bgOpacity, 0.0f, 1.0f)));

    for (uint32_t y = 0; y < kHeight; ++y) {
        const float dy = std::fabs((static_cast<float>(y) + 0.5f) - kCenterY) - kHalfH;
        const bool midY = (dy <= 0.0f);
        uint32_t* row = pixels + y * kWidth;
        for (uint32_t x = 0; x < kWidth; ++x) {
            uint32_t cov = 255u;
            const float dx = std::fabs((static_cast<float>(x) + 0.5f) - kCenterX) - kHalfW;
            if (!midY || dx > 0.0f) {
                const float ox = (dx > 0.0f) ? dx : 0.0f;
                const float oy = (dy > 0.0f) ? dy : 0.0f;
                const float dist = std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(dx, dy), 0.0f) - kRad;
                const float fCov = std::clamp(0.5f - dist, 0.0f, 1.0f);
                cov = static_cast<uint32_t>(fCov * 255.0f + 0.5f);
            }
            if (cov == 0u) {
                row[x] = 0u;
                continue;
            }
            const uint32_t c = row[x];
            uint32_t r = (c >> 16) & 0xFFu;
            uint32_t g = (c >> 8) & 0xFFu;
            uint32_t b = c & 0xFFu;
            uint32_t baseA = 232u;

            if (minimalStyle) {
                if (r <= 2u && g <= 3u && b <= 4u) {
                    row[x] = 0u;
                    continue;
                }
                if (r <= 6u && g <= 8u && b <= 12u) {
                    // Text drop shadow
                    baseA = 190u;
                    r = 0u; g = 0u; b = 0u;
                } else {
                    baseA = 255u;
                }
            } else {
                // Dark background card fills scale smoothly with bgOpacity
                const bool isDarkCard = (r <= 22u && g <= 34u && b <= 50u);
                if (isDarkCard) {
                    baseA = bgAlpha;
                    if (bgAlpha == 0u) {
                        row[x] = 0u;
                        continue;
                    }
                }
            }

            const uint32_t a = (cov * baseA + 127u) / 255u;
            const uint32_t pr = (r * a + 127u) / 255u;
            const uint32_t pg = (g * a + 127u) / 255u;
            const uint32_t pb = (b * a + 127u) / 255u;
            row[x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
        }
    }

    m_context->UpdateSubresource(m_slots[slot].tex, 0, nullptr, m_dibPixels, kWidth * 4u, 0);
}

void VRCockpitOverlay::DrawRacePanelCanvasLocked(int panelId,
                                                   const VehicleTelemetry& tel,
                                                   const RaceHudData& hud,
                                                   bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                                   bool repositioning,
                                                   float bgOpacity, bool minimalStyle) {
    RECT fullRc{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    HBRUSH bgBr = CreateSolidBrush(minimalStyle ? RGB(1, 2, 3) : RGB(12, 18, 28));
    FillRect(m_dibDC, &fullRc, bgBr);
    DeleteObject(bgBr);

    auto drawCardBox = [&](const RECT& r, COLORREF fill, COLORREF bdr, int rad) {
        if (!minimalStyle) {
            DrawBox(m_dibDC, r, fill, bdr, rad);
        }
    };
    auto drawTxt = [&](HFONT font, const RECT& r, const wchar_t* txt, COLORREF col, UINT fmt) {
        DrawStrOpt(m_dibDC, font, r, txt, col, fmt, minimalStyle);
    };

    auto drawReposBanner = [&]() {
        if (!repositioning) return;
        RECT repRc{ 18, 222, 494, 247 };
        DrawBox(m_dibDC, repRc, RGB(18, 68, 46), RGB(56, 240, 148), 6);
        DrawStr(m_dibDC, m_fontSmall, repRc,
                ru ? L"Grip: перенести • Стик: размер • X: выровнять • Курок / B: готово"
                   : L"Grip: Move • Stick: Size • X: Level • Trigger / B: Done",
                RGB(215, 255, 235), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    };

    if (panelId == HUD_PANEL_SPEED) {

    COLORREF outerBorder = repositioning
        ? RGB(56, 240, 148)
        : (tel.isTurbo ? RGB(52, 212, 255) : RGB(44, 122, 182));
    if (!minimalStyle) {
        DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
                RGB(12, 18, 28), outerBorder, 28);
    } else if (repositioning) {
        DrawBox(m_dibDC, { 2, 2, static_cast<LONG>(kWidth - 2), static_cast<LONG>(kHeight - 2) },
                RGB(1, 2, 3), RGB(56, 240, 148), 26);
    }

    // 1) Top 16-segment LED RPM shift strip (y = 14..32)
    if (tel.engineRpm > m_observedMaxRpm) {
        m_observedMaxRpm = std::clamp(tel.engineRpm, 7000.0f, 16000.0f);
    }
    const float rpmNorm = tel.valid
        ? std::clamp((tel.engineRpm - 900.0f) / (std::max)(m_observedMaxRpm - 900.0f, 3000.0f), 0.0f, 1.0f)
        : 0.0f;
    const int litSegs = static_cast<int>(std::lround(rpmNorm * 16.0f));
    for (int i = 0; i < 16; ++i) {
        int x0 = 18 + i * 30;
        RECT seg{ x0, 14, x0 + 24, 32 };
        COLORREF fill = RGB(24, 34, 48);
        COLORREF bdr  = RGB(38, 52, 72);
        if (i < litSegs) {
            if (i < 8) {
                fill = RGB(40, 218, 125);
                bdr  = RGB(95, 255, 165);
            } else if (i < 12) {
                fill = RGB(245, 198, 42);
                bdr  = RGB(255, 228, 95);
            } else {
                fill = RGB(245, 70, 52);
                bdr  = RGB(255, 125, 105);
            }
        }
        DrawBox(m_dibDC, seg, fill, bdr, 5);
    }

    // 2) Speed & Perf Readout (left panel y = 42..162)
    drawCardBox({ 18, 42, 314, 162 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    wchar_t spdBuf[32] = {};
    if (tel.valid) {
        swprintf_s(spdBuf, L"%d", std::clamp(tel.displaySpeedKmh, 0, 999));
    } else {
        wcscpy_s(spdBuf, L"---");
    }
    drawTxt(m_fontSpeed, { 26, 44, 232, 134 }, spdBuf,
            tel.isTurbo ? RGB(105, 235, 255) : RGB(244, 249, 255),
            DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
    drawTxt(m_fontTitle, { 238, 66, 308, 96 }, ru ? L"КМ/Ч" : L"KM/H",
            RGB(145, 185, 215), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

    if (showPerfStats) {
        wchar_t perfBuf[64] = {};
        const wchar_t* tag = perf.reprojecting
            ? L"REPROJ"
            : (perf.dualEyeActive ? L"DUAL" : L"AER");
        const int fpsInt = static_cast<int>(std::lround((std::max)(perf.fps, 0.0f)));
        if (perf.gpuValid) {
            swprintf_s(perfBuf, L"%d FPS • C:%.1f G:%.1f • %ls",
                       fpsInt, (std::max)(perf.cpuMs, 0.0f), (std::max)(perf.gpuMs, 0.0f), tag);
        } else {
            swprintf_s(perfBuf, L"%d FPS • %.1f ms • %ls",
                       fpsInt, (std::max)(perf.frameMs, 0.0f), tag);
        }
        const float targetFps = (perf.targetMs > 1.0f) ? (1000.0f / perf.targetMs) : 90.0f;
        COLORREF perfCol = perf.reprojecting
            ? RGB(255, 110, 90)
            : ((perf.fps >= targetFps * 0.90f) ? RGB(95, 238, 165)
                                               : ((perf.fps >= 45.0f) ? RGB(248, 206, 75) : RGB(255, 105, 95)));
        drawTxt(m_fontSmall, { 28, 132, 310, 156 }, perfBuf,
                perfCol, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    } else if (tel.carModelName[0] != '\0') {
        std::wstring mW(tel.carModelName, tel.carModelName + strlen(tel.carModelName));
        drawTxt(m_fontSmall, { 30, 132, 304, 156 }, mW.c_str(),
                RGB(115, 165, 205), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    }

    // 3) Gear & RPM Box (right panel y = 42..162)
    drawCardBox({ 324, 42, 494, 162 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    wchar_t gearBuf[16] = {};
    COLORREF gearCol = RGB(230, 244, 255);
    if (!tel.valid) {
        wcscpy_s(gearBuf, L"-");
        gearCol = RGB(120, 145, 170);
    } else if (tel.engineGear <= 0) {
        wcscpy_s(gearBuf, (tel.speedMs < -0.5f) ? L"R" : L"N");
        gearCol = (tel.speedMs < -0.5f) ? RGB(255, 155, 65) : RGB(150, 175, 205);
    } else {
        swprintf_s(gearBuf, L"%d", tel.engineGear);
        gearCol = (rpmNorm > 0.88f) ? RGB(255, 100, 82) : RGB(125, 224, 255);
    }
    drawTxt(m_fontGear, { 326, 44, 492, 126 }, gearBuf, gearCol,
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    wchar_t rpmBuf[32] = {};
    swprintf_s(rpmBuf, L"%d RPM", tel.valid ? static_cast<int>(std::lround(tel.engineRpm)) : 0);
    drawTxt(m_fontSmall, { 330, 130, 488, 156 }, rpmBuf,
            RGB(155, 185, 215), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    // 4) Bottom Strip: Steer bar, Gas/Brake bars, and Status Pills
    // Steer bar (y = 170..182)
    DrawBox(m_dibDC, { 18, 170, 494, 182 }, RGB(16, 24, 36), RGB(40, 58, 84), 4);
    const int midX = (18 + 494) / 2;
    if (tel.valid && std::fabs(tel.inputSteer) > 0.02f) {
        // ManiaPlanet InputSteer: -1 = left, +1 = right
        const int halfSpan = (494 - 18) / 2 - 4;
        const int dx = static_cast<int>(std::lround(std::clamp(tel.inputSteer, -1.0f, 1.0f) * static_cast<float>(halfSpan)));
        RECT stFill{ (dx < 0) ? (midX + dx) : midX, 172, (dx < 0) ? midX : (midX + dx), 180 };
        if (stFill.right > stFill.left) {
            DrawBox(m_dibDC, stFill, RGB(52, 205, 255), RGB(110, 232, 255), 3);
        }
    }
    DrawBox(m_dibDC, { midX - 2, 169, midX + 2, 183 }, RGB(220, 238, 255), RGB(220, 238, 255), 1);

    // Gas / Brake + Pills (y = 190..216 when repositioning, else 192..234)
    const int rowBot = repositioning ? 216 : 234;
    {
        RECT gasBg{ 18, 190, 146, (rowBot + 190) / 2 - 1 };
        RECT brkBg{ 18, (rowBot + 190) / 2 + 2, 146, rowBot };
        DrawBox(m_dibDC, gasBg, RGB(18, 28, 38), RGB(40, 62, 76), 4);
        DrawBox(m_dibDC, brkBg, RGB(28, 18, 24), RGB(76, 40, 48), 4);
        if (tel.valid && tel.inputGas > 0.02f) {
            int w = static_cast<int>(std::lround(static_cast<float>(gasBg.right - gasBg.left - 4) * tel.inputGas));
            if (w > 2) DrawBox(m_dibDC, { gasBg.left + 2, gasBg.top + 2, gasBg.left + 2 + w, gasBg.bottom - 2 },
                               RGB(48, 214, 118), RGB(92, 248, 158), 3);
        }
        if (tel.valid && tel.isBraking) {
            DrawBox(m_dibDC, { brkBg.left + 2, brkBg.top + 2, brkBg.right - 2, brkBg.bottom - 2 },
                    RGB(238, 62, 62), RGB(255, 118, 118), 3);
        }
    }

    auto drawPill = [&](int x0, int x1, const wchar_t* txt, bool active, COLORREF fillOn, COLORREF bdrOn) {
        RECT pr{ x0, 190, x1, rowBot };
        DrawBox(m_dibDC, pr, active ? fillOn : RGB(20, 29, 42), active ? bdrOn : RGB(42, 58, 78), 6);
        DrawStr(m_dibDC, m_fontSmall, pr, txt, active ? RGB(248, 252, 255) : RGB(92, 112, 136),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    };
    const bool driftOn = tel.valid && (tel.isSliding || tel.wheelsSkidding >= 2);
    const bool turboOn = tel.valid && tel.isTurbo;
    const bool airOn   = tel.valid && (tel.wheelsContact == 0);
    const bool offOn   = tel.valid && tel.offRoadSurface && (tel.wheelsContact > 0);
    drawPill(156, 236, L"DRIFT", driftOn, RGB(196, 108, 24),  RGB(255, 168, 62));
    drawPill(242, 322, L"TURBO", turboOn, RGB(24, 136, 188),  RGB(85, 224, 255));
    drawPill(328, 408, L"AIR",   airOn,   RGB(88, 92, 198),   RGB(150, 156, 255));
    drawPill(414, 494, L"OFFRD", offOn,   RGB(132, 86, 44),   RGB(205, 148, 88));

    drawReposBanner();
    ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_SPEED, bgOpacity, minimalStyle, false);
    return;
    }

    const ULONGLONG nowMs = GetTickCount64();
    const COLORREF frameBdr = repositioning ? RGB(56, 240, 148) : RGB(44, 122, 182);
    if (!minimalStyle && panelId != HUD_PANEL_SPLIT_BAR) {
        DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
                RGB(12, 18, 28), frameBdr, 28);
    } else if (minimalStyle && repositioning && panelId != HUD_PANEL_SPLIT_BAR) {
        DrawBox(m_dibDC, { 2, 2, static_cast<LONG>(kWidth - 2), static_cast<LONG>(kHeight - 2) },
                RGB(1, 2, 3), RGB(56, 240, 148), 26);
    }

    auto drawHeader = [&](const wchar_t* title, const wchar_t* badgeText, COLORREF badgeFill, COLORREF badgeBdr, COLORREF badgeFg) {
        if (!minimalStyle) {
            DrawBox(m_dibDC, { 14, 12, static_cast<LONG>(kWidth - 14), 44 }, RGB(20, 32, 48), RGB(40, 68, 98), 8);
            DrawStr(m_dibDC, m_fontTitle, { 26, 12, 336, 44 }, title, RGB(145, 224, 255),
                    DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            DrawBox(m_dibDC, { 344, 16, static_cast<LONG>(kWidth - 20), 40 }, badgeFill, badgeBdr, 6);
            DrawStr(m_dibDC, m_fontSmall, { 346, 16, static_cast<LONG>(kWidth - 22), 40 }, badgeText, badgeFg,
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        } else {
            drawTxt(m_fontSmall, { 22, 14, 336, 40 }, title, RGB(145, 224, 255),
                    DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            drawTxt(m_fontSmall, { 340, 14, static_cast<LONG>(kWidth - 20), 40 }, badgeText, badgeFg,
                    DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
        }
    };

    if (panelId == HUD_PANEL_TIMER) {
        const bool isCountdown = hud.valid && (hud.raceState == 0) && (hud.curRaceTimeMs < 0);
        const bool isGoFlash   = hud.valid && (hud.raceState == 1) && (hud.curRaceTimeMs >= 0 && hud.curRaceTimeMs < 950);
        const bool isFinished  = hud.valid && (hud.raceState >= 2);

        wchar_t badgeBuf[32] = {};
        COLORREF bFill = RGB(24, 48, 72), bBdr = RGB(62, 168, 228), bFg = RGB(195, 238, 255);
        if (!hud.valid) {
            wcscpy_s(badgeBuf, ru ? L"ОЖИДАНИЕ" : L"STANDBY");
            bFill = RGB(30, 36, 46); bBdr = RGB(68, 82, 102); bFg = RGB(150, 165, 185);
        } else if (isCountdown) {
            wcscpy_s(badgeBuf, ru ? L"ОТСЧЁТ" : L"COUNTDOWN");
            bFill = RGB(92, 56, 18); bBdr = RGB(245, 178, 52); bFg = RGB(255, 230, 150);
        } else if (isFinished) {
            wcscpy_s(badgeBuf, ru ? L"ФИНИШ" : L"FINISHED");
            bFill = RGB(18, 76, 44); bBdr = RGB(56, 240, 148); bFg = RGB(195, 255, 220);
        } else if (hud.isLapRace) {
            swprintf_s(badgeBuf, ru ? L"КРУГ %d / %d" : L"LAP %d / %d", hud.curLap, hud.totalLaps);
        } else {
            wcscpy_s(badgeBuf, ru ? L"ЗАЕЗД" : L"RACING");
        }
        drawHeader(ru ? L"ТАЙМЕР ЗАЕЗДА" : L"RACE TIMER", badgeBuf, bFill, bBdr, bFg);

        const int heroBot = 162;
        drawCardBox({ 18, 52, static_cast<LONG>(kWidth - 18), heroBot }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        if (isCountdown) {
            const int secLeft = (std::max)(1, (-hud.curRaceTimeMs + 999) / 1000);
            wchar_t cdBuf[16] = {};
            swprintf_s(cdBuf, L"%d", secLeft);
            COLORREF cdCol = (secLeft == 1) ? RGB(255, 105, 82) : RGB(255, 210, 68);
            drawTxt(m_fontSpeed, { 24, 54, static_cast<LONG>(kWidth - 24), 132 }, cdBuf, cdCol,
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            drawTxt(m_fontSmall, { 24, 132, static_cast<LONG>(kWidth - 24), 156 },
                    ru ? L"ПРИГОТОВЬТЕСЬ К СТАРТУ" : L"GET READY",
                    RGB(240, 215, 150), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        } else if (isGoFlash) {
            drawTxt(m_fontSpeed, { 24, 54, static_cast<LONG>(kWidth - 24), 132 }, L"GO!",
                    RGB(75, 245, 145), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            wchar_t tBuf[32] = {};
            FormatRaceTimeW(hud.curRaceTimeMs, tBuf, 32);
            drawTxt(m_fontSmall, { 24, 132, static_cast<LONG>(kWidth - 24), 156 }, tBuf,
                    RGB(175, 250, 210), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        } else {
            wchar_t tBuf[32] = {};
            FormatRaceTimeW(hud.valid ? hud.curRaceTimeMs : -1, tBuf, 32);
            drawTxt(m_fontChrono, { 24, 58, static_cast<LONG>(kWidth - 24), 130 }, tBuf,
                    isFinished ? RGB(85, 248, 158) : RGB(244, 249, 255),
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);

            wchar_t subBuf[64] = {};
            COLORREF subCol = RGB(135, 175, 210);
            if (hud.valid && hud.isLapRace && hud.curLap > 1 && hud.curLapTimeMs >= 0) {
                wchar_t lapBuf[32] = {};
                FormatRaceTimeW(hud.curLapTimeMs, lapBuf, 32);
                swprintf_s(subBuf, ru ? L"ТЕКУЩИЙ КРУГ: %s" : L"CURRENT LAP: %s", lapBuf);
                subCol = RGB(95, 224, 255);
            } else if (hud.valid && hud.bestRaceTimeMs > 0) {
                wchar_t pbBuf[32] = {};
                FormatRaceTimeW(hud.bestRaceTimeMs, pbBuf, 32);
                swprintf_s(subBuf, ru ? L"ЛИЧНЫЙ РЕКОРД: %s" : L"PERSONAL BEST: %s", pbBuf);
                subCol = RGB(125, 215, 255);
            } else {
                wcscpy_s(subBuf, ru ? L"РЕКОРД ТРАССЫ: --:--.--" : L"PERSONAL BEST: --:--.--");
            }
            drawTxt(m_fontSmall, { 24, 132, static_cast<LONG>(kWidth - 24), 156 }, subBuf,
                    subCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }

        const int botY0 = 170;
        const int botY1 = repositioning ? 214 : 238;
        const int colW = 152;
        for (int i = 0; i < 3; ++i) {
            const int x0 = 18 + i * (colW + 10);
            RECT r{ x0, botY0, x0 + colW, botY1 };
            drawCardBox(r, RGB(17, 26, 40), RGB(34, 54, 80), 8);
            wchar_t lbl[24] = {};
            wchar_t val[32] = {};
            COLORREF valCol = RGB(230, 242, 255);
            if (i == 0) {
                wcscpy_s(lbl, ru ? L"КРУГ" : L"LAP");
                if (!hud.valid) wcscpy_s(val, L"-");
                else if (hud.isLapRace) swprintf_s(val, L"%d / %d", hud.curLap, hud.totalLaps);
                else wcscpy_s(val, ru ? L"1 / 1" : L"SPRINT");
            } else if (i == 1) {
                wcscpy_s(lbl, ru ? L"РЕКОРД" : L"BEST");
                FormatRaceTimeW(hud.valid ? hud.bestRaceTimeMs : -1, val, 32);
                valCol = (hud.bestRaceTimeMs > 0) ? RGB(95, 224, 255) : RGB(130, 150, 175);
            } else {
                wcscpy_s(lbl, ru ? L"РЕСПАВН" : L"RESPAWN");
                swprintf_s(val, L"%d", hud.valid ? hud.nbRespawns : 0);
                valCol = (hud.valid && hud.nbRespawns > 0) ? RGB(255, 185, 85) : RGB(150, 225, 175);
            }
            const int mid = (botY0 + botY1) / 2;
            drawTxt(m_fontSmall, { r.left + 6, botY0 + 2, r.right - 6, mid }, lbl,
                    RGB(125, 158, 192), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            drawTxt(m_fontRow, { r.left + 6, mid - 2, r.right - 6, botY1 - 2 }, val,
                    valCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }

        drawReposBanner();
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_TIMER, bgOpacity, minimalStyle, false);
        return;
    }

    if (panelId == HUD_PANEL_CHECKPOINTS) {
        const bool flashActive = hud.valid && (hud.lastCpCrossMs != 0) && ((nowMs - hud.lastCpCrossMs) < 3000ULL);
        const bool faster = hud.hasSplitDelta && (hud.lastCpDeltaMs <= 0);

        wchar_t badgeBuf[32] = {};
        COLORREF bFill = RGB(24, 48, 72), bBdr = RGB(62, 168, 228), bFg = RGB(195, 238, 255);
        if (flashActive) {
            wcscpy_s(badgeBuf, ru ? L"НОВЫЙ СПЛИТ" : L"SPLIT");
            if (hud.hasSplitDelta) {
                bFill = faster ? RGB(14, 74, 88) : RGB(96, 26, 32);
                bBdr  = faster ? RGB(56, 232, 255) : RGB(255, 88, 88);
                bFg   = faster ? RGB(195, 252, 255) : RGB(255, 200, 200);
            }
        } else if (hud.valid && hud.totalCheckpoints > 0) {
            const int pct = std::clamp((hud.curCpIndex * 100) / hud.totalCheckpoints, 0, 100);
            swprintf_s(badgeBuf, L"%d%%", pct);
        } else {
            wcscpy_s(badgeBuf, L"CP");
        }
        drawHeader(ru ? L"ЧЕКПОИНТЫ И СПЛИТ" : L"CHECKPOINTS & SPLIT", badgeBuf, bFill, bBdr, bFg);

        // Left: CP Counter
        drawCardBox({ 18, 52, 240, 158 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        wchar_t cpBuf[32] = {};
        if (!hud.valid) {
            wcscpy_s(cpBuf, L"-- / --");
        } else if (hud.totalCheckpoints > 0) {
            swprintf_s(cpBuf, L"%d / %d", hud.curCpIndex, hud.totalCheckpoints);
        } else {
            swprintf_s(cpBuf, L"%d / --", hud.curCpIndex);
        }
        drawTxt(m_fontSmall, { 24, 56, 234, 78 },
                ru ? L"ПРОЙДЕНО CP" : L"CHECKPOINT", RGB(135, 175, 210),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        drawTxt(m_fontChrono, { 24, 76, 234, 152 }, cpBuf, RGB(244, 249, 255),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        // Right: Split Delta & Last CP Time
        COLORREF splitFill = RGB(17, 26, 40);
        COLORREF splitBdr  = RGB(34, 54, 80);
        if (flashActive && hud.hasSplitDelta) {
            splitFill = faster ? RGB(16, 48, 62) : RGB(56, 20, 26);
            splitBdr  = faster ? RGB(56, 232, 255) : RGB(255, 88, 88);
        }
        if (!minimalStyle || (flashActive && hud.hasSplitDelta)) {
            DrawBox(m_dibDC, { 250, 52, static_cast<LONG>(kWidth - 18), 158 }, splitFill, splitBdr, 12);
        }

        wchar_t deltaBuf[32] = {};
        COLORREF deltaCol = RGB(145, 170, 195);
        if (hud.valid && hud.hasSplitDelta) {
            FormatSplitDeltaW(hud.lastCpDeltaMs, deltaBuf, 32);
            deltaCol = faster ? RGB(68, 242, 255) : RGB(255, 102, 102);
        } else {
            wcscpy_s(deltaBuf, L"--.--");
        }
        drawTxt(m_fontSmall, { 256, 56, static_cast<LONG>(kWidth - 24), 78 },
                ru ? L"РАЗНИЦА С PB" : L"SPLIT DELTA", RGB(135, 175, 210),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        drawTxt(m_fontChrono, { 256, 74, static_cast<LONG>(kWidth - 24), 132 }, deltaBuf, deltaCol,
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        wchar_t cpTimeBuf[48] = {};
        if (hud.valid && hud.lastCpTimeMs >= 0) {
            wchar_t tStr[32] = {};
            FormatRaceTimeW(hud.lastCpTimeMs, tStr, 32);
            swprintf_s(cpTimeBuf, L"CP: %s", tStr);
        } else {
            wcscpy_s(cpTimeBuf, L"CP: --:--.--");
        }
        drawTxt(m_fontSmall, { 256, 132, static_cast<LONG>(kWidth - 24), 154 }, cpTimeBuf,
                RGB(185, 212, 238), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        // Progress Bar (y = 168..212 or 168..236)
        const int barY0 = 168;
        const int barY1 = repositioning ? 212 : 236;
        drawCardBox({ 18, barY0, static_cast<LONG>(kWidth - 18), barY1 }, RGB(17, 26, 40), RGB(34, 54, 80), 8);
        if (hud.valid && hud.totalCheckpoints > 0) {
            const int segs = (std::min)(hud.totalCheckpoints, 20);
            const int availW = static_cast<int>(kWidth) - 52;
            const int gap = 4;
            const int segW = (std::max)(6, (availW - (segs - 1) * gap) / segs);
            const int startX = 26 + (availW - (segs * segW + (segs - 1) * gap)) / 2;
            const int filled = std::clamp(
                (hud.curCpIndex * segs + hud.totalCheckpoints / 2) / hud.totalCheckpoints,
                (hud.curCpIndex > 0) ? 1 : 0, segs);
            for (int s = 0; s < segs; ++s) {
                const int sx0 = startX + s * (segW + gap);
                RECT sr{ sx0, barY0 + 9, sx0 + segW, barY1 - 9 };
                const bool on = (s < filled);
                DrawBox(m_dibDC, sr,
                        on ? RGB(42, 208, 138) : RGB(28, 40, 58),
                        on ? RGB(95, 252, 182) : RGB(46, 66, 92), 4);
            }
        } else {
            drawTxt(m_fontSmall, { 24, barY0, static_cast<LONG>(kWidth - 24), barY1 },
                    ru ? L"ОЖИДАНИЕ ЧЕКПОИНТА..." : L"AWAITING CHECKPOINT...",
                    RGB(120, 150, 182), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }

        drawReposBanner();
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_CHECKPOINTS, bgOpacity, minimalStyle, false);
        return;
    }

    // HUD_PANEL_RANK: Rank, Personal Best, Prev Race & Medal Targets
    if (panelId == HUD_PANEL_RANK) {
        const bool isOnline = hud.valid && (hud.playerCount > 1);
        drawHeader(ru ? L"МЕСТО И МЕДАЛИ" : L"RANK & MEDALS",
                   isOnline ? (ru ? L"ОНЛАЙН" : L"ONLINE") : (ru ? L"СОЛО" : L"SOLO"),
                   RGB(24, 48, 72), RGB(62, 168, 228), RGB(195, 238, 255));

        // Left: Live Position
        drawCardBox({ 18, 52, 198, 162 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        drawTxt(m_fontSmall, { 24, 56, 192, 76 },
                ru ? L"ПОЗИЦИЯ" : L"POSITION", RGB(135, 175, 210),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        wchar_t rankBuf[24] = {};
        COLORREF rankCol = RGB(230, 242, 255);
        if (hud.valid && hud.rank > 0) {
            swprintf_s(rankBuf, L"#%d", hud.rank);
            if (hud.rank == 1) rankCol = RGB(255, 214, 72);
            else if (hud.rank <= 3) rankCol = RGB(125, 232, 255);
        } else {
            wcscpy_s(rankBuf, L"--");
            rankCol = RGB(125, 148, 176);
        }
        drawTxt(m_fontGear, { 24, 74, 192, 134 }, rankBuf, rankCol,
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        wchar_t cntBuf[32] = {};
        if (hud.valid && hud.playerCount > 0) {
            swprintf_s(cntBuf, ru ? L"ИЗ %d" : L"OF %d", hud.playerCount);
        } else {
            wcscpy_s(cntBuf, L"---");
        }
        drawTxt(m_fontSmall, { 24, 134, 192, 156 }, cntBuf, RGB(145, 180, 212),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        // Right: Best PB & Prev Race
        drawCardBox({ 208, 52, static_cast<LONG>(kWidth - 18), 162 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        wchar_t pbStr[32] = {}, prevStr[32] = {};
        FormatRaceTimeW(hud.valid ? hud.bestRaceTimeMs : -1, pbStr, 32);
        FormatRaceTimeW(hud.valid ? hud.prevRaceTimeMs : -1, prevStr, 32);

        drawTxt(m_fontSmall, { 222, 62, 340, 86 },
                ru ? L"ЛУЧШЕЕ (PB):" : L"BEST (PB):", RGB(135, 175, 210),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        drawTxt(m_fontMed, { 222, 82, static_cast<LONG>(kWidth - 28), 114 }, pbStr,
                (hud.bestRaceTimeMs > 0) ? RGB(95, 232, 255) : RGB(135, 155, 180),
                DT_SINGLELINE | DT_RIGHT | DT_VCENTER);

        if (!minimalStyle) {
            DrawBox(m_dibDC, { 222, 118, static_cast<LONG>(kWidth - 28), 119 }, RGB(36, 54, 78), RGB(36, 54, 78), 0);
        }

        drawTxt(m_fontSmall, { 222, 126, 340, 154 },
                ru ? L"ПРОШЛЫЙ:" : L"PREVIOUS:", RGB(135, 175, 210),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        drawTxt(m_fontTitle, { 340, 126, static_cast<LONG>(kWidth - 28), 154 }, prevStr,
                RGB(210, 226, 244), DT_SINGLELINE | DT_RIGHT | DT_VCENTER);

        // Bottom 4 Medal Pills (y = 170..214 or 170..236)
        const int medY0 = 170;
        const int medY1 = repositioning ? 214 : 236;
        struct MedalDef { const wchar_t* tag; int32_t targetMs; COLORREF fillOn; COLORREF bdrOn; COLORREF fgOn; };
        const MedalDef medals[4] = {
            { ru ? L"АВТОР"  : L"AUTHOR", hud.authorTimeMs, RGB(18, 86, 52),  RGB(65, 245, 152), RGB(195, 255, 222) },
            { ru ? L"ЗОЛОТО" : L"GOLD",   hud.goldTimeMs,   RGB(108, 82, 18), RGB(255, 210, 62), RGB(255, 244, 188) },
            { ru ? L"СЕРЕБ." : L"SILVER", hud.silverTimeMs, RGB(58, 72, 88),  RGB(185, 208, 230),RGB(235, 246, 255) },
            { ru ? L"БРОНЗА" : L"BRONZE", hud.bronzeTimeMs, RGB(88, 52, 28),  RGB(214, 138, 82), RGB(255, 222, 195) },
        };
        const int medW = 113;
        const int medMid = (medY0 + medY1) / 2;
        for (int i = 0; i < 4; ++i) {
            const int mx0 = 18 + i * (medW + 10);
            RECT mr{ mx0, medY0, mx0 + medW, medY1 };
            const bool unlocked = hud.valid && (hud.bestRaceTimeMs > 0) &&
                                  (medals[i].targetMs > 0) && (hud.bestRaceTimeMs <= medals[i].targetMs);
            if (!minimalStyle || unlocked) {
                DrawBox(m_dibDC, mr,
                        unlocked ? medals[i].fillOn : RGB(17, 26, 40),
                        unlocked ? medals[i].bdrOn  : RGB(38, 56, 78), 8);
            }
            drawTxt(m_fontSmall, { mr.left + 4, medY0 + 2, mr.right - 4, medMid }, medals[i].tag,
                    unlocked ? medals[i].fgOn : RGB(120, 148, 178),
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            wchar_t mtStr[24] = {};
            FormatRaceTimeW((hud.valid && medals[i].targetMs > 0) ? medals[i].targetMs : -1, mtStr, 24);
            drawTxt(m_fontSmall, { mr.left + 4, medMid - 2, mr.right - 4, medY1 - 2 }, mtStr,
                    unlocked ? RGB(248, 252, 255) : RGB(155, 178, 204),
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }

        drawReposBanner();
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_RANK, bgOpacity, minimalStyle, false);
        return;
    }

    if (panelId == HUD_PANEL_WHEELS) {
        const wchar_t* surfW = tel.valid ? GetSurfaceNameW(tel.primarySurfaceMat, ru) : (ru ? L"ОЖИДАНИЕ" : L"STANDBY");
        const bool airborne = tel.valid && (tel.wheelsContact == 0);
        const bool skidding = tel.valid && (tel.wheelsSkidding > 0 || tel.maxWheelSlip > 0.25f);
        drawHeader(ru ? L"КОЛЁСА И СЦЕПЛЕНИЕ" : L"WHEELS & GRIP", surfW,
                   airborne ? RGB(64, 68, 138) : (skidding ? RGB(132, 68, 20) : RGB(20, 62, 48)),
                   airborne ? RGB(145, 152, 255) : (skidding ? RGB(255, 168, 62) : RGB(62, 224, 145)),
                   RGB(235, 248, 255));

        // Left: Top-down chassis + 4 tires (FL, FR, RL, RR)
        drawCardBox({ 18, 52, 254, 184 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        DrawBox(m_dibDC, { 112, 66, 160, 170 }, RGB(26, 40, 58), RGB(54, 84, 118), 10);
        const wchar_t* posLbl[4] = {
            ru ? L"ЛП" : L"FL", ru ? L"ПП" : L"FR",
            ru ? L"ЛЗ" : L"RL", ru ? L"ПЗ" : L"RR"
        };
        const RECT tireRc[4] = {
            { 34, 60, 102, 112 }, { 170, 60, 238, 112 },
            { 34, 124, 102, 176 }, { 170, 124, 238, 176 }
        };
        for (int wi = 0; wi < 4; ++wi) {
            const WheelTelemetry& w = tel.wheels[wi];
            COLORREF tFill = RGB(22, 30, 42);
            COLORREF tBdr  = RGB(68, 86, 112);
            COLORREF tFg   = RGB(130, 152, 176);
            wchar_t stateStr[16] = {};
            if (!tel.valid || !w.contact) {
                wcscpy_s(stateStr, L"AIR");
            } else if (w.slipCoef > 0.45f || w.skidding) {
                tFill = RGB(148, 28, 32);
                tBdr  = RGB(255, 92, 85);
                tFg   = RGB(255, 228, 228);
                swprintf_s(stateStr, L"%.0f%%", (std::min)(99.0f, w.slipCoef * 100.0f));
            } else if (w.slipCoef > 0.08f) {
                tFill = RGB(154, 96, 18);
                tBdr  = RGB(255, 198, 62);
                tFg   = RGB(255, 242, 200);
                swprintf_s(stateStr, L"%.0f%%", w.slipCoef * 100.0f);
            } else {
                tFill = RGB(18, 112, 64);
                tBdr  = RGB(65, 240, 148);
                tFg   = RGB(215, 255, 232);
                wcscpy_s(stateStr, L"OK");
            }
            DrawBox(m_dibDC, tireRc[wi], tFill, tBdr, 8);
            DrawStr(m_dibDC, m_fontSmall, { tireRc[wi].left + 4, tireRc[wi].top + 2, tireRc[wi].right - 4, tireRc[wi].top + 24 },
                    posLbl[wi], tFg, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            DrawStr(m_dibDC, m_fontSmall, { tireRc[wi].left + 4, tireRc[wi].top + 22, tireRc[wi].right - 4, tireRc[wi].bottom - 2 },
                    stateStr, RGB(248, 252, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }

        // Right: Surface & Contact Summary
        drawCardBox({ 264, 52, static_cast<LONG>(kWidth - 18), 184 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        wchar_t contactBuf[32] = {};
        swprintf_s(contactBuf, ru ? L"КОНТАКТ: %d / 4" : L"CONTACT: %d / 4", tel.valid ? tel.wheelsContact : 0);
        drawTxt(m_fontSmall, { 276, 62, static_cast<LONG>(kWidth - 28), 86 }, contactBuf,
                RGB(145, 185, 218), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        drawTxt(m_fontTitle, { 274, 88, static_cast<LONG>(kWidth - 26), 124 }, surfW,
                RGB(242, 249, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        wchar_t slipBuf[32] = {};
        const int slipPct = tel.valid ? std::clamp(static_cast<int>(std::lround(tel.maxWheelSlip * 100.0f)), 0, 100) : 0;
        swprintf_s(slipBuf, ru ? L"ПРОБУКСОВКА: %d%%" : L"PEAK SLIP: %d%%", slipPct);
        COLORREF slipCol = (slipPct > 45) ? RGB(255, 105, 95)
                         : ((slipPct > 12) ? RGB(255, 206, 72) : RGB(88, 238, 156));
        drawTxt(m_fontSmall, { 276, 134, static_cast<LONG>(kWidth - 28), 166 }, slipBuf,
                slipCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        // Bottom slip gauge (y = 192..214 or 192..234)
        const int gY1 = repositioning ? 214 : 234;
        DrawBox(m_dibDC, { 18, 192, static_cast<LONG>(kWidth - 18), gY1 }, RGB(16, 24, 36), RGB(40, 58, 84), 6);
        const float slipFrac = std::clamp(tel.valid ? tel.maxWheelSlip : 0.0f, 0.0f, 1.0f);
        const int gw = static_cast<int>(std::lround(static_cast<float>(kWidth - 40) * slipFrac));
        if (gw > 4) {
            COLORREF gFill = (slipFrac > 0.45f) ? RGB(238, 62, 62)
                           : ((slipFrac > 0.12f) ? RGB(238, 178, 42) : RGB(48, 214, 128));
            DrawBox(m_dibDC, { 20, 195, 20 + gw, gY1 - 3 }, gFill, RGB(240, 248, 255), 4);
        }

        drawReposBanner();
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_WHEELS, bgOpacity, minimalStyle, false);
        return;
    }

    if (panelId == HUD_PANEL_COMPASS) {
        const bool preview = repositioning || !hud.valid || !hud.hasCompassTarget;
        const bool toFin = preview ? false : hud.compassTargetIsFinish;
        drawHeader(ru ? L"КОМПАС ТРАССЫ" : L"WAYPOINT COMPASS",
                   toFin ? (ru ? L"ФИНИШ" : L"FINISH") : (ru ? L"СЛЕД. CP" : L"NEXT CP"),
                   toFin ? RGB(18, 76, 44) : RGB(24, 48, 72),
                   toFin ? RGB(56, 240, 148) : RGB(62, 168, 228),
                   RGB(220, 248, 255));

        const int dialY0 = 54;
        const int dialY1 = repositioning ? 214 : 236;
        drawCardBox({ 18, dialY0, 228, dialY1 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        const int cx = 123;
        const int cy = (dialY0 + dialY1) / 2;
        const int rad = repositioning ? 68 : 76;

        HGDIOBJ oldPen = SelectObject(m_dibDC, GetStockObject(DC_PEN));
        HGDIOBJ oldBr  = SelectObject(m_dibDC, GetStockObject(DC_BRUSH));
        SetDCPenColor(m_dibDC, toFin ? RGB(56, 240, 148) : RGB(62, 168, 228));
        SetDCBrushColor(m_dibDC, minimalStyle ? RGB(10, 16, 24) : RGB(14, 22, 34));
        Ellipse(m_dibDC, cx - rad, cy - rad, cx + rad, cy + rad);

        const float ang = preview ? 0.38f : hud.compassBearingRad;
        const float fx = std::sin(ang);
        const float fy = -std::cos(ang);
        const float rx = std::cos(ang);
        const float ry = std::sin(ang);
        const float tipL = static_cast<float>(rad - 14);
        const float backL = static_cast<float>(rad) * 0.44f;
        const float wingW = static_cast<float>(rad) * 0.38f;
        POINT tri[3] = {
            { cx + static_cast<LONG>(std::lround(fx * tipL)),
              cy + static_cast<LONG>(std::lround(fy * tipL)) },
            { cx + static_cast<LONG>(std::lround(-fx * backL - rx * wingW)),
              cy + static_cast<LONG>(std::lround(-fy * backL - ry * wingW)) },
            { cx + static_cast<LONG>(std::lround(-fx * backL + rx * wingW)),
              cy + static_cast<LONG>(std::lround(-fy * backL + ry * wingW)) }
        };
        SetDCPenColor(m_dibDC, RGB(240, 250, 255));
        SetDCBrushColor(m_dibDC, toFin ? RGB(56, 240, 148) : RGB(68, 216, 255));
        Polygon(m_dibDC, tri, 3);
        SelectObject(m_dibDC, oldBr);
        SelectObject(m_dibDC, oldPen);

        drawCardBox({ 238, dialY0, static_cast<LONG>(kWidth - 18), dialY1 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        wchar_t tgtBuf[40] = {};
        if (preview) {
            wcscpy_s(tgtBuf, ru ? L"CP 1 (ПРЕДПРОСМ.)" : L"CP 1 (PREVIEW)");
        } else if (toFin) {
            wcscpy_s(tgtBuf, ru ? L"ДО ФИНИША" : L"TO FINISH");
        } else if (hud.totalCheckpoints > 0) {
            swprintf_s(tgtBuf, ru ? L"ЧЕКПОИНТ %d / %d" : L"CHECKPOINT %d / %d",
                       (std::min)(hud.curCpIndex + 1, hud.totalCheckpoints), hud.totalCheckpoints);
        } else {
            wcscpy_s(tgtBuf, ru ? L"ЧЕКПОИНТ" : L"CHECKPOINT");
        }
        drawTxt(m_fontSmall, { 248, dialY0 + 8, static_cast<LONG>(kWidth - 28), dialY0 + 34 },
                tgtBuf, RGB(145, 185, 218), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        const float distM = preview ? 148.0f : (std::max)(0.0f, hud.compassDistMeters);
        wchar_t distBuf[32] = {};
        if (distM >= 1000.0f) {
            swprintf_s(distBuf, ru ? L"%.2f км" : L"%.2f km", distM / 1000.0f);
        } else {
            swprintf_s(distBuf, ru ? L"%d м" : L"%d m", static_cast<int>(std::lround(distM)));
        }
        drawTxt(m_fontChrono, { 248, dialY0 + 34, static_cast<LONG>(kWidth - 28), dialY0 + 114 },
                distBuf, toFin ? RGB(95, 248, 165) : RGB(244, 249, 255),
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        const float dY = preview ? 8.0f : hud.compassDeltaY;
        wchar_t elevBuf[32] = {};
        COLORREF elevCol = RGB(115, 232, 168);
        if (dY > 2.5f) {
            swprintf_s(elevBuf, ru ? L"▲ +%d м ВЫШЕ" : L"▲ +%d m UP", static_cast<int>(std::lround(dY)));
            elevCol = RGB(255, 206, 78);
        } else if (dY < -2.5f) {
            swprintf_s(elevBuf, ru ? L"▼ %d м НИЖЕ" : L"▼ %d m DOWN", static_cast<int>(std::lround(dY)));
            elevCol = RGB(85, 224, 255);
        } else {
            wcscpy_s(elevBuf, ru ? L"• НА ОДНОМ УРОВНЕ" : L"• SAME LEVEL");
        }
        drawTxt(m_fontTitle, { 248, dialY1 - 48, static_cast<LONG>(kWidth - 28), dialY1 - 12 },
                elevBuf, elevCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        drawReposBanner();
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_COMPASS, bgOpacity, minimalStyle, false);
        return;
    }

    // HUD_PANEL_SPLIT_BAR (6): Slim Pop-up Pill centered in [y=64..192, x=24..488]
    {
        const bool preview = repositioning || !hud.valid;
        const bool hasDelta = preview || hud.hasSplitDelta;
        const int32_t dMs = preview ? -380 : hud.lastCpDeltaMs;
        const bool faster = (dMs <= 0);
        COLORREF pillFill = hasDelta ? (faster ? RGB(14, 52, 68) : RGB(68, 22, 28)) : RGB(18, 28, 42);
        COLORREF pillBdr  = repositioning ? RGB(56, 240, 148)
                                          : (hasDelta ? (faster ? RGB(68, 242, 255) : RGB(255, 98, 92)) : RGB(62, 168, 228));
        if (!minimalStyle) {
            DrawBox(m_dibDC, { 26, 66, static_cast<LONG>(kWidth - 26), 190 }, pillFill, pillBdr, 22);
        } else if (repositioning) {
            DrawBox(m_dibDC, { 26, 66, static_cast<LONG>(kWidth - 26), 190 }, RGB(1, 2, 3), RGB(56, 240, 148), 22);
        }

        wchar_t cpTag[24] = {};
        if (preview) {
            wcscpy_s(cpTag, L"CP 2/5");
        } else if (hud.totalCheckpoints > 0) {
            swprintf_s(cpTag, L"CP %d/%d", hud.curCpIndex, hud.totalCheckpoints);
        } else {
            swprintf_s(cpTag, L"CP %d", hud.curCpIndex);
        }
        drawTxt(m_fontTitle, { 42, 78, 170, 178 }, cpTag, RGB(195, 232, 255),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);

        wchar_t mainVal[32] = {};
        COLORREF mainCol = RGB(244, 249, 255);
        if (hasDelta) {
            FormatSplitDeltaW(dMs, mainVal, 32);
            mainCol = faster ? RGB(68, 242, 255) : RGB(255, 102, 102);
        } else {
            FormatRaceTimeW(hud.lastCpTimeMs, mainVal, 32);
        }
        drawTxt(m_fontChrono, { 164, 72, 372, 176 }, mainVal, mainCol,
                DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        const wchar_t* subLbl = hasDelta
            ? (faster ? (ru ? L"БЫСТРЕЕ" : L"FASTER") : (ru ? L"МЕДЛЕН." : L"SLOWER"))
            : (ru ? L"СПЛИТ" : L"SPLIT");
        drawTxt(m_fontSmall, { 374, 78, static_cast<LONG>(kWidth - 38), 178 }, subLbl, mainCol,
                DT_SINGLELINE | DT_RIGHT | DT_VCENTER);

        if (repositioning) {
            RECT repSlim{ 48, 162, static_cast<LONG>(kWidth - 48), 184 };
            DrawBox(m_dibDC, repSlim, RGB(18, 68, 46), RGB(56, 240, 148), 6);
            DrawStr(m_dibDC, m_fontSmall, repSlim,
                    ru ? L"Grip: перенести • Стик: размер • B: готово"
                       : L"Grip: Move • Stick: Size • B: Done",
                    RGB(215, 255, 235), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
        ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_SPLIT_BAR, bgOpacity, minimalStyle, true);
    }
}

void VRCockpitOverlay::DrawEditorHintsCanvasLocked(EditorKind kind, bool ru, bool aIsMenu) {
    RECT fullRc{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    HBRUSH bgBr = CreateSolidBrush(RGB(14, 21, 32));
    FillRect(m_dibDC, &fullRc, bgBr);
    DeleteObject(bgBr);

    DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
            RGB(14, 21, 32), RGB(62, 168, 228), 24);
    DrawBox(m_dibDC, { 12, 10, static_cast<LONG>(kWidth - 12), 42 },
            RGB(22, 36, 54), RGB(44, 78, 114), 8);

    const bool isPainter = (kind == EDITOR_PAINTER);
    const wchar_t* title = isPainter
        ? (aIsMenu ? (ru ? L"Редактор авто (Удерж. A: Меню VR)" : L"Car Painter (Hold A: VR Menu)")
                   : (ru ? L"Редактор авто — управление VR" : L"Car Painter — VR Controls"))
        : (aIsMenu ? (ru ? L"Редактор карт (Удерж. A: Меню VR)" : L"Map Editor (Hold A: VR Menu)")
                   : (ru ? L"Редактор карт — управление VR" : L"Map Editor — VR Controls"));
    DrawStr(m_dibDC, m_fontTitle, { 22, 10, static_cast<LONG>(kWidth - 22), 42 }, title,
            RGB(135, 222, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    struct HintRow { const wchar_t* key; const wchar_t* desc; };
    const HintRow mapL[5] = {
        { ru ? L"П.Курок" : L"R-Trig",  ru ? L"Ставить / клик"  : L"Place / Click" },
        { ru ? L"Л.Курок" : L"L-Trig",  ru ? L"Удалить (X)"      : L"Delete (X)" },
        { L"A / B",                     ru ? L"Поворот / ПКМ"    : L"Rotate 90° / RMB" },
        { L"X / Y",                     ru ? L"Отмена / Повтор"  : L"Undo / Redo" },
        { L"L3 / R3",                   ru ? L"Центр / Режим UI" : L"Recenter / UI Mode" }
    };
    const HintRow mapR[5] = {
        { ru ? L"Л.Стик"   : L"L-Stick",  ru ? L"Движение"        : L"Move / Pan" },
        { ru ? L"П.Стик"   : L"R-Stick",  ru ? L"Орбита / наклон" : L"Orbit / Pitch" },
        { ru ? L"Grip+Стик": L"Grip+Stk", ru ? L"Высота / зум"    : L"Elev / Zoom" },
        { L"1 Grip",                      ru ? L"Тащить сцену"    : L"Drag World" },
        { L"2 Grips",                     ru ? L"Зум руками"      : L"Pinch Zoom" }
    };
    const HintRow paintL[5] = {
        { ru ? L"П.Курок" : L"R-Trig",  ru ? L"Красить / клик"     : L"Spray / Click" },
        { ru ? L"Л.Курок" : L"L-Trig",  ru ? L"Поворот +90°"       : L"Roll +90° (L-Grip:0)" },
        { L"A / B",                     ru ? L"Симметрия / Пипетка": L"Symmetry / Picker" },
        { L"X / Y",                     ru ? L"Отмена / Повтор"    : L"Undo / Redo" },
        { L"L3 / R3",                   ru ? L"Центр / Режим UI"   : L"Recenter / UI Mode" }
    };
    const HintRow paintR[5] = {
        { ru ? L"Л.Стик" : L"L-Stick", ru ? L"Орбита / зум"  : L"Orbit / Zoom" },
        { ru ? L"П.Стик" : L"R-Stick", ru ? L"Размер / угол" : L"Scale / Roll" },
        { L"R-Grip+R",                 ru ? L"Прозр. / блеск": L"Opacity / Shine" },
        { L"1 Grip",                   ru ? L"Крутить авто"  : L"Orbit Car" },
        { L"2 Grips",                  ru ? L"Масштаб (зум)" : L"Pinch Zoom" }
    };

    const HintRow* leftRows  = isPainter ? paintL : mapL;
    const HintRow* rightRows = isPainter ? paintR : mapR;

    for (int i = 0; i < 5; ++i) {
        int y = 50 + i * 39;
        RECT rL{ 14, y, 250, y + 34 };
        RECT rR{ 262, y, 498, y + 34 };
        DrawBox(m_dibDC, rL, RGB(20, 30, 44), RGB(34, 52, 74), 6);
        DrawBox(m_dibDC, rR, RGB(20, 30, 44), RGB(34, 52, 74), 6);

        DrawStr(m_dibDC, m_fontRow, { rL.left + 8, rL.top, rL.left + 96, rL.bottom },
                leftRows[i].key, RGB(95, 220, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawStr(m_dibDC, m_fontSmall, { rL.left + 96, rL.top, rL.right - 6, rL.bottom },
                leftRows[i].desc, RGB(230, 240, 252), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

        DrawStr(m_dibDC, m_fontRow, { rR.left + 8, rR.top, rR.left + 96, rR.bottom },
                rightRows[i].key, RGB(95, 220, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawStr(m_dibDC, m_fontSmall, { rR.left + 96, rR.top, rR.right - 6, rR.bottom },
                rightRows[i].desc, RGB(230, 240, 252), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    }

    ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_COUNT);
}

void VRCockpitOverlay::DrawPerfMonitorCanvasLocked(const VRPerfMetrics& perf, bool ru) {
    RECT fullRc{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    HBRUSH bgBr = CreateSolidBrush(RGB(12, 18, 28));
    FillRect(m_dibDC, &fullRc, bgBr);
    DeleteObject(bgBr);

    const float targetMs = (perf.targetMs > 1.0f) ? perf.targetMs : 11.11f;
    const float targetFps = 1000.0f / targetMs;
    const COLORREF outerBdr = perf.reprojecting ? RGB(245, 112, 62) : RGB(52, 212, 148);
    DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
            RGB(12, 18, 28), outerBdr, 28);

    // 1) Top Row: Big FPS box + Stereo Mode pill + Reprojection Status pill (y = 14..78)
    DrawBox(m_dibDC, { 16, 14, 212, 78 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    wchar_t fpsBuf[16] = {};
    swprintf_s(fpsBuf, L"%d", static_cast<int>(std::lround((std::max)(perf.fps, 0.0f))));
    const COLORREF fpsCol = perf.reprojecting
        ? RGB(255, 115, 88)
        : ((perf.fps >= targetFps * 0.90f) ? RGB(95, 242, 165)
                                           : ((perf.fps >= targetFps * 0.65f) ? RGB(248, 206, 75) : RGB(255, 105, 95)));
    DrawStr(m_dibDC, m_fontChrono, { 20, 12, 140, 78 }, fpsBuf, fpsCol, DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
    DrawStr(m_dibDC, m_fontTitle, { 146, 26, 206, 66 }, L"FPS", RGB(145, 185, 220), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

    // Stereo Mode pill
    DrawBox(m_dibDC, { 222, 14, 356, 78 }, RGB(17, 26, 40),
            perf.dualEyeActive ? RGB(54, 195, 245) : RGB(215, 165, 52), 12);
    DrawStr(m_dibDC, m_fontSmall, { 228, 18, 350, 38 },
            ru ? L"СТЕРЕО" : L"STEREO", RGB(145, 180, 210), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    DrawStr(m_dibDC, m_fontTitle, { 228, 38, 350, 72 },
            perf.dualEyeActive ? L"DUAL-EYE" : L"AER",
            perf.dualEyeActive ? RGB(105, 226, 255) : RGB(248, 202, 76),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    // Reprojection Status pill
    DrawBox(m_dibDC, { 366, 14, 496, 78 },
            perf.reprojecting ? RGB(42, 18, 18) : RGB(14, 32, 26),
            perf.reprojecting ? RGB(245, 96, 68) : RGB(52, 210, 140), 12);
    DrawStr(m_dibDC, m_fontSmall, { 372, 18, 490, 38 },
            ru ? L"СИНХР." : L"SYNC", RGB(160, 190, 215), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    wchar_t syncBuf[24] = {};
    if (perf.reprojecting) {
        wcscpy_s(syncBuf, ru ? L"РЕПРОЕК." : L"REPROJ");
    } else {
        swprintf_s(syncBuf, L"OK %dHz", static_cast<int>(std::lround(targetFps)));
    }
    DrawStr(m_dibDC, m_fontTitle, { 370, 38, 492, 72 }, syncBuf,
            perf.reprojecting ? RGB(255, 122, 92) : RGB(95, 242, 165),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    auto pickMsColor = [&](float ms) -> COLORREF {
        if (ms < targetMs * 0.75f) return RGB(95, 242, 165);
        if (ms < targetMs)         return RGB(248, 206, 75);
        return RGB(255, 110, 88);
    };

    // 2) Middle Row: CPU & GPU Frametimes (y = 88..174)
    DrawBox(m_dibDC, { 16, 88, 250, 174 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    DrawStr(m_dibDC, m_fontRow, { 26, 94, 240, 118 },
            ru ? L"CPU КАДР" : L"CPU FRAME", RGB(145, 185, 220), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    wchar_t cpuBuf[24] = {};
    swprintf_s(cpuBuf, L"%.1f ms", (std::max)(perf.cpuMs, 0.0f));
    DrawStr(m_dibDC, m_fontMed, { 26, 118, 240, 168 },
            cpuBuf, pickMsColor(perf.cpuMs), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    DrawBox(m_dibDC, { 262, 88, 496, 174 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    DrawStr(m_dibDC, m_fontRow, { 272, 94, 486, 118 },
            ru ? L"GPU РЕНДЕР" : L"GPU RENDER", RGB(145, 185, 220), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    wchar_t gpuBuf[24] = {};
    if (perf.gpuValid) {
        swprintf_s(gpuBuf, L"%.1f ms", (std::max)(perf.gpuMs, 0.0f));
    } else {
        wcscpy_s(gpuBuf, L"--.- ms");
    }
    DrawStr(m_dibDC, m_fontMed, { 272, 118, 486, 168 },
            gpuBuf, perf.gpuValid ? pickMsColor(perf.gpuMs) : RGB(130, 152, 176),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    // 3) Bottom Row: Total Frame Time vs Target + Stacked CPU/GPU Budget Bar (y = 184..242)
    DrawBox(m_dibDC, { 16, 184, 496, 242 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
    wchar_t frameBuf[64] = {};
    swprintf_s(frameBuf, ru ? L"КАДР: %.1f / %.1f ms" : L"FRAME: %.1f / %.1f ms",
               (std::max)(perf.frameMs, 0.0f), targetMs);
    DrawStr(m_dibDC, m_fontRow, { 28, 187, 484, 211 },
            frameBuf, pickMsColor(perf.frameMs), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    const int barX0 = 28;
    const int barX1 = 484;
    const int barW = barX1 - barX0;
    const float maxScaleMs = targetMs * 1.5f;
    DrawBox(m_dibDC, { barX0, 215, barX1, 233 }, RGB(14, 20, 30), RGB(42, 62, 88), 4);

    const float cpuFrac = std::clamp(perf.cpuMs / maxScaleMs, 0.0f, 1.0f);
    const int cpuPx = static_cast<int>(std::lround(cpuFrac * static_cast<float>(barW - 4)));
    if (cpuPx > 0) {
        DrawBox(m_dibDC, { barX0 + 2, 217, barX0 + 2 + cpuPx, 223 }, RGB(72, 208, 255), RGB(72, 208, 255), 0);
    }

    if (perf.gpuValid) {
        const float gpuFrac = std::clamp(perf.gpuMs / maxScaleMs, 0.0f, 1.0f);
        const int gpuPx = static_cast<int>(std::lround(gpuFrac * static_cast<float>(barW - 4)));
        if (gpuPx > 0) {
            const COLORREF gFill = pickMsColor(perf.gpuMs);
            DrawBox(m_dibDC, { barX0 + 2, 225, barX0 + 2 + gpuPx, 231 }, gFill, gFill, 0);
        }
    }

    // Target frametime budget vertical tick at 1.0 * targetMs (2/3 across bar)
    const int tickX = barX0 + 2 + static_cast<int>(std::lround((targetMs / maxScaleMs) * static_cast<float>(barW - 4)));
    DrawBox(m_dibDC, { tickX - 1, 213, tickX + 1, 235 }, RGB(240, 246, 255), RGB(240, 246, 255), 0);

    ApplyRoundedCardAlphaAndUploadLocked(HUD_PANEL_COUNT + 1, 0.88f, false, false);
}

void VRCockpitOverlay::BlitSrvToRTV(ID3D11ShaderResourceView* srv, ID3D11RenderTargetView* rtv, uint32_t targetW, uint32_t targetH) {
    if (!m_context || !rtv || !srv || !m_vs || !m_ps || targetW == 0 || targetH == 0) return;

    OverlayStateBackup guard(m_context);

    const float clr[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    m_context->ClearRenderTargetView(rtv, clr);
    m_context->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(targetW);
    vp.Height = static_cast<float>(targetH);
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_rs);

    const float bf[4] = { 0, 0, 0, 0 };
    D3D11Hook::CallOriginalOMSetBlendState(m_context, m_blendReplace, bf, 0xFFFFFFFFu);
    m_context->OMSetDepthStencilState(m_dss, 0);

    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_context->VSSetShader(m_vs, nullptr, 0);
    m_context->PSSetShader(m_ps, nullptr, 0);
    m_context->GSSetShader(nullptr, nullptr, 0);
    m_context->HSSetShader(nullptr, nullptr, 0);
    m_context->DSSetShader(nullptr, nullptr, 0);

    m_context->PSSetShaderResources(0, 1, &srv);
    m_context->PSSetSamplers(0, 1, &m_sampler);

    m_context->Draw(3, 0);
}

void VRCockpitOverlay::BlitToRTV(int slot, ID3D11RenderTargetView* rtv, uint32_t targetW, uint32_t targetH, bool targetIsSrgb) {
    if (slot < 0 || slot >= kSlotCount || !m_slots[slot].tex) return;
    ID3D11ShaderResourceView* srv = targetIsSrgb ? m_slots[slot].srvSrgb : m_slots[slot].srvUnorm;
    BlitSrvToRTV(srv, rtv, targetW, targetH);
}

bool VRCockpitOverlay::RenderRacePanelToRTV(int panelId,
                                            ID3D11RenderTargetView* targetRTV,
                                            uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                            const VehicleTelemetry& tel,
                                            const RaceHudData& hud,
                                            bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                            bool repositioning,
                                            float bgOpacity,
                                            bool minimalStyle) {
    if (panelId < 0 || panelId >= HUD_PANEL_COUNT) return false;
    if (!targetRTV || targetW == 0 || targetH == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    SlotCache& sc = m_slots[panelId];
    if (!m_device || !m_context || !sc.tex) return false;

    const ULONGLONG now = GetTickCount64();
    const int opacityPct = std::clamp(static_cast<int>(std::lround(bgOpacity * 100.0f)), 0, 100);
    const int targetMode = (panelId == HUD_PANEL_SPEED) ? 1 : (2 + panelId);
    int curA = 0, curB = 0, curC = 0;
    uint32_t curFlags = (showPerfStats ? 1u : 0u);
    if (panelId == HUD_PANEL_SPEED && showPerfStats) {
        curFlags |= (perf.dualEyeActive ? 16u : 0u) | (perf.reprojecting ? 32u : 0u) | (perf.gpuValid ? 64u : 0u);
    }
    if (panelId == HUD_PANEL_SPEED) {
        curA = tel.engineGear;
        curB = tel.wheelsContact;
        curC = tel.displaySpeedKmh;
        curFlags |= (tel.isTurbo ? 2u : 0u) | (tel.isSliding ? 4u : 0u) | (tel.offRoadSurface ? 8u : 0u);
    } else if (panelId == HUD_PANEL_TIMER) {
        curA = hud.raceState;
        curB = hud.curLap;
        curC = hud.nbRespawns;
        curFlags |= (hud.valid ? 2u : 0u) | (hud.isLapRace ? 4u : 0u);
    } else if (panelId == HUD_PANEL_CHECKPOINTS || panelId == HUD_PANEL_SPLIT_BAR) {
        curA = hud.curCpIndex;
        curB = hud.totalCheckpoints;
        curC = hud.lastCpDeltaMs;
        const bool flashActive = hud.valid && (hud.lastCpCrossMs != 0) && ((now - hud.lastCpCrossMs) < 3200ULL);
        curFlags |= (hud.valid ? 2u : 0u) | (hud.hasSplitDelta ? 4u : 0u) | (flashActive ? 8u : 0u);
    } else if (panelId == HUD_PANEL_WHEELS) {
        curA = tel.wheelsContact;
        curB = static_cast<int>(tel.primarySurfaceMat);
        curC = tel.wheelsSkidding;
        curFlags |= (tel.valid ? 2u : 0u) | (tel.offRoadSurface ? 4u : 0u);
    } else if (panelId == HUD_PANEL_COMPASS) {
        curA = hud.curCpIndex;
        curB = static_cast<int>(std::lround(hud.compassDistMeters));
        curC = static_cast<int>(std::lround(hud.compassBearingRad * 100.0f));
        curFlags |= (hud.valid ? 2u : 0u) | (hud.hasCompassTarget ? 4u : 0u) | (hud.compassTargetIsFinish ? 8u : 0u);
    } else {
        curA = hud.rank;
        curB = hud.playerCount;
        curC = hud.bestRaceTimeMs;
        curFlags |= (hud.valid ? 2u : 0u);
    }

    const bool discreteChanged =
        (sc.lastMode != targetMode) ||
        (curA != sc.lastIntA) ||
        (curB != sc.lastIntB) ||
        (curC != sc.lastIntC) ||
        (curFlags != sc.lastFlags) ||
        (repositioning != sc.lastRepos) ||
        (ru != sc.lastRu) ||
        (opacityPct != sc.lastOpacityPct) ||
        (minimalStyle != sc.lastMinimal);

    const ULONGLONG refreshMs =
        (panelId == HUD_PANEL_SPEED || panelId == HUD_PANEL_TIMER || panelId == HUD_PANEL_COMPASS) ? 33ULL
        : ((panelId == HUD_PANEL_WHEELS) ? 50ULL : 120ULL);
    if (discreteChanged || (now - sc.lastRedrawMs) >= refreshMs) {
        DrawRacePanelCanvasLocked(panelId, tel, hud, ru, showPerfStats, perf, repositioning,
                                  bgOpacity, minimalStyle);
        sc.lastMode = targetMode;
        sc.lastRedrawMs = now;
        sc.lastIntA = curA;
        sc.lastIntB = curB;
        sc.lastIntC = curC;
        sc.lastFlags = curFlags;
        sc.lastRepos = repositioning;
        sc.lastRu = ru;
        sc.lastOpacityPct = opacityPct;
        sc.lastMinimal = minimalStyle;
    }

    BlitToRTV(panelId, targetRTV, targetW, targetH, targetIsSrgb);
    return true;
}

bool VRCockpitOverlay::RenderEditorHintsToRTV(ID3D11RenderTargetView* targetRTV,
                                              uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                              EditorKind kind, bool ru) {
    if (!targetRTV || targetW == 0 || targetH == 0) return false;
    int menuCombo = VR_MENU_CTRL_BTN_A;
    {
        std::lock_guard<std::mutex> cfgLock(GetVRConfigMutex());
        menuCombo = GetVRConfig().menuCtrlCombo;
    }
    const bool aIsMenu = (menuCombo == VR_MENU_CTRL_BTN_A || menuCombo == VR_MENU_CTRL_HOLD_A);

    std::lock_guard<std::mutex> lock(m_mutex);
    SlotCache& sc = m_slots[HUD_PANEL_COUNT];
    if (!m_device || !m_context || !sc.tex) return false;

    if (sc.lastMode != 2 || sc.lastEditorKind != kind || sc.lastRu != ru || sc.lastIntA != (aIsMenu ? 1 : 0)) {
        DrawEditorHintsCanvasLocked(kind, ru, aIsMenu);
        sc.lastMode = 2;
        sc.lastEditorKind = kind;
        sc.lastRu = ru;
        sc.lastIntA = aIsMenu ? 1 : 0;
        sc.lastRedrawMs = GetTickCount64();
    }

    BlitToRTV(HUD_PANEL_COUNT, targetRTV, targetW, targetH, targetIsSrgb);
    return true;
}

bool VRCockpitOverlay::RenderPerfMonitorToRTV(ID3D11RenderTargetView* targetRTV,
                                              uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                              const VRPerfMetrics& perf, bool ru) {
    if (!targetRTV || targetW == 0 || targetH == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    SlotCache& sc = m_slots[HUD_PANEL_COUNT + 1];
    if (!m_device || !m_context || !sc.tex) return false;

    const ULONGLONG now = GetTickCount64();
    const uint32_t curFlags =
        (perf.dualEyeActive ? 1u : 0u) |
        (perf.reprojecting ? 2u : 0u) |
        (perf.gpuValid ? 4u : 0u);
    if (sc.lastMode != 100 || sc.lastFlags != curFlags || sc.lastRu != ru || (now - sc.lastRedrawMs) >= 120ULL) {
        DrawPerfMonitorCanvasLocked(perf, ru);
        sc.lastMode = 100;
        sc.lastFlags = curFlags;
        sc.lastRu = ru;
        sc.lastRedrawMs = now;
    }

    BlitToRTV(HUD_PANEL_COUNT + 1, targetRTV, targetW, targetH, targetIsSrgb);
    return true;
}

namespace {

void GetSmWeaponLabelAndColor(int32_t wpn, bool isAction, bool ru, const wchar_t*& outName, COLORREF& outCol) {
    if (isAction) {
        outName = ru ? L"НАВЫК" : L"ACTION";
        outCol = RGB(255, 215, 85);
        return;
    }
    switch (wpn) {
        case SM_WPN_LASER:
            outName = ru ? L"ЛАЗЕР" : L"LASER";
            outCol = RGB(100, 240, 255);
            break;
        case SM_WPN_ROCKET:
            outName = ru ? L"РАКЕТА" : L"ROCKET";
            outCol = RGB(255, 165, 60);
            break;
        case SM_WPN_NUCLEUS:
            outName = ru ? L"НУКЛЕУС" : L"NUCLEUS";
            outCol = RGB(215, 125, 255);
            break;
        case SM_WPN_ARROW:
            outName = ru ? L"СТРЕЛА" : L"ARROW";
            outCol = RGB(90, 245, 140);
            break;
        case SM_WPN_MISSILE:
            outName = ru ? L"РАКЕТА+" : L"MISSILE";
            outCol = RGB(255, 105, 105);
            break;
        default:
            outName = ru ? L"ОРУЖИЕ" : L"WEAPON";
            outCol = RGB(165, 212, 255);
            break;
    }
}

void FormatSmTimerW(int32_t ms, bool countdown, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    if (ms < 0) {
        wcscpy_s(out, cap, L"--:--");
        return;
    }
    if (countdown && ms < 15000) {
        const int sec = ms / 1000;
        const int tenths = (ms % 1000) / 100;
        swprintf_s(out, cap, L"%d.%d", sec, tenths);
        return;
    }
    const int64_t totalSec = static_cast<int64_t>(ms) / 1000;
    const int sec = static_cast<int>(totalSec % 60);
    const int64_t min = totalSec / 60;
    if (min >= 60) {
        const int hr = static_cast<int>(min / 60);
        const int m = static_cast<int>(min % 60);
        swprintf_s(out, cap, L"%d:%02d:%02d", hr, m, sec);
    } else {
        swprintf_s(out, cap, L"%02d:%02d", static_cast<int>(min), sec);
    }
}

} // namespace

void VRCockpitOverlay::DrawSmPanelCanvasLocked(int panelId,
                                               const ShootManiaHudData& smHud,
                                               bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                               bool repositioning,
                                               float bgOpacity, bool minimalStyle) {
    RECT fullRc{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    HBRUSH bgBr = CreateSolidBrush(minimalStyle ? RGB(1, 2, 3) : RGB(12, 18, 28));
    FillRect(m_dibDC, &fullRc, bgBr);
    DeleteObject(bgBr);

    auto drawCardBox = [&](const RECT& r, COLORREF fill, COLORREF bdr, int rad) {
        if (!minimalStyle) {
            DrawBox(m_dibDC, r, fill, bdr, rad);
        }
    };
    auto drawTxt = [&](HFONT font, const RECT& r, const wchar_t* txt, COLORREF col, UINT fmt) {
        DrawStrOpt(m_dibDC, font, r, txt, col, fmt, minimalStyle);
    };
    auto drawReposBanner = [&]() {
        if (!repositioning) return;
        RECT repRc{ 18, 222, 494, 247 };
        DrawBox(m_dibDC, repRc, RGB(18, 68, 46), RGB(56, 240, 148), 6);
        DrawStr(m_dibDC, m_fontSmall, repRc,
                ru ? L"Grip: перенести • Стик: размер • X: выровнять • Курок / B: готово"
                   : L"Grip: Move • Stick: Size • X: Level • Trigger / B: Done",
                RGB(215, 255, 235), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    };

    const ULONGLONG nowMs = GetTickCount64();
    const bool hitTakenFlash = smHud.valid && smHud.lastHitTakenMs != 0 && (nowMs >= smHud.lastHitTakenMs) && ((nowMs - smHud.lastHitTakenMs) < 350ULL);
    const bool shotFlash     = smHud.valid && smHud.lastShotMs != 0     && (nowMs >= smHud.lastShotMs)     && ((nowMs - smHud.lastShotMs)     < 130ULL);

    const wchar_t* wpnName = L"";
    COLORREF wpnCol = RGB(100, 240, 255);
    GetSmWeaponLabelAndColor(smHud.curWeapon, smHud.isActionWeapon, ru, wpnName, wpnCol);

    COLORREF frameBdr = repositioning ? RGB(56, 240, 148) : RGB(44, 122, 182);
    if (!repositioning) {
        if (panelId == SM_HUD_PANEL_ARMOR_STAMINA && hitTakenFlash) {
            frameBdr = RGB(255, 72, 72);
        } else if (panelId == SM_HUD_PANEL_WEAPON_AMMO) {
            frameBdr = shotFlash ? RGB(255, 245, 195) : wpnCol;
        }
    }
    if (!minimalStyle) {
        DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
                RGB(12, 18, 28), frameBdr, 28);
    } else if (repositioning) {
        DrawBox(m_dibDC, { 2, 2, static_cast<LONG>(kWidth - 2), static_cast<LONG>(kHeight - 2) },
                RGB(1, 2, 3), RGB(56, 240, 148), 26);
    }

    auto drawHeader = [&](const wchar_t* title, const wchar_t* badgeText, COLORREF badgeFill, COLORREF badgeBdr, COLORREF badgeFg) {
        if (!minimalStyle) {
            DrawBox(m_dibDC, { 14, 12, static_cast<LONG>(kWidth - 14), 44 }, RGB(20, 32, 48), RGB(40, 68, 98), 8);
            DrawStr(m_dibDC, m_fontTitle, { 26, 12, 336, 44 }, title, RGB(145, 224, 255),
                    DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            DrawBox(m_dibDC, { 344, 16, static_cast<LONG>(kWidth - 20), 40 }, badgeFill, badgeBdr, 6);
            DrawStr(m_dibDC, m_fontSmall, { 346, 16, static_cast<LONG>(kWidth - 22), 40 }, badgeText, badgeFg,
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        } else {
            drawTxt(m_fontSmall, { 22, 14, 336, 40 }, title, RGB(145, 224, 255),
                    DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            drawTxt(m_fontSmall, { 340, 14, static_cast<LONG>(kWidth - 20), 40 }, badgeText, badgeFg,
                    DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
        }
    };

    const int contentBot = repositioning ? 215 : 238;
    wchar_t buf[64] = {};

    if (panelId == SM_HUD_PANEL_ARMOR_STAMINA) {
        if (smHud.hasShield) {
            swprintf_s(buf, L"%ls", ru ? L"ЩИТ АКТИВЕН" : L"SHIELD ON");
        } else if (smHud.valid) {
            swprintf_s(buf, L"%d / %d", smHud.armor, (std::max)(smHud.armorMax, smHud.armor));
        } else {
            wcscpy_s(buf, L"--");
        }
        drawHeader(ru ? L"БРОНЯ И СТАМИНА" : L"ARMOR & STAMINA", buf,
                   smHud.hasShield ? RGB(18, 62, 76) : (hitTakenFlash ? RGB(78, 22, 22) : RGB(22, 36, 54)),
                   smHud.hasShield ? RGB(72, 232, 255) : (hitTakenFlash ? RGB(255, 86, 86) : RGB(56, 128, 182)),
                   smHud.hasShield ? RGB(130, 250, 255) : (hitTakenFlash ? RGB(255, 165, 165) : RGB(215, 240, 255)));

        // Armor blocks + Numeric readout (y=52..152)
        drawCardBox({ 16, 52, 496, 152 }, RGB(17, 26, 40), hitTakenFlash ? RGB(225, 72, 72) : RGB(34, 54, 80), 12);

        const int armorVal = smHud.valid ? smHud.armor : 0;
        const int armorMax = smHud.valid ? (std::max)(100, smHud.armorMax) : 100;
        const int numBlocks = std::clamp((armorMax + 99) / 100, 1, 6);
        const int bx0 = 28;
        const int bx1 = 336;
        const int gap = 6;
        const int blockW = (bx1 - bx0 - (numBlocks - 1) * gap) / numBlocks;
        const COLORREF armorFillCol = (armorVal <= 0)
            ? RGB(255, 82, 82)
            : ((armorVal <= 100) ? RGB(255, 184, 64) : RGB(74, 224, 255));
        for (int b = 0; b < numBlocks; ++b) {
            const int x0 = bx0 + b * (blockW + gap);
            const int x1 = x0 + blockW;
            RECT br{ x0, 68, x1, 136 };
            DrawBox(m_dibDC, br, RGB(12, 18, 28), RGB(44, 68, 96), 8);
            const int lo = b * 100;
            const float frac = smHud.valid ? std::clamp(static_cast<float>(armorVal - lo) / 100.0f, 0.0f, 1.0f) : 0.0f;
            if (frac > 0.02f) {
                const int fw = static_cast<int>(std::lround(frac * static_cast<float>((x1 - x0) - 6)));
                if (fw > 2) {
                    DrawBox(m_dibDC, { x0 + 3, 71, x0 + 3 + fw, 133 }, armorFillCol, armorFillCol, 6);
                }
            }
        }

        swprintf_s(buf, L"%d", smHud.valid ? armorVal : 0);
        drawTxt(m_fontGear, { 344, 56, 486, 124 }, buf, armorFillCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        swprintf_s(buf, L"/ %d", smHud.valid ? smHud.armorMax : 0);
        drawTxt(m_fontSmall, { 344, 124, 486, 146 }, buf, RGB(145, 180, 210), DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        // Stamina / Jetpack bar (y=160..contentBot)
        drawCardBox({ 16, 160, 496, contentBot }, RGB(17, 26, 40),
                    smHud.isUsingStamina ? RGB(255, 178, 52) : RGB(34, 54, 80), 12);
        const float stRat = smHud.valid ? std::clamp(smHud.staminaRatio, 0.0f, 1.0f) : 0.0f;
        const COLORREF stCol = smHud.isUsingStamina
            ? RGB(255, 182, 56)
            : ((stRat < 0.20f) ? RGB(255, 86, 86) : RGB(56, 226, 200));
        drawTxt(m_fontSmall, { 28, 163, 330, 186 },
                ru ? L"СТАМИНА / ДЖЕТПАК" : L"STAMINA / JETPACK",
                smHud.isUsingStamina ? RGB(255, 222, 130) : RGB(155, 200, 225),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(stRat * 100.0f)));
        drawTxt(m_fontRow, { 340, 162, 484, 186 }, buf, stCol, DT_SINGLELINE | DT_RIGHT | DT_VCENTER);

        RECT barBg{ 28, 188, 484, (std::min)(contentBot - 8, 218) };
        DrawBox(m_dibDC, barBg, RGB(12, 18, 28), RGB(40, 62, 86), 6);
        const int fillW = static_cast<int>(std::lround(stRat * static_cast<float>(barBg.right - barBg.left - 6)));
        if (fillW > 2) {
            DrawBox(m_dibDC, { barBg.left + 3, barBg.top + 3, barBg.left + 3 + fillW, barBg.bottom - 3 },
                    stCol, stCol, 4);
        }
    } else if (panelId == SM_HUD_PANEL_WEAPON_AMMO) {
        const bool ready = smHud.valid && (smHud.ammoShots > 0);
        swprintf_s(buf, L"%ls", ready ? (ru ? L"ГОТОВ" : L"READY") : (ru ? L"ЗАРЯД" : L"RELOAD"));
        drawHeader(wpnName, buf,
                   ready ? RGB(18, 44, 58) : RGB(48, 28, 18),
                   ready ? wpnCol : RGB(240, 145, 58),
                   ready ? RGB(230, 250, 255) : RGB(255, 212, 140));

        // Big shot counter + segmented ammo pips (y=52..152)
        drawCardBox({ 16, 52, 496, 152 }, RGB(17, 26, 40), shotFlash ? RGB(255, 240, 185) : RGB(34, 54, 80), 12);
        swprintf_s(buf, L"%d", smHud.valid ? smHud.ammoShots : 0);
        drawTxt(m_fontSpeed, { 24, 52, 136, 132 }, buf,
                ready ? wpnCol : RGB(255, 135, 95), DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
        swprintf_s(buf, L"/ %d", smHud.valid ? smHud.ammoMaxShots : 0);
        drawTxt(m_fontTitle, { 142, 82, 198, 118 }, buf, RGB(145, 182, 210), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

        const int totalPips = smHud.valid ? std::clamp((std::max)(1, smHud.ammoMaxShots), 1, 8) : 4;
        const int px0 = 204;
        const int px1 = 484;
        const int pgap = 6;
        const int pipW = (px1 - px0 - (totalPips - 1) * pgap) / totalPips;
        for (int i = 0; i < totalPips; ++i) {
            const int x0 = px0 + i * (pipW + pgap);
            const int x1 = x0 + pipW;
            RECT pr{ x0, 68, x1, 136 };
            DrawBox(m_dibDC, pr, RGB(12, 18, 28), RGB(46, 68, 94), 6);
            if (smHud.valid) {
                if (i < smHud.ammoShots) {
                    DrawBox(m_dibDC, { x0 + 3, 71, x1 - 3, 133 }, wpnCol, wpnCol, 4);
                } else if (i == smHud.ammoShots && smHud.ammoChargeFrac > 0.03f) {
                    const int innerH = (133 - 71);
                    const int fh = static_cast<int>(std::lround(std::clamp(smHud.ammoChargeFrac, 0.0f, 1.0f) * static_cast<float>(innerH)));
                    if (fh > 2) {
                        DrawBox(m_dibDC, { x0 + 3, 133 - fh, x1 - 3, 133 },
                                RGB(85, 132, 165), wpnCol, 3);
                    }
                }
            }
        }

        // Bottom recharge progress bar (y=160..contentBot)
        drawCardBox({ 16, 160, 496, contentBot }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        const float chFrac = smHud.valid
            ? ((smHud.curAmmoMax > 0 && smHud.curAmmo >= smHud.curAmmoMax) ? 1.0f : std::clamp(smHud.ammoChargeFrac, 0.0f, 1.0f))
            : 0.0f;
        drawTxt(m_fontSmall, { 28, 163, 330, 186 },
                ru ? L"ЗАРЯД СЛЕД. ВЫСТРЕЛА" : L"NEXT SHOT CHARGE",
                RGB(155, 200, 225), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(chFrac * 100.0f)));
        drawTxt(m_fontRow, { 340, 162, 484, 186 }, buf, wpnCol, DT_SINGLELINE | DT_RIGHT | DT_VCENTER);

        RECT barBg{ 28, 188, 484, (std::min)(contentBot - 8, 218) };
        DrawBox(m_dibDC, barBg, RGB(12, 18, 28), RGB(40, 62, 86), 6);
        const int fillW = static_cast<int>(std::lround(chFrac * static_cast<float>(barBg.right - barBg.left - 6)));
        if (fillW > 2) {
            DrawBox(m_dibDC, { barBg.left + 3, barBg.top + 3, barBg.left + 3 + fillW, barBg.bottom - 3 },
                    wpnCol, wpnCol, 4);
        }
    } else if (panelId == SM_HUD_PANEL_MATCH_TIMER) {
        const wchar_t* clanTxt = (smHud.clan == 1) ? (ru ? L"СИНИЕ" : L"BLUE")
                               : ((smHud.clan == 2) ? (ru ? L"КРАСНЫЕ" : L"RED")
                               : (ru ? L"АРЕНА" : L"ARENA"));
        const COLORREF clanFill = (smHud.clan == 1) ? RGB(22, 46, 82)
                                : ((smHud.clan == 2) ? RGB(78, 24, 24) : RGB(24, 42, 62));
        const COLORREF clanBdr  = (smHud.clan == 1) ? RGB(74, 178, 255)
                                : ((smHud.clan == 2) ? RGB(255, 96, 96) : RGB(78, 172, 225));
        const COLORREF clanFg   = (smHud.clan == 1) ? RGB(150, 222, 255)
                                : ((smHud.clan == 2) ? RGB(255, 168, 168) : RGB(195, 236, 255));
        drawHeader(ru ? L"ТАЙМЕР МАТЧА" : L"MATCH TIMER", clanTxt, clanFill, clanBdr, clanFg);

        drawCardBox({ 16, 52, 496, 162 }, RGB(17, 26, 40), RGB(34, 54, 80), 12);
        const bool hasTimer = smHud.valid && smHud.remainingMs >= 0 && (smHud.isCountdown || smHud.startTimeMs >= 0);
        if (hasTimer) {
            FormatSmTimerW(smHud.remainingMs, smHud.isCountdown, buf, _countof(buf));
        } else {
            wcscpy_s(buf, L"--:--");
        }
        COLORREF tCol = RGB(242, 248, 255);
        if (hasTimer && smHud.isCountdown) {
            if (smHud.remainingMs < 5000)       tCol = RGB(255, 92, 86);
            else if (smHud.remainingMs < 15000) tCol = RGB(255, 198, 72);
            else                                tCol = RGB(115, 234, 255);
        }
        drawTxt(m_fontChrono, { 22, 56, 490, 158 }, buf, tCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);

        auto drawBotPill = [&](int x0, int x1, const wchar_t* txt, COLORREF fill, COLORREF bdr, COLORREF fg) {
            RECT pr{ x0, 170, x1, contentBot };
            DrawBox(m_dibDC, pr, fill, bdr, 8);
            DrawStr(m_dibDC, m_fontRow, pr, txt, fg, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        };
        drawBotPill(16, 170,
                    smHud.isSpawned ? (ru ? L"В БОЮ" : L"ACTIVE") : (ru ? L"ОЖИДАНИЕ" : L"WAITING"),
                    smHud.isSpawned ? RGB(16, 48, 36) : RGB(48, 36, 18),
                    smHud.isSpawned ? RGB(52, 212, 148) : RGB(240, 172, 62),
                    smHud.isSpawned ? RGB(130, 252, 188) : RGB(255, 222, 138));

        swprintf_s(buf, ru ? L"%d ИГР." : L"%d PLR", smHud.valid ? smHud.playerCount : 0);
        drawBotPill(180, 332, buf, RGB(20, 32, 48), RGB(54, 118, 172), RGB(195, 232, 255));

        drawBotPill(342, 496,
                    smHud.isCountdown ? (ru ? L"ОТСЧЁТ" : L"LIMIT") : (ru ? L"РАУНД" : L"ELAPSED"),
                    RGB(20, 32, 48), RGB(54, 118, 172), RGB(180, 220, 248));
    } else {
        // SM_HUD_PANEL_SCORE_COMBAT
        wchar_t badgeBuf[32] = {};
        if (showPerfStats) {
            swprintf_s(badgeBuf, L"%d FPS", static_cast<int>(std::lround((std::max)(perf.fps, 0.0f))));
        } else {
            swprintf_s(badgeBuf, ru ? L"%d ОЧК." : L"%d PTS", smHud.valid ? smHud.points : 0);
        }
        drawHeader(ru ? L"СЧЁТ И БОЙ" : L"SCORE & COMBAT", badgeBuf,
                   RGB(20, 38, 56), RGB(58, 138, 198), RGB(185, 234, 255));

        const bool elimFlash = smHud.valid && smHud.lastElimMs != 0 && (nowMs >= smHud.lastElimMs) && ((nowMs - smHud.lastElimMs) < 1500ULL);
        const bool hitFlash  = smHud.valid && smHud.lastHitInflictedMs != 0 && (nowMs >= smHud.lastHitInflictedMs) && ((nowMs - smHud.lastHitInflictedMs) < 600ULL);

        const int midY = (52 + contentBot) / 2;
        auto drawMetricCell = [&](const RECT& rc, const wchar_t* lbl, const wchar_t* val, COLORREF bdr, COLORREF valCol) {
            drawCardBox(rc, RGB(17, 26, 40), bdr, 10);
            drawTxt(m_fontSmall, { rc.left + 12, rc.top + 6, rc.right - 12, rc.top + 28 },
                    lbl, RGB(145, 185, 218), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            drawTxt(m_fontMed, { rc.left + 12, rc.top + 26, rc.right - 12, rc.bottom - 4 },
                    val, valCol, DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
        };

        swprintf_s(buf, L"%d (+%d)", smHud.valid ? smHud.points : 0, smHud.valid ? smHud.roundPoints : 0);
        drawMetricCell({ 16, 52, 250, midY - 4 },
                       ru ? L"ОЧКИ (РАУНД)" : L"POINTS (ROUND)", buf,
                       RGB(34, 54, 80), RGB(240, 248, 255));

        swprintf_s(buf, L"%d", smHud.valid ? smHud.eliminations : 0);
        drawMetricCell({ 262, 52, 496, midY - 4 },
                       ru ? L"УСТРАНЕНИЯ" : L"ELIMINATIONS", buf,
                       elimFlash ? RGB(64, 240, 148) : RGB(34, 54, 80),
                       elimFlash ? RGB(115, 255, 178) : RGB(105, 232, 165));

        swprintf_s(buf, L"%d", smHud.valid ? smHud.deaths : 0);
        drawMetricCell({ 16, midY + 4, 250, contentBot },
                       ru ? L"ПОРАЖЕНИЯ" : L"DEATHS", buf,
                       RGB(34, 54, 80), RGB(255, 152, 142));

        swprintf_s(buf, L"%d", smHud.valid ? smHud.damageInflicted : 0);
        drawMetricCell({ 262, midY + 4, 496, contentBot },
                       ru ? L"УРОН НАНЕСЁН" : L"DAMAGE DEALT", buf,
                       hitFlash ? RGB(82, 224, 255) : RGB(34, 54, 80),
                       hitFlash ? RGB(130, 244, 255) : RGB(145, 220, 255));
    }

    drawReposBanner();
    ApplyRoundedCardAlphaAndUploadLocked(panelId, bgOpacity, minimalStyle, false);
}

bool VRCockpitOverlay::RenderSmPanelToRTV(int panelId,
                                          ID3D11RenderTargetView* targetRTV,
                                          uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                          const ShootManiaHudData& smHud,
                                          bool ru, bool showPerfStats, const VRPerfMetrics& perf,
                                          bool repositioning,
                                          float bgOpacity,
                                          bool minimalStyle) {
    if (panelId < 0 || panelId >= SM_HUD_PANEL_COUNT) return false;
    if (!targetRTV || targetW == 0 || targetH == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    SlotCache& sc = m_slots[panelId];
    if (!m_device || !m_context || !sc.tex) return false;

    const ULONGLONG now = GetTickCount64();
    const int opacityPct = std::clamp(static_cast<int>(std::lround(bgOpacity * 100.0f)), 0, 100);
    const int targetMode = 200 + panelId;
    int curA = 0, curB = 0, curC = 0;
    uint32_t curFlags = (showPerfStats ? 1u : 0u);
    if (panelId == SM_HUD_PANEL_ARMOR_STAMINA) {
        curA = smHud.armor;
        curB = smHud.armorMax;
        curC = static_cast<int>(std::lround(smHud.staminaRatio * 100.0f));
        curFlags |= (smHud.valid ? 2u : 0u) | (smHud.hasShield ? 4u : 0u) | (smHud.isUsingStamina ? 8u : 0u) | (smHud.hitTakenEventSeq << 8);
    } else if (panelId == SM_HUD_PANEL_WEAPON_AMMO) {
        curA = smHud.curWeapon;
        curB = smHud.ammoShots;
        curC = smHud.curAmmo;
        curFlags |= (smHud.valid ? 2u : 0u) | (smHud.isActionWeapon ? 4u : 0u) | (smHud.shotEventSeq << 8);
    } else if (panelId == SM_HUD_PANEL_MATCH_TIMER) {
        curA = smHud.remainingMs / 100;
        curB = smHud.clan;
        curC = smHud.playerCount;
        curFlags |= (smHud.valid ? 2u : 0u) | (smHud.isSpawned ? 4u : 0u) | (smHud.isCountdown ? 8u : 0u);
    } else {
        curA = smHud.points;
        curB = smHud.eliminations;
        curC = smHud.damageInflicted;
        curFlags |= (smHud.valid ? 2u : 0u) | ((smHud.deaths & 0xFF) << 8) | ((smHud.elimEventSeq & 0xFF) << 16);
    }

    const bool discreteChanged =
        (sc.lastMode != targetMode) ||
        (curA != sc.lastIntA) ||
        (curB != sc.lastIntB) ||
        (curC != sc.lastIntC) ||
        (curFlags != sc.lastFlags) ||
        (repositioning != sc.lastRepos) ||
        (ru != sc.lastRu) ||
        (opacityPct != sc.lastOpacityPct) ||
        (minimalStyle != sc.lastMinimal);

    const ULONGLONG refreshMs =
        (panelId == SM_HUD_PANEL_ARMOR_STAMINA || panelId == SM_HUD_PANEL_WEAPON_AMMO) ? 33ULL : 100ULL;
    if (discreteChanged || (now - sc.lastRedrawMs) >= refreshMs) {
        DrawSmPanelCanvasLocked(panelId, smHud, ru, showPerfStats, perf, repositioning, bgOpacity, minimalStyle);
        sc.lastMode = targetMode;
        sc.lastRedrawMs = now;
        sc.lastIntA = curA;
        sc.lastIntB = curB;
        sc.lastIntC = curC;
        sc.lastFlags = curFlags;
        sc.lastRepos = repositioning;
        sc.lastRu = ru;
        sc.lastOpacityPct = opacityPct;
        sc.lastMinimal = minimalStyle;
    }

    BlitToRTV(panelId, targetRTV, targetW, targetH, targetIsSrgb);
    return true;
}

namespace {
int HexNib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void DrawManiaFormattedLine(HDC hdc, HFONT font, int leftX, int rightX, int y, const char* utf8Line) {
    if (!hdc || !font || !utf8Line) return;
    HGDIOBJ oldF = SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    struct Seg { COLORREF col; std::wstring text; };
    std::vector<Seg> segs;
    COLORREF curCol = RGB(232, 240, 250);
    std::wstring curText;
    auto flush = [&]() {
        if (!curText.empty()) {
            segs.push_back({ curCol, curText });
            curText.clear();
        }
    };
    const char* p = utf8Line;
    while (*p != '\0') {
        if (*p == '$') {
            char next = p[1];
            if (next == '$') {
                curText.push_back(L'$');
                p += 2;
                continue;
            }
            if (next == 'z' || next == 'Z' || next == 'g' || next == 'G') {
                flush();
                curCol = RGB(232, 240, 250);
                p += 2;
                continue;
            }
            if (next == 'l' || next == 'L' || next == 'h' || next == 'H') {
                p += 2;
                if (*p == '[') {
                    while (*p != '\0' && *p != ']') ++p;
                    if (*p == ']') ++p;
                }
                continue;
            }
            int r = HexNib(next);
            int g = (next != '\0') ? HexNib(p[2]) : -1;
            int b = (next != '\0' && p[2] != '\0') ? HexNib(p[3]) : -1;
            if (r >= 0 && g >= 0 && b >= 0) {
                flush();
                curCol = RGB(r * 17, g * 17, b * 17);
                p += 4;
                continue;
            }
            if (next != '\0') {
                p += 2; // skip $s, $o, $i, $w, $n, $t, $m, etc.
                continue;
            }
        }
        // Decode one UTF-8 char
        unsigned char c = static_cast<unsigned char>(*p);
        wchar_t wc = L'?';
        int adv = 1;
        if (c < 0x80) {
            wc = static_cast<wchar_t>(c);
        } else if ((c & 0xE0) == 0xC0 && p[1]) {
            wc = static_cast<wchar_t>(((c & 0x1F) << 6) | (static_cast<unsigned char>(p[1]) & 0x3F));
            adv = 2;
        } else if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
            wc = static_cast<wchar_t>(((c & 0x0F) << 12) | ((static_cast<unsigned char>(p[1]) & 0x3F) << 6) | (static_cast<unsigned char>(p[2]) & 0x3F));
            adv = 3;
        } else if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            adv = 4;
            wc = L'?';
        }
        if (wc >= 0x20 || wc == L'\t') curText.push_back(wc);
        p += adv;
    }
    flush();

    int x = leftX;
    for (const auto& s : segs) {
        if (x >= rightX) break;
        SIZE sz{};
        GetTextExtentPoint32W(hdc, s.text.c_str(), static_cast<int>(s.text.size()), &sz);
        SetTextColor(hdc, s.col);
        RECT rc{ x, y, rightX, y + 32 };
        DrawTextW(hdc, s.text.c_str(), static_cast<int>(s.text.size()), &rc, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX);
        x += sz.cx;
    }
    SelectObject(hdc, oldF);
}
} // namespace

bool VRCockpitOverlay::RenderChatPanelToRTV(ID3D11RenderTargetView* targetRTV,
                                            uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                            const VRChatSnapshot& chat,
                                            bool ru, bool repositioning,
                                            float opacity, float fadeAlpha) {
    if (!targetRTV || targetW == 0 || targetH == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_device || !m_context || !m_chatTex || !m_chatDC || !m_chatPixels) return false;

    const int opPct = std::clamp(static_cast<int>(std::lround(opacity * 100.0f)), 0, 100);
    const int fdPct = std::clamp(static_cast<int>(std::lround(fadeAlpha * 100.0f)), 0, 100);
    if (fdPct <= 1 && !repositioning) return false;

    if (chat.seq != m_chatLastSeq || repositioning != m_chatLastRepos ||
        ru != m_chatLastRu || opPct != m_chatLastOpacityPct || fdPct != m_chatLastFadePct) {
        memset(m_chatPixels, 0, size_t(kChatW) * size_t(kChatH) * 4u);
        RECT full{ 12, 12, static_cast<LONG>(kChatW) - 12, static_cast<LONG>(kChatH) - 12 };
        DrawBox(m_chatDC, full, RGB(14, 22, 34),
                repositioning ? RGB(64, 232, 168) : RGB(62, 128, 196), 16);
        RECT hdr{ 26, 20, static_cast<LONG>(kChatW) - 26, 56 };
        DrawStr(m_chatDC, m_fontTitle, hdr,
                repositioning ? (ru ? L"ЧАТ VR  —  ПЕРЕМЕСТИТЕ И ОТПУСТИТЕ" : L"VR CHAT  —  GRAB & PLACE")
                              : (ru ? L"ЧАТ СЕРВЕРА" : L"SERVER CHAT"),
                repositioning ? RGB(130, 255, 210) : RGB(148, 208, 255),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);

        const int startY = 66;
        const int lineH = 52;
        if (chat.lineCount <= 0) {
            RECT emptyR{ 28, startY + 24, static_cast<LONG>(kChatW) - 28, startY + 140 };
            DrawStr(m_chatDC, m_chatFont ? m_chatFont : m_fontRow, emptyR,
                    repositioning ? (ru ? L"Здесь будут появляться сообщения чата (с поддержкой $цветных ников)."
                                        : L"Online chat messages will appear here ($color codes supported).")
                                  : (ru ? L"Нет сообщений" : L"No chat messages"),
                    RGB(150, 174, 202), DT_WORDBREAK | DT_LEFT);
        } else {
            const int showCnt = (std::min)(chat.lineCount, 6);
            const int firstIdx = chat.lineCount - showCnt;
            for (int i = 0; i < showCnt; ++i) {
                const int ly = startY + i * lineH;
                RECT rowBg{ 24, ly + 2, static_cast<LONG>(kChatW) - 24, ly + lineH - 4 };
                DrawBox(m_chatDC, rowBg, RGB(20, 32, 48), RGB(34, 52, 76), 8);
                DrawManiaFormattedLine(m_chatDC, m_chatFont ? m_chatFont : m_fontRow,
                                       36, static_cast<int>(kChatW) - 36, ly + 10,
                                       chat.lines[firstIdx + i]);
            }
        }
        GdiFlush();

        // Premultiply rounded card alpha with opacity * fadeAlpha
        uint32_t* px = static_cast<uint32_t*>(m_chatPixels);
        const float effOp = std::clamp(opacity * fadeAlpha, 0.0f, 1.0f);
        const float bgA = std::clamp((repositioning ? 0.90f : 0.80f) * effOp, 0.0f, 1.0f);
        const int radius = 16;
        const int x0 = 12, y0 = 12, x1 = static_cast<int>(kChatW) - 12, y1 = static_cast<int>(kChatH) - 12;
        for (int y = 0; y < static_cast<int>(kChatH); ++y) {
            for (int x = 0; x < static_cast<int>(kChatW); ++x) {
                uint32_t c = px[y * kChatW + x];
                uint32_t r = (c >> 16) & 0xFFu;
                uint32_t g = (c >> 8) & 0xFFu;
                uint32_t b = c & 0xFFu;
                if (x < x0 || x >= x1 || y < y0 || y >= y1) {
                    px[y * kChatW + x] = 0u;
                    continue;
                }
                // Corner mask
                int dx = 0, dy = 0;
                if (x < x0 + radius) dx = (x0 + radius) - x;
                else if (x >= x1 - radius) dx = x - (x1 - radius - 1);
                if (y < y0 + radius) dy = (y0 + radius) - y;
                else if (y >= y1 - radius) dy = y - (y1 - radius - 1);
                float corner = 1.0f;
                if (dx > 0 && dy > 0) {
                    float d = std::sqrt(float(dx * dx + dy * dy));
                    corner = std::clamp(float(radius) - d + 0.5f, 0.0f, 1.0f);
                }
                const bool isText = (r + g + b) > 120u;
                const float a = (isText ? effOp : bgA) * corner;
                const uint32_t ia = static_cast<uint32_t>(std::lround(a * 255.0f));
                const uint32_t ir = static_cast<uint32_t>(std::lround(float(r) * a));
                const uint32_t ig = static_cast<uint32_t>(std::lround(float(g) * a));
                const uint32_t ib = static_cast<uint32_t>(std::lround(float(b) * a));
                px[y * kChatW + x] = (ia << 24) | (ir << 16) | (ig << 8) | ib;
            }
        }
        m_context->UpdateSubresource(m_chatTex, 0, nullptr, m_chatPixels, kChatW * 4u, 0);
        m_chatLastSeq = chat.seq;
        m_chatLastRepos = repositioning;
        m_chatLastRu = ru;
        m_chatLastOpacityPct = opPct;
        m_chatLastFadePct = fdPct;
    }

    ID3D11ShaderResourceView* srv = targetIsSrgb ? m_chatSrvSrgb : m_chatSrvUnorm;
    BlitSrvToRTV(srv, targetRTV, targetW, targetH);
    return true;
}

bool VRCockpitOverlay::RenderSmHitIndicatorToRTV(ID3D11RenderTargetView* targetRTV,
                                                 uint32_t targetW, uint32_t targetH, bool targetIsSrgb,
                                                 const ShootManiaHudData& smHud,
                                                 uint64_t nowMs) {
    if (!targetRTV || targetW == 0 || targetH == 0) return false;

    const float hitInA = (smHud.lastHitTakenMs != 0 && nowMs >= smHud.lastHitTakenMs && (nowMs - smHud.lastHitTakenMs) < 1150ULL)
        ? (1.0f - float(nowMs - smHud.lastHitTakenMs) / 1150.0f) : 0.0f;
    const float hitOutA = (smHud.lastHitInflictedMs != 0 && nowMs >= smHud.lastHitInflictedMs && (nowMs - smHud.lastHitInflictedMs) < 320ULL)
        ? (1.0f - float(nowMs - smHud.lastHitInflictedMs) / 320.0f) : 0.0f;
    const float elimA = (smHud.lastElimMs != 0 && nowMs >= smHud.lastElimMs && (nowMs - smHud.lastElimMs) < 580ULL)
        ? (1.0f - float(nowMs - smHud.lastElimMs) / 580.0f) : 0.0f;
    if (hitInA <= 0.01f && hitOutA <= 0.01f && elimA <= 0.01f) {
        return false; // zero overhead when idle
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_device || !m_context || !m_smHitTex || m_smHitPixels.empty()) return false;

    const int S = static_cast<int>(kSmHitSize);
    const float half = float(S) * 0.5f;
    const float invHalf = 1.0f / half;

    // Head-relative incoming hit angle: 0 = top (ahead), +pi/2 = right, -pi/2 = left, pi = behind
    float hitTheta = 0.0f;
    const bool hasDir = smHud.lastHitHasDir;
    if (hasDir) {
        const float fwdDot = smHud.lastHitWorldDir[0] * smHud.camFwdW[0] +
                             smHud.lastHitWorldDir[1] * smHud.camFwdW[1] +
                             smHud.lastHitWorldDir[2] * smHud.camFwdW[2];
        const float rightDot = -(smHud.lastHitWorldDir[0] * smHud.camLeftW[0] +
                                 smHud.lastHitWorldDir[1] * smHud.camLeftW[1] +
                                 smHud.lastHitWorldDir[2] * smHud.camLeftW[2]);
        hitTheta = std::atan2(rightDot, fwdDot);
    }
    const float dmgGlow = hitInA * hitInA;

    for (int y = 0; y < S; ++y) {
        const float ny = (float(y) + 0.5f - half) * invHalf; // -1 top .. +1 bottom
        for (int x = 0; x < S; ++x) {
            const float nx = (float(x) + 0.5f - half) * invHalf; // -1 left .. +1 right
            const float r = std::sqrt(nx * nx + ny * ny);
            float outR = 0.0f, outG = 0.0f, outB = 0.0f, outA = 0.0f;

            // 1. Incoming damage indicator (directional arc + chevron, or subtle 360° pulse ring)
            if (dmgGlow > 0.01f && r > 0.52f && r < 0.94f) {
                if (hasDir) {
                    const float ang = std::atan2(nx, -ny); // 0 = up, +pi/2 = right
                    float dAng = ang - hitTheta;
                    while (dAng > 3.14159265f) dAng -= 6.2831853f;
                    while (dAng < -3.14159265f) dAng += 6.2831853f;
                    const float absA = std::fabs(dAng);
                    if (absA < 0.54f) {
                        const float arcAngMask = std::clamp((0.46f - absA) / 0.14f, 0.0f, 1.0f);
                        const float arcBand = std::clamp(1.0f - std::fabs(r - 0.68f) / 0.055f, 0.0f, 1.0f);
                        const float chevPeak = 0.84f - absA * 0.72f;
                        const float chevBand = (absA < 0.16f) ? std::clamp(1.0f - std::fabs(r - chevPeak) / 0.045f, 0.0f, 1.0f) : 0.0f;
                        const float cov = (std::max)(arcAngMask * arcBand, chevBand);
                        const float a = cov * dmgGlow * 0.92f;
                        outR = 1.00f * a;
                        outG = (0.18f + 0.16f * chevBand) * a;
                        outB = 0.06f * a;
                        outA = a;
                    }
                } else {
                    const float ringBand = std::clamp(1.0f - std::fabs(r - 0.72f) / 0.06f, 0.0f, 1.0f);
                    const float a = ringBand * dmgGlow * 0.72f;
                    outR = 0.98f * a;
                    outG = 0.12f * a;
                    outB = 0.08f * a;
                    outA = a;
                }
            }

            // 2. Outgoing hitmarker / Elimination diagonal cross ticks in center
            if ((hitOutA > 0.01f || elimA > 0.01f) && r > 0.04f && r < 0.24f) {
                const float ax = std::fabs(nx);
                const float ay = std::fabs(ny);
                const float diagDist = std::fabs(ax - ay) * 0.7071f;
                const float tickHalf = (elimA > 0.01f) ? 0.020f : 0.014f;
                const float rStart = 0.065f;
                const float rEnd = (elimA > 0.01f) ? 0.195f : 0.145f;
                if (diagDist < tickHalf + 0.012f && r >= rStart - 0.01f && r <= rEnd + 0.01f) {
                    const float dCov = std::clamp((tickHalf + 0.010f - diagDist) / 0.014f, 0.0f, 1.0f);
                    const float rCov = std::clamp((r - (rStart - 0.01f)) / 0.018f, 0.0f, 1.0f) *
                                       std::clamp(((rEnd + 0.01f) - r) / 0.018f, 0.0f, 1.0f);
                    const float mkA = (elimA > 0.01f ? elimA : hitOutA) * dCov * rCov * 0.95f;
                    const float mr = 1.0f;
                    const float mg = (elimA > 0.01f) ? 0.28f : 0.96f;
                    const float mb = (elimA > 0.01f) ? 0.12f : 0.92f;
                    outR = mr * mkA + outR * (1.0f - mkA);
                    outG = mg * mkA + outG * (1.0f - mkA);
                    outB = mb * mkA + outB * (1.0f - mkA);
                    outA = mkA + outA * (1.0f - mkA);
                }
            }

            const uint32_t ia = static_cast<uint32_t>(std::lround(std::clamp(outA, 0.0f, 1.0f) * 255.0f));
            const uint32_t ir = static_cast<uint32_t>(std::lround(std::clamp(outR, 0.0f, 1.0f) * 255.0f));
            const uint32_t ig = static_cast<uint32_t>(std::lround(std::clamp(outG, 0.0f, 1.0f) * 255.0f));
            const uint32_t ib = static_cast<uint32_t>(std::lround(std::clamp(outB, 0.0f, 1.0f) * 255.0f));
            m_smHitPixels[size_t(y) * size_t(S) + size_t(x)] = (ia << 24) | (ir << 16) | (ig << 8) | ib;
        }
    }

    m_context->UpdateSubresource(m_smHitTex, 0, nullptr, m_smHitPixels.data(), kSmHitSize * 4u, 0);
    ID3D11ShaderResourceView* srv = targetIsSrgb ? m_smHitSrvSrgb : m_smHitSrvUnorm;
    BlitSrvToRTV(srv, targetRTV, targetW, targetH);
    return true;
}
