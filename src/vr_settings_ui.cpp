#include "vr_settings_ui.h"
#include "vr_config.h"
#include "openxr_manager.h"
#include "game_hooks.h"
#include "d3d11_hook.h"
#include "tmvs_bridge.h"
#include "vr_autotest.h"
#include "vr_rtx.h"
#include "log.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

const char* g_settingsVS = R"(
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

const char* g_settingsPS = R"(
Texture2D uiTex : register(t0);
SamplerState linSamp : register(s0);
cbuffer SettingsCB : register(b0) {
    float4 cursorInfo; // (u, v, visible, unused)
    float4 texInfo;    // (texW, texH, isSrgbTarget, unused)
};
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 col = uiTex.Sample(linSamp, uv);
    if (cursorInfo.z > 0.5f) {
        float2 p = (uv - cursorInfo.xy) * texInfo.xy;
        float r = length(p);
        if (r < 14.0f) {
            float ring = exp(-pow((r - 7.5f) / 1.7f, 2.0f)) * 0.90f;
            float dotC = exp(-pow(r / 2.6f, 2.0f)) * 0.98f;
            float halo = exp(-pow(r / 6.5f, 2.0f)) * 0.45f;
            float3 cCol = lerp(float3(0.18f, 0.92f, 1.0f), float3(1.0f, 1.0f, 1.0f), dotC);
            if (texInfo.z > 0.5f) {
                cCol = pow(saturate(cCol), 2.2f);
            }
            float curA = saturate(ring + dotC);
            col.rgb = col.rgb * (1.0f - halo * 0.6f);
            col.rgb = cCol * curA + col.rgb * (1.0f - curA);
            col.a = max(col.a, saturate(curA + halo * 0.5f));
        }
    }
    return col;
}
)";

namespace {

struct SettingsCBData {
    float cursorU;
    float cursorV;
    float cursorVisible;
    float pad0;
    float texW;
    float texH;
    float isSrgbTarget;
    float pad1;
};
static_assert(sizeof(SettingsCBData) == 32, "SettingsCBData must be 16-byte aligned");

enum SettingsPage : int {
    PAGE_QUICK = 0,
    PAGE_TM_CAMERA,
    PAGE_TM_WHEEL,
    PAGE_TM_HUD,
    PAGE_TM_COMFORT,
    PAGE_SM_COMBAT,
    PAGE_SM_HUD,
    PAGE_SM_BINDS,
    PAGE_GEN_DISPLAY,
    PAGE_GEN_SHADERS,
    PAGE_GEN_EDITORS,
    PAGE_GEN_CONTROLLERS,
    PAGE_GEN_KEYBINDS,
    PAGE_COUNT
};

struct UiTip {
    const wchar_t* titleRu = nullptr;
    const wchar_t* titleEn = nullptr;
    const wchar_t* bodyRu  = nullptr;
    const wchar_t* bodyEn  = nullptr;
};

enum WidgetAction : int {
    ACT_NONE = 0,
    ACT_CLOSE,
    ACT_SET_LANG,
    ACT_SET_PAGE,
    ACT_SET_UI_MODE,
    ACT_APPLY_QUICK_PRESET,
    ACT_SCROLL_STEP,

    // Trackmania -> Camera & Cockpit
    ACT_PRESET_STEP,
    ACT_OFFSET_X,
    ACT_OFFSET_Y,
    ACT_OFFSET_Z,
    ACT_HORIZON_STEP,
    ACT_TOGGLE_ADAPTIVE_HORIZON,
    ACT_TOGGLE_GLASS,
    ACT_TOGGLE_COCKPIT_EXP_FIX,
    ACT_COCKPIT_EXP_BIAS,
    ACT_TOGGLE_DISTANT_CAR_SHADOWS,
    ACT_CAR_SHADOW_DIST_SCALE,
    ACT_WORLD_SCALE,
    ACT_IPD_SCALE,
    ACT_RECENTER_VR,
    ACT_RESET_OFFSET,
    ACT_RESET_CAR_PROFILE,
    ACT_EXPORT_CAR_PROFILES,
    ACT_IMPORT_CAR_PROFILES,
    ACT_TOGGLE_HANDEDNESS,

    // Trackmania -> Wheel & FFB
    ACT_DRIVE_STEER_MODE,
    ACT_AIR_WHEEL_RANGE,
    ACT_AIR_WHEEL_LIN,
    ACT_WHEEL_RADIUS,
    ACT_TOGGLE_WHEEL_FFB,
    ACT_TOGGLE_STICKY_GRIP,
    ACT_TOGGLE_WHEEL_LED,
    ACT_TOGGLE_WHEEL_HANDS,
    ACT_WHEEL_HAND_PITCH,
    ACT_WHEEL_HAND_YAW,
    ACT_WHEEL_HAND_ROLL,
    ACT_RESET_WHEEL_HAND_ANGLES,
    ACT_PLACE_WHEEL,
    ACT_RESET_WHEEL,
    ACT_TOGGLE_DRIVING_HAPTICS,
    ACT_HAPTICS_STRENGTH,
    ACT_FFB_SURFACE_GAIN,
    ACT_FFB_DRIFT_GAIN,
    ACT_FFB_IMPACT_GAIN,
    ACT_FFB_SHIFT_TURBO_GAIN,
    ACT_RESET_FFB_GAINS,

    // Trackmania -> Race HUD
    ACT_TOGGLE_HIDE_RACE_HUD,
    ACT_TOGGLE_COCKPIT_ONLY_HUD,
    ACT_TOGGLE_AUTO_RESTORE_HUD,
    ACT_TOGGLE_HUD_MINIMAL,
    ACT_HUD_OPACITY,
    ACT_TOGGLE_HUD_PANEL,
    ACT_HUD_PANEL_WIDTH_DEC,
    ACT_HUD_PANEL_WIDTH_INC,
    ACT_PLACE_HUD_PANEL,
    ACT_TOGGLE_PERF_STATS,
    ACT_ENABLE_ALL_HUD_PANELS,
    ACT_RESET_ALL_HUD_PANELS,

    // General -> Display & Engine / Editors
    ACT_FORCE_MODE,
    ACT_STEREO_METHOD,
    ACT_TOGGLE_NATIVE_RES,
    ACT_RES_SCALE,
    ACT_TOGGLE_SQUARE_ASPECT,
    ACT_TOGGLE_REUSE_PSSM,
    ACT_MIRROR_MODE,
    ACT_MIRROR_ZOOM,
    ACT_TOGGLE_MIRROR_CROP,
    ACT_TOGGLE_HIDE_MENU_MIRROR,
    ACT_SCREEN_CURVE_STEP,
    ACT_TOGGLE_HUD_LOCK,
    ACT_HUD_DIST,
    ACT_HUD_WIDTH,
    ACT_HUD_HEIGHT,
    ACT_HUD_2D_OPACITY_STEP,
    ACT_STEER_NONLIN_STEP,
    ACT_STEER_CAP_STEP,
    ACT_EDITOR_UI_MODE,
    ACT_PAINTER_UI_MODE,
    ACT_TOGGLE_CTRL_MENU_SHOW,
    ACT_TOGGLE_VSYNC,
    ACT_TOGGLE_EDITOR_HINTS,

    // Experimental & Comfort
    ACT_CAS_SHARPEN,
    ACT_UPSCALER_MODE,
    ACT_FOV_CROP,
    ACT_TOGGLE_XR_DEPTH,
    ACT_GFORCE_HEAD,
    ACT_LOOK_TO_APEX,
    ACT_TOGGLE_HAPTIC_CUES,
    ACT_VIGNETTE_STEP,
    ACT_TOGGLE_COMFORT_FADE,
    ACT_TOGGLE_REAR_MIRROR,
    ACT_REAR_MIRROR_REFRESH,
    ACT_PLACE_REAR_MIRROR,
    ACT_RESET_REAR_MIRROR,
    ACT_MIRROR_CAM_X,
    ACT_MIRROR_CAM_Y,
    ACT_MIRROR_CAM_Z,
    ACT_MIRROR_CAM_PITCH,
    ACT_TOGGLE_TABLETOP_REPLAY,
    ACT_TABLETOP_SCALE_STEP,
    ACT_RESET_TABLETOP_POSE,
    ACT_RESET_EXP_DEFAULTS,
    ACT_RESET_TM_EXP_DEFAULTS,

    // General -> Keybinds
    ACT_START_BIND,
    ACT_PRESET_COMPACT_KEYS,
    ACT_RESET_DEFAULT_KEYS,

    // General -> Controllers & Editors
    ACT_TOGGLE_CONTROLLERS,
    ACT_CTRL_PROFILE_STEP,
    ACT_MENU_COMBO_STEP,
    ACT_DEADZONE_STEP,
    ACT_CTRL_RECENTER_STEP,
    ACT_CTRL_PRESET_STEP,
    ACT_CTRL_HAND_STEP,
    ACT_TOGGLE_EDITOR_VR,
    ACT_MAP_SCALE_STEP,
    ACT_RESET_CONTROLLER_BINDS,

    // ShootMania -> Aim & Body / Combat Binds / HUD
    ACT_SM_AIM_MODE,
    ACT_SM_TURN_MODE,
    ACT_SM_TURN_SPEED_STEP,
    ACT_SM_MOVE_BASIS,
    ACT_SM_TOGGLE_LASER,
    ACT_SM_TOGGLE_ORIG_BODY,
    ACT_SM_TOGGLE_HIDE_TORSO,
    ACT_SM_BIND_SHOOT,
    ACT_SM_BIND_ACTION,
    ACT_SM_BIND_JUMP,
    ACT_SM_BIND_SLOT1,
    ACT_SM_BIND_SLOT2,
    ACT_SM_BIND_SLOT3,
    ACT_SM_BIND_SLOT4,
    ACT_SM_RESET_DEFAULTS,
    ACT_RESET_SM_BINDS_DEFAULTS,
    ACT_SM_TOGGLE_RECOIL,
    ACT_SM_RECOIL_STRENGTH,
    ACT_SM_TOGGLE_COMBAT_HAPTICS,
    ACT_SM_HAPTICS_STRENGTH,
    ACT_SM_TOGGLE_JETPACK_HIT_HAPTICS,
    ACT_SM_TOGGLE_HIDE_STD_HUD,
    ACT_SM_TOGGLE_HUD_MINIMAL,
    ACT_SM_HUD_OPACITY,
    ACT_SM_TOGGLE_HUD_PANEL,
    ACT_SM_HUD_PANEL_ANCHOR,
    ACT_SM_HUD_PANEL_WIDTH_DEC,
    ACT_SM_HUD_PANEL_WIDTH_INC,
    ACT_SM_PLACE_HUD_PANEL,
    ACT_SM_ENABLE_ALL_HUD_PANELS,
    ACT_SM_RESET_ALL_HUD_PANELS,

    // General -> TM-Vibrant-Shaders (TMVS)
    ACT_TMVS_TOGGLE_ENABLED,
    ACT_TMVS_PRESET_STEP,
    ACT_TMVS_INTENSITY_STEP,
    ACT_TMVS_TOGGLE_AUTO_MOOD,
    ACT_TMVS_TOGGLE_MAP_LOOKS,
    ACT_TMVS_VR_QUALITY_STEP,
    ACT_TMVS_TOGGLE_AUTO_QUALITY,
    ACT_TMVS_TARGET_FPS_STEP,
    ACT_TMVS_COPY_SHARE,
    ACT_TMVS_PASTE_SHARE,
    ACT_TMVS_RESET_PRESET,
    ACT_TMVS_RESET_EXP,

    // TMVS Lighting & Sky
    ACT_TMVS_AO,
    ACT_TMVS_SHADOWS,
    ACT_TMVS_SOFT_SHADOWS,
    ACT_TMVS_GI,
    ACT_TMVS_NEON_LIGHT,
    ACT_TMVS_FLOODLIGHTS,
    ACT_TMVS_BLOOM,
    ACT_TMVS_VOLUMETRIC,
    ACT_TMVS_GOD_RAYS,
    ACT_TMVS_HEADLIGHTS,
    ACT_TMVS_NEON_TRAIL,
    ACT_TMVS_SKY_MODE,
    ACT_TMVS_GAME_NIGHT,
    ACT_TMVS_NIGHT_DEPTH,
    ACT_TMVS_ENGINE_MOON,
    ACT_TMVS_BH_MOON,
    ACT_TMVS_SKY_BRIGHT,
    ACT_TMVS_SKY_ROT,
    ACT_TMVS_FOG,

    // TMVS Weather, Water & Color
    ACT_TMVS_RAIN,
    ACT_TMVS_SNOW,
    ACT_TMVS_SNOW_COVER,
    ACT_TMVS_WETNESS,
    ACT_TMVS_LIGHTNING,
    ACT_TMVS_SPRAY,
    ACT_TMVS_WEATHER_SOUND,
    ACT_TMVS_WATER_CLARITY,
    ACT_TMVS_WATER_LOOK,
    ACT_TMVS_EXPOSURE,
    ACT_TMVS_CONTRAST,
    ACT_TMVS_SATURATION,
    ACT_TMVS_VIBRANCE,
    ACT_TMVS_TEMPERATURE,
    ACT_TMVS_TONE_CURVE,
    ACT_TMVS_AA,
    ACT_TMVS_SHARPEN,
    ACT_TMVS_AUTO_SUPPRESS_SHARPEN,
    ACT_TMVS_HDR_STAGE,
    ACT_TMVS_ENGINE_LIGHTS,

    // TMVS [EXP] Risky VR Gates + Params
    ACT_TMVS_EXP_LENS_DROPS,
    ACT_TMVS_EXP_ROAD_REFL,
    ACT_TMVS_EXP_PUDDLES,
    ACT_TMVS_EXP_REFL_STR,
    ACT_TMVS_EXP_VOL_CLOUDS,
    ACT_TMVS_EXP_CLOUD_STR,
    ACT_TMVS_EXP_MOTION_BLUR,
    ACT_TMVS_EXP_MB_STR,
    ACT_TMVS_EXP_DOF,
    ACT_TMVS_EXP_DOF_STR,
    ACT_TMVS_EXP_LENS_FLARE,
    ACT_TMVS_EXP_FLARE_STR,
    ACT_TMVS_EXP_CA,
    ACT_TMVS_EXP_CA_STR,
    ACT_TMVS_EXP_VIG_GRAIN,
    ACT_TMVS_EXP_VIG_STR,
    ACT_TMVS_EXP_GRAIN_STR,
    ACT_TMVS_EXP_TWEAKS,
    ACT_TMVS_EXP_VIEW_DIST,
    ACT_TMVS_EXP_BLOCK_DETAIL,
    ACT_TMVS_EXP_DEBUG_TOGGLE,
    ACT_TMVS_EXP_DEBUG_VIEW,

    // [EXP] Experimental Ray Tracing (Voxel GI / Hardware DXR)
    ACT_SHADERS_SUBTAB,
    ACT_RTX_SET_MODE,
    ACT_RTX_MODE,
    ACT_RTX_QUALITY,
    ACT_RTX_REFL_QUALITY,
    ACT_RTX_GI,
    ACT_RTX_REFL,
    ACT_RTX_SHADOW,
    ACT_RTX_RANGE,
    ACT_RTX_DEBUG_VIEW,
    ACT_RTX_SET_STYLE,
    ACT_RTX_CLEARCOAT,
    ACT_RTX_ROAD_SHEEN,
    ACT_RTX_WET_ASPHALT,
    ACT_RTX_LOCAL_SPEC,
    ACT_RTX_FOLIAGE_GLOW,
    ACT_RTX_ATMO_GLOW,
    ACT_RTX_WATER_REFL,

    // Stage 3: Quick Setup, Per-Mode Lighting, Chat HUD, SM Hit, Photo Mode, MR Passthrough
    ACT_QUICK_AUTO_SETUP,
    ACT_QUICK_DISMISS_ONBOARD,
    ACT_TOGGLE_RANDOM_LOOK,
    ACT_SHUFFLE_LOOK_NOW,
    ACT_CLEAR_MODE_LOOK,
    ACT_TOGGLE_CHAT_HUD,
    ACT_TOGGLE_CHAT_AUTOFADE,
    ACT_CHAT_FADE_SEC,
    ACT_CHAT_OPACITY,
    ACT_CHAT_WIDTH,
    ACT_PLACE_CHAT_HUD,
    ACT_RESET_CHAT_POSE,
    ACT_CTRL_PEEK_HUD_STEP,
    ACT_SM_TOGGLE_HIT_INDICATOR,
    ACT_PHOTO_TOGGLE_FREE_CAM,
    ACT_PHOTO_RESET_CAM,
    ACT_PHOTO_PAUSE_TOGGLE,
    ACT_PHOTO_QUICK_SKY,
    ACT_PHOTO_CAPTURE_PNG,
    ACT_TOGGLE_MR_PASSTHROUGH,
    ACT_TOGGLE_MR_PT_COCKPIT,
    ACT_PLACE_MR_PASSTHROUGH,
    ACT_MR_PT_WIDTH,
    ACT_MR_PT_HEIGHT,
    ACT_MR_PT_FEATHER,
    ACT_MR_PT_OPACITY,
    ACT_RESET_MR_PT_POSE,
    ACT_CTRL_PASSTHROUGH_STEP
};

bool IsRepeatableAction(int action) {
    switch (action) {
        case ACT_SCROLL_STEP:
        case ACT_OFFSET_X:
        case ACT_OFFSET_Y:
        case ACT_OFFSET_Z:
        case ACT_HORIZON_STEP:
        case ACT_COCKPIT_EXP_BIAS:
        case ACT_CAR_SHADOW_DIST_SCALE:
        case ACT_WORLD_SCALE:
        case ACT_IPD_SCALE:
        case ACT_AIR_WHEEL_RANGE:
        case ACT_AIR_WHEEL_LIN:
        case ACT_WHEEL_RADIUS:
        case ACT_WHEEL_HAND_PITCH:
        case ACT_WHEEL_HAND_YAW:
        case ACT_WHEEL_HAND_ROLL:
        case ACT_HUD_OPACITY:
        case ACT_HUD_PANEL_WIDTH_DEC:
        case ACT_HUD_PANEL_WIDTH_INC:
        case ACT_HAPTICS_STRENGTH:
        case ACT_FFB_SURFACE_GAIN:
        case ACT_FFB_DRIFT_GAIN:
        case ACT_FFB_IMPACT_GAIN:
        case ACT_FFB_SHIFT_TURBO_GAIN:
        case ACT_MIRROR_ZOOM:
        case ACT_SCREEN_CURVE_STEP:
        case ACT_CAS_SHARPEN:
        case ACT_FOV_CROP:
        case ACT_GFORCE_HEAD:
        case ACT_LOOK_TO_APEX:
        case ACT_MIRROR_CAM_X:
        case ACT_MIRROR_CAM_Y:
        case ACT_MIRROR_CAM_Z:
        case ACT_MIRROR_CAM_PITCH:
        case ACT_TABLETOP_SCALE_STEP:
        case ACT_HUD_DIST:
        case ACT_HUD_WIDTH:
        case ACT_HUD_HEIGHT:
        case ACT_HUD_2D_OPACITY_STEP:
        case ACT_DEADZONE_STEP:
        case ACT_STEER_NONLIN_STEP:
        case ACT_STEER_CAP_STEP:
        case ACT_MAP_SCALE_STEP:
        case ACT_SM_TURN_SPEED_STEP:
        case ACT_SM_RECOIL_STRENGTH:
        case ACT_SM_HAPTICS_STRENGTH:
        case ACT_SM_HUD_OPACITY:
        case ACT_SM_HUD_PANEL_WIDTH_DEC:
        case ACT_SM_HUD_PANEL_WIDTH_INC:
        case ACT_TMVS_AO:
        case ACT_TMVS_SHADOWS:
        case ACT_TMVS_SOFT_SHADOWS:
        case ACT_TMVS_GI:
        case ACT_TMVS_NEON_LIGHT:
        case ACT_TMVS_FLOODLIGHTS:
        case ACT_TMVS_BLOOM:
        case ACT_TMVS_VOLUMETRIC:
        case ACT_TMVS_GOD_RAYS:
        case ACT_TMVS_HEADLIGHTS:
        case ACT_TMVS_NEON_TRAIL:
        case ACT_TMVS_NIGHT_DEPTH:
        case ACT_TMVS_BH_MOON:
        case ACT_TMVS_SKY_BRIGHT:
        case ACT_TMVS_SKY_ROT:
        case ACT_TMVS_FOG:
        case ACT_TMVS_RAIN:
        case ACT_TMVS_SNOW:
        case ACT_TMVS_SNOW_COVER:
        case ACT_TMVS_WETNESS:
        case ACT_TMVS_LIGHTNING:
        case ACT_TMVS_SPRAY:
        case ACT_TMVS_WEATHER_SOUND:
        case ACT_TMVS_WATER_CLARITY:
        case ACT_TMVS_EXPOSURE:
        case ACT_TMVS_CONTRAST:
        case ACT_TMVS_SATURATION:
        case ACT_TMVS_VIBRANCE:
        case ACT_TMVS_TEMPERATURE:
        case ACT_TMVS_SHARPEN:
        case ACT_RTX_GI:
        case ACT_RTX_REFL:
        case ACT_RTX_SHADOW:
        case ACT_RTX_RANGE:
        case ACT_TMVS_EXP_PUDDLES:
        case ACT_TMVS_EXP_REFL_STR:
        case ACT_TMVS_EXP_CLOUD_STR:
        case ACT_TMVS_EXP_MB_STR:
        case ACT_TMVS_EXP_DOF_STR:
        case ACT_TMVS_EXP_FLARE_STR:
        case ACT_TMVS_EXP_CA_STR:
        case ACT_TMVS_EXP_VIG_STR:
        case ACT_TMVS_EXP_GRAIN_STR:
        case ACT_CHAT_FADE_SEC:
        case ACT_CHAT_OPACITY:
        case ACT_CHAT_WIDTH:
        case ACT_MR_PT_WIDTH:
        case ACT_MR_PT_HEIGHT:
        case ACT_MR_PT_FEATHER:
        case ACT_MR_PT_OPACITY:
            return true;
        default:
            return false;
    }
}

bool IsModifierVK(int vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL;
}

uint8_t ReadCurrentMods() {
    uint8_t m = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) m |= KEYMOD_CTRL;
    if (GetAsyncKeyState(VK_MENU) & 0x8000)    m |= KEYMOD_ALT;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)   m |= KEYMOD_SHIFT;
    return m;
}

bool IsSrgbFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

DXGI_FORMAT ResolveTypedRtvFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        default: return fmt;
    }
}

bool IsTypelessFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           fmt == DXGI_FORMAT_B8G8R8X8_TYPELESS;
}

class SettingsStateBackup {
public:
    explicit SettingsStateBackup(ID3D11DeviceContext* ctx) : m_ctx(ctx) {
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
        m_ctx->PSGetConstantBuffers(0, 1, &m_psCb);
    }

    ~SettingsStateBackup() {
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
        m_ctx->PSSetConstantBuffers(0, 1, &m_psCb);
        if (m_psCb) m_psCb->Release();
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
    ID3D11Buffer* m_psCb = nullptr;
};

const wchar_t* GetPresetNameLoc(int idx, bool ru) {
    switch (((idx % 5) + 5) % 5) {
        case 0: return ru ? L"Салон LHD (левый руль)"  : L"Cockpit LHD (Left)";
        case 1: return ru ? L"Салон RHD (правый руль)" : L"Cockpit RHD (Right)";
        case 2: return ru ? L"Салон центр (Формула)"   : L"Cockpit Center";
        case 3: return ru ? L"Капот (Hood)"            : L"Hood / Bonnet";
        default:return ru ? L"По умолчанию (3-е лицо)" : L"Game Cam Default";
    }
}

const wchar_t* GetEditorUiModeLoc(int mode, bool ru) {
    switch (std::clamp(mode, 0, 3)) {
        case EDITOR_UI_WRIST: return ru ? L"Палитра на руке" : L"Wrist Palette";
        case EDITOR_UI_DESK:  return ru ? L"Наклонный пульт" : L"Desk Console";
        case EDITOR_UI_FULL:  return ru ? L"Полный экран"    : L"Full Overlay";
        default:              return ru ? L"Скрыт"           : L"Hidden";
    }
}

const wchar_t* GetMenuComboLoc(int combo, bool ru) {
    switch (std::clamp(combo, 0, VR_MENU_CTRL_COUNT - 1)) {
        case VR_MENU_CTRL_OFF:        return ru ? L"Отключено"             : L"Disabled";
        case VR_MENU_CTRL_BOTH_TRIGS: return ru ? L"Оба курка (L + R)"     : L"Both Triggers (L+R)";
        case VR_MENU_CTRL_Y_PLUS_B:   return ru ? L"Кнопки Y + B"          : L"Buttons Y + B";
        case VR_MENU_CTRL_X_PLUS_A:   return ru ? L"Кнопки X + A"          : L"Buttons X + A";
        case VR_MENU_CTRL_MENU_HOLD:  return ru ? L"Удерж. Menu (0.55с)"   : L"Hold Menu (0.55s)";
        case VR_MENU_CTRL_BOTH_GRIPS: return ru ? L"Оба хваты (L+R Grip)"  : L"Both Grips (L+R)";
        case VR_MENU_CTRL_BTN_A:      return ru ? L"Удерж. A (0.35с, тап=A)" : L"Hold A (0.35s, Tap=A)";
        case VR_MENU_CTRL_HOLD_A:     return ru ? L"Удерж. A (0.60с, тап=A)" : L"Hold A (0.60s, Tap=A)";
        default:                      return ru ? L"Удерж. A (0.35с, тап=A)" : L"Hold A (0.35s, Tap=A)";
    }
}

const wchar_t* GetCtrlBtnLoc(int btn, bool ru) {
    switch (std::clamp(btn, 0, VR_CTRL_BTN_COUNT - 1)) {
        case VR_CTRL_BTN_OFF:   return ru ? L"Откл."  : L"Off";
        case VR_CTRL_BTN_L3:    return L"L3";
        case VR_CTRL_BTN_R3:    return L"R3";
        case VR_CTRL_BTN_Y:     return L"Y";
        case VR_CTRL_BTN_X:     return L"X";
        case VR_CTRL_BTN_A:     return L"A";
        case VR_CTRL_BTN_B:     return L"B";
        case VR_CTRL_BTN_LGRIP: return ru ? L"Лев. хват (L-Grip)"  : L"L-Grip";
        case VR_CTRL_BTN_RGRIP: return ru ? L"Прав. хват (R-Grip)" : L"R-Grip";
        default:                return L"Off";
    }
}

const wchar_t* GetVignetteLoc(int mode, bool ru) {
    switch (std::clamp(mode, 0, 3)) {
        case VR_VIGNETTE_LOW:  return ru ? L"Слабая"  : L"Light";
        case VR_VIGNETTE_MED:  return ru ? L"Средняя" : L"Medium";
        case VR_VIGNETTE_HIGH: return ru ? L"Сильная" : L"Strong";
        default:               return ru ? L"Выкл"    : L"Off";
    }
}

const wchar_t* GetMirrorModeLoc(int mode, bool ru) {
    switch (std::clamp(mode, 0, VR_MIRROR_COUNT - 1)) {
        case VR_MIRROR_STABILIZED: return ru ? L"Стабильный"    : L"Stabilized";
        case VR_MIRROR_SINGLE_EYE: return ru ? L"Один глаз"     : L"Single Eye";
        case VR_MIRROR_RAW:        return ru ? L"Сырой (AER)"   : L"Raw (AER)";
        case VR_MIRROR_CINEMA:     return ru ? L"Кино (YouTube)" : L"Cinema (YouTube)";
        default:                   return ru ? L"Выключен"      : L"Off (Black)";
    }
}

const wchar_t* GetUpscalerModeLoc(int mode, bool ru) {
    switch (std::clamp(mode, 0, VR_UPSCALE_COUNT - 1)) {
        case VR_UPSCALE_FSR1: return L"AMD FSR 1.0";
        case VR_UPSCALE_NIS:  return L"NVIDIA NIS";
        default:              return ru ? L"Выкл / CAS" : L"Off / CAS";
    }
}

const wchar_t* GetTmvsIntensityLoc(int lvl, bool ru) {
    switch (std::clamp(lvl, 0, 3)) {
        case 0:  return ru ? L"Низкая" : L"Low";
        case 1:  return ru ? L"Средняя" : L"Medium";
        case 2:  return ru ? L"Высокая" : L"High";
        default: return ru ? L"Экстрим" : L"Extreme";
    }
}

const wchar_t* GetTmvsVrQualityLoc(int q, bool ru) {
    switch (std::clamp(q, 0, 2)) {
        case 0:  return ru ? L"Полное" : L"Full";
        case 1:  return ru ? L"Баланс VR" : L"Balanced VR";
        default: return ru ? L"Быстрое VR" : L"Fast VR";
    }
}

const wchar_t* GetTmvsSmaaLoc(int q, bool ru) {
    switch (std::clamp(q, 0, 3)) {
        case 0:  return ru ? L"Выкл" : L"Off";
        case 1:  return ru ? L"Средн." : L"Medium";
        case 2:  return ru ? L"Высок." : L"High";
        default: return ru ? L"Ультра" : L"Ultra";
    }
}

const wchar_t* GetTmvsSkyModeLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 5)) {
        case 1:  return ru ? L"Ясное небо" : L"Clear Sky";
        case 2:  return ru ? L"Звёздная ночь" : L"Starry Night";
        case 3:  return ru ? L"Чёрная дыра" : L"Black Hole";
        case 4:  return ru ? L"Сев. сияние" : L"Aurora";
        case 5:  return ru ? L"Мир-кольцо" : L"Ring World";
        default: return ru ? L"Игровое" : L"Game";
    }
}

const wchar_t* GetTmvsMoonModeLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 2)) {
        case 1:  return ru ? L"Чёрная дыра" : L"Black Hole";
        case 2:  return ru ? L"Выкл" : L"Off";
        default: return ru ? L"Игровая" : L"Game";
    }
}

const wchar_t* GetTmvsWaterLookLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 3)) {
        case 0:  return ru ? L"Игровая" : L"Game";
        case 1:  return ru ? L"Прозрачная" : L"Clear";
        case 2:  return ru ? L"Зеркальная" : L"Reflective";
        default: return ru ? L"Спокойная" : L"Calm";
    }
}

const wchar_t* GetTmvsToneCurveLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 3)) {
        case 0:  return ru ? L"Движок" : L"Engine";
        case 2:  return L"ACES";
        case 3:  return L"AgX";
        default: return L"TMVS";
    }
}

const wchar_t* GetTmvsDebugViewLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 7)) {
        case 1:  return ru ? L"Глубина" : L"Depth";
        case 2:  return ru ? L"Нормали" : L"Normals";
        case 3:  return L"AO";
        case 4:  return ru ? L"Тени солнца" : L"Sun Shadows";
        case 5:  return ru ? L"Лучи света" : L"God Rays";
        case 6:  return L"Bloom";
        case 7:  return ru ? L"Длинные тени" : L"Long Shadows";
        default: return ru ? L"Выкл" : L"Off";
    }
}

const wchar_t* GetTmvsViewDistLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 4)) {
        case 1:  return L"1500 m";
        case 2:  return L"1000 m";
        case 3:  return L"700 m";
        case 4:  return L"500 m";
        default: return ru ? L"Игра" : L"Game";
    }
}

const wchar_t* GetTmvsBlockDetailLoc(int m, bool ru) {
    switch (std::clamp(m, 0, 4)) {
        case 1:  return L"1.5x";
        case 2:  return L"2x";
        case 3:  return L"4x";
        case 4:  return L"Max";
        default: return ru ? L"Игра" : L"Game";
    }
}

const wchar_t* GetCtrlProfileLoc(int prof, bool ru) {
    switch (std::clamp(prof, 0, VR_CTRL_PROF_COUNT - 1)) {
        case VR_CTRL_PROF_OCULUS_TOUCH: return L"Oculus Touch";
        case VR_CTRL_PROF_PICO:         return L"Pico 4 / Neo 3";
        case VR_CTRL_PROF_VALVE_INDEX:  return L"Valve Index";
        case VR_CTRL_PROF_HTC_VIVE:     return L"HTC Vive";
        case VR_CTRL_PROF_WMR_REVERB:   return L"HP Reverb / WMR";
        default:                        return ru ? L"Автоопределение" : L"Auto Detect";
    }
}

const wchar_t* GetHotkeyLabelLoc(int action, bool ru) {
    switch (action) {
        case HK_TOGGLE_MENU:       return ru ? L"Открыть / закрыть меню VR" : L"Toggle VR Menu";
        case HK_CYCLE_RES:         return ru ? L"Разрешение VR (цикл)"      : L"Cycle VR Resolution";
        case HK_TOGGLE_HANDEDNESS: return ru ? L"Камера: Салон / Стандарт"  : L"Camera: Cockpit / Default";
        case HK_RECENTER:          return ru ? L"Рецентрировать VR"         : L"Recenter VR Pose";
        case HK_TOGGLE_QUAD:       return ru ? L"Режим 6DoF / Киноэкран"    : L"Toggle 6DoF / Quad";
        case HK_CYCLE_PRESET:      return ru ? L"Пресет камеры (след.)"     : L"Next Camera Preset";
        case HK_CYCLE_HORIZON:     return ru ? L"Фикс. горизонта (цикл)"    : L"Cycle Horizon Lock";
        case HK_TOGGLE_HUD_LOCK:   return ru ? L"HUD: кабина / взгляд"      : L"HUD: Cockpit / Head";
        case HK_SEAT_LEFT:         return ru ? L"Камера влево (X-)"         : L"Seat Left (X-)";
        case HK_SEAT_RIGHT:        return ru ? L"Камера вправо (X+)"        : L"Seat Right (X+)";
        case HK_SEAT_UP:           return ru ? L"Камера вверх (Y+)"         : L"Seat Up (Y+)";
        case HK_SEAT_DOWN:         return ru ? L"Камера вниз (Y-)"          : L"Seat Down (Y-)";
        case HK_SEAT_FWD:          return ru ? L"Камера вперёд (Z+)"        : L"Seat Forward (Z+)";
        case HK_SEAT_BACK:         return ru ? L"Камера назад (Z-)"         : L"Seat Back (Z-)";
        case HK_SEAT_RESET:        return ru ? L"Сброс смещения X/Y/Z"      : L"Reset Seat Offset";
        case HK_PEEK_HUD:          return ru ? L"Выглянуть на HUD/чат (удерж.)" : L"Peek HUD & Chat (Hold)";
        case HK_TAKE_PHOTO:        return ru ? L"Сделать чистое фото (PNG)"   : L"Take Clean Photo (PNG)";
        default:                   return L"";
    }
}

const wchar_t* GetSmAimModeLoc(int mode, bool ru) {
    switch (mode) {
        case SM_AIM_HAND:    return ru ? L"Правая рука"     : L"Right Hand";
        case SM_AIM_HEAD:    return ru ? L"Голова (HMD)"    : L"Head (HMD)";
        case SM_AIM_CLASSIC: return ru ? L"Классика (Мышь)" : L"Classic (Mouse)";
        default:             return ru ? L"Правая рука"     : L"Right Hand";
    }
}

const wchar_t* GetSmTurnModeLoc(int mode, bool ru) {
    switch (mode) {
        case SM_TURN_SNAP_30: return ru ? L"Щелчок 30°" : L"Snap 30°";
        case SM_TURN_SNAP_45: return ru ? L"Щелчок 45°" : L"Snap 45°";
        case SM_TURN_SMOOTH:  return ru ? L"Плавный"    : L"Smooth";
        case SM_TURN_OFF:     return ru ? L"Выкл"       : L"Off";
        default:              return ru ? L"Плавный"    : L"Smooth";
    }
}

const wchar_t* GetSmMoveBasisLoc(int basis, bool ru) {
    switch (basis) {
        case SM_MOVE_HEAD:      return ru ? L"По взгляду HMD" : L"HMD Look";
        case SM_MOVE_LEFT_HAND: return ru ? L"По левой руке" : L"Left Hand";
        case SM_MOVE_AIM:       return ru ? L"По прицелу"    : L"Aim Forward";
        default:                return ru ? L"По взгляду HMD" : L"HMD Look";
    }
}

const wchar_t* GetSmCtrlBindLoc(int bind, bool ru) {
    switch (bind) {
        case SM_BTN_RT:    return ru ? L"RT (Курок R)"  : L"RT (Trigger)";
        case SM_BTN_LT:    return ru ? L"LT (Курок L)"  : L"LT (Trigger)";
        case SM_BTN_RGRIP: return ru ? L"R Grip (Прав.)": L"R Grip";
        case SM_BTN_LGRIP: return ru ? L"L Grip (Лев.)" : L"L Grip";
        case SM_BTN_A:     return ru ? L"Кнопка A"      : L"Button A";
        case SM_BTN_B:     return ru ? L"Кнопка B"      : L"Button B";
        case SM_BTN_X:     return ru ? L"Кнопка X"      : L"Button X";
        case SM_BTN_Y:     return ru ? L"Кнопка Y"      : L"Button Y";
        case SM_BTN_L3:    return ru ? L"L3 (Стик L)"   : L"L3 (Click)";
        case SM_BTN_R3:    return ru ? L"R3 (Стик R)"   : L"R3 (Click)";
        default:           return ru ? L"Выкл"          : L"Off";
    }
}

const wchar_t* GetSmHudAnchorLoc(int anchor, bool ru) {
    switch (anchor) {
        case SM_HUD_ANCHOR_LEFT_WRIST: return ru ? L"Лев. запястье" : L"Left Wrist";
        case SM_HUD_ANCHOR_RIGHT_HAND: return ru ? L"Оружие (Прав.)" : L"Weapon Hand";
        case SM_HUD_ANCHOR_HEAD:
        default:                       return ru ? L"Визор (Голова)" : L"Head Visor";
    }
}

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

} // namespace

VRSettingsUI& VRSettingsUI::Get() {
    static VRSettingsUI inst;
    return inst;
}

bool VRSettingsUI::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context) return false;
    std::lock_guard<std::mutex> lock(m_uiMutex);
    if (m_device == device && m_context == context && m_vs && m_ps && m_tex) {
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
        if (m_device) { m_device->Release(); m_device = nullptr; }
        return false;
    }
    m_dirty.store(true, std::memory_order_release);
    return true;
}

void VRSettingsUI::Shutdown() {
    HWND prevHwnd = nullptr;
    WNDPROC origProc = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_hwndMutex);
        prevHwnd = m_attachedHwnd;
        origProc = m_origWndProc;
        m_attachedHwnd = nullptr;
        m_origWndProc = nullptr;
    }
    if (prevHwnd && origProc && IsWindow(prevHwnd)) {
        LONG_PTR cur = GetWindowLongPtrW(prevHwnd, GWLP_WNDPROC);
        if (cur == reinterpret_cast<LONG_PTR>(StaticWndProc)) {
            SetWindowLongPtrW(prevHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origProc));
        }
    }

    std::lock_guard<std::mutex> lock(m_uiMutex);
    m_open.store(false, std::memory_order_release);
    m_capturingAction.store(-1, std::memory_order_release);
    ReleaseD3DResources();
    ReleaseGdiResources();
    if (m_context) { m_context->Release(); m_context = nullptr; }
    if (m_device) { m_device->Release(); m_device = nullptr; }
}

void VRSettingsUI::AttachWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    std::lock_guard<std::mutex> lock(m_hwndMutex);
    if (m_attachedHwnd == hwnd) return;

    if (m_attachedHwnd && m_origWndProc && IsWindow(m_attachedHwnd)) {
        LONG_PTR cur = GetWindowLongPtrW(m_attachedHwnd, GWLP_WNDPROC);
        if (cur == reinterpret_cast<LONG_PTR>(StaticWndProc)) {
            SetWindowLongPtrW(m_attachedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(m_origWndProc));
        }
    }
    m_attachedHwnd = nullptr;
    m_origWndProc = nullptr;

    WNDPROC orig = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(StaticWndProc)));
    if (orig && orig != StaticWndProc) {
        m_attachedHwnd = hwnd;
        m_origWndProc = orig;
        LOG("VRSettingsUI subclassed game window %p", hwnd);
    }
}

void VRSettingsUI::SetOpen(bool open) {
    const bool prev = m_open.exchange(open, std::memory_order_acq_rel);
    if (prev != open) {
        std::lock_guard<std::mutex> lock(m_uiMutex);
        if (open) {
            const int curGame = GameHooks::IsInShootMania() ? 1 : (GameHooks::IsInRace() ? 0 : -1);
            if (curGame >= 0 && curGame != m_lastAutoGameMode) {
                m_page = PAGE_QUICK;
                m_scrollY = 0;
                m_lastAutoGameMode = curGame;
            }
        }
        m_capturingAction.store(-1, std::memory_order_release);
        m_hoverWidgetId = -1;
        m_hoverTipWidgetId = -1;
        m_pressedWidgetId = -1;
        m_vrRepeatWidgetId = -1;
        m_prevVrTrig = false;
        m_vrPtrValid = false;
        m_mousePtrValid = false;
        m_hasDeskCursorPt = false;
        m_lastScrollQpcMs = 0;
        m_dirty.store(true, std::memory_order_release);
    }
}

bool VRSettingsUI::ToggleOpen() {
    bool next = !m_open.load(std::memory_order_acquire);
    SetOpen(next);
    return next;
}

bool VRSettingsUI::WasKeyCaptureJustFinished() const {
    const ULONGLONG fin = m_captureFinishMs.load(std::memory_order_acquire);
    if (fin == 0) return false;
    return (GetTickCount64() - fin) < 300;
}

bool VRSettingsUI::InitGdiResources() {
    if (m_dibDC && m_dibBitmap && m_dibPixels) return true;
    ReleaseGdiResources();

    m_dibDC = CreateCompatibleDC(nullptr);
    if (!m_dibDC) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(kWidth);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(kHeight); // Top-down BGRA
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
    m_fontTitle   = makeFont(21, FW_BOLD);
    m_fontTab     = makeFont(15, FW_SEMIBOLD);
    m_fontRow     = makeFont(15, FW_NORMAL);
    m_fontSection = makeFont(13, FW_BOLD);
    m_fontSmall   = makeFont(13, FW_NORMAL);
    return true;
}

void VRSettingsUI::ReleaseGdiResources() {
    if (m_fontSmall)   { DeleteObject(m_fontSmall);   m_fontSmall = nullptr; }
    if (m_fontSection) { DeleteObject(m_fontSection); m_fontSection = nullptr; }
    if (m_fontRow)     { DeleteObject(m_fontRow);     m_fontRow = nullptr; }
    if (m_fontTab)     { DeleteObject(m_fontTab);     m_fontTab = nullptr; }
    if (m_fontTitle)   { DeleteObject(m_fontTitle);   m_fontTitle = nullptr; }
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

bool VRSettingsUI::InitD3DResources() {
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
    if (!compile(g_settingsVS, "TM2VR_SettingsVS", "vs_5_0", &vsB)) return false;
    if (!compile(g_settingsPS, "TM2VR_SettingsPS", "ps_5_0", &psB)) {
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

    D3D11_BLEND_DESC bdAlpha{};
    bdAlpha.RenderTarget[0].BlendEnable = TRUE;
    bdAlpha.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bdAlpha.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bdAlpha.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bdAlpha.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bdAlpha.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bdAlpha.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bdAlpha.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&bdAlpha, &m_blendAlpha))) return false;

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(SettingsCBData);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_device->CreateBuffer(&cbd, nullptr, &m_cb))) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kWidth;
    td.Height = kHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_tex))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (FAILED(m_device->CreateShaderResourceView(m_tex, &srvd, &m_srvSrgb))) return false;

    srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (FAILED(m_device->CreateShaderResourceView(m_tex, &srvd, &m_srvUnorm))) return false;

    return true;
}

void VRSettingsUI::ReleaseD3DResources() {
    if (m_srvUnorm)     { m_srvUnorm->Release(); m_srvUnorm = nullptr; }
    if (m_srvSrgb)      { m_srvSrgb->Release(); m_srvSrgb = nullptr; }
    if (m_tex)          { m_tex->Release(); m_tex = nullptr; }
    if (m_cb)           { m_cb->Release(); m_cb = nullptr; }
    if (m_blendAlpha)   { m_blendAlpha->Release(); m_blendAlpha = nullptr; }
    if (m_blendReplace) { m_blendReplace->Release(); m_blendReplace = nullptr; }
    if (m_dss)          { m_dss->Release(); m_dss = nullptr; }
    if (m_rs)           { m_rs->Release(); m_rs = nullptr; }
    if (m_sampler)      { m_sampler->Release(); m_sampler = nullptr; }
    if (m_ps)           { m_ps->Release(); m_ps = nullptr; }
    if (m_vs)           { m_vs->Release(); m_vs = nullptr; }
}

void VRSettingsUI::SetStatusLocked(const std::wstring& msg) {
    m_statusMsg = msg;
    m_statusMsgMs = GetTickCount64();
    m_dirty.store(true, std::memory_order_release);
}

int VRSettingsUI::HitTestLocked(int px, int py) const {
    for (size_t i = m_widgets.size(); i > 0; --i) {
        const Widget& w = m_widgets[i - 1];
        if (!w.isButton) continue;
        if (px >= w.rc.left && px < w.rc.right && py >= w.rc.top && py < w.rc.bottom) {
            return w.id;
        }
    }
    return -1;
}

int VRSettingsUI::HitTestTipLocked(int px, int py) const {
    for (size_t i = m_widgets.size(); i > 0; --i) {
        const Widget& w = m_widgets[i - 1];
        if (!w.tipRu && !w.tipEn) continue;
        if (px >= w.rc.left && px < w.rc.right && py >= w.rc.top && py < w.rc.bottom) {
            return w.id;
        }
    }
    return -1;
}

bool VRSettingsUI::CompleteKeyCaptureLocked(int vk, uint8_t mods) {
    const int act = m_capturingAction.load(std::memory_order_acquire);
    if (act < 0 || act >= HK_COUNT) return false;

    bool ru = false;
    wchar_t keyTxt[64] = {};
    if (vk == VK_ESCAPE) {
        m_capturingAction.store(-1, std::memory_order_release);
        m_captureFinishMs.store(GetTickCount64(), std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            ru = IsRussianUiEffective(GetVRConfig().uiLanguage);
        }
        SetStatusLocked(ru ? L"Назначение клавиши отменено" : L"Keybind cancelled");
        m_dirty.store(true, std::memory_order_release);
        return true;
    }

    KeyBind nextKb{ vk, mods };
    const bool clearBind = (mods == KEYMOD_NONE && (vk == VK_BACK || vk == VK_DELETE));
    if (clearBind) {
        nextKb = { 0, 0 };
    }

    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        cfg.keybinds[act] = nextKb;
        ru = IsRussianUiEffective(cfg.uiLanguage);
        SaveVRConfigUnlocked(cfg);
    }

    m_capturingAction.store(-1, std::memory_order_release);
    m_captureFinishMs.store(GetTickCount64(), std::memory_order_release);

    if (clearBind) {
        SetStatusLocked(ru ? L"Бинд очищен" : L"Keybind cleared");
    } else {
        FormatKeyBindW(nextKb, keyTxt, sizeof(keyTxt) / sizeof(keyTxt[0]));
        wchar_t msg[128] = {};
        swprintf_s(msg, ru ? L"Назначено: %ls" : L"Bound: %ls", keyTxt);
        SetStatusLocked(msg);
    }
    m_dirty.store(true, std::memory_order_release);
    return true;
}

void VRSettingsUI::ExecuteWidgetActionLocked(int action, int param, bool& outNeedRecenter, int& outStartReposMode) {
    outNeedRecenter = false;
    outStartReposMode = 0;
    if (action == ACT_NONE) return;

    if (action != ACT_START_BIND && m_capturingAction.load(std::memory_order_acquire) >= 0) {
        m_capturingAction.store(-1, std::memory_order_release);
        m_captureFinishMs.store(GetTickCount64(), std::memory_order_release);
    }

    if (action == ACT_CLOSE) {
        m_open.store(false, std::memory_order_release);
        m_capturingAction.store(-1, std::memory_order_release);
        m_hoverWidgetId = -1;
        m_hoverTipWidgetId = -1;
        m_pressedWidgetId = -1;
        m_vrRepeatWidgetId = -1;
        m_dirty.store(true, std::memory_order_release);
        return;
    }
    if (action == ACT_SET_PAGE) {
        m_page = std::clamp(param, 0, PAGE_COUNT - 1);
        m_scrollY = 0;
        m_maxScrollY = 0;
        m_hoverWidgetId = -1;
        m_hoverTipWidgetId = -1;
        m_dirty.store(true, std::memory_order_release);
        return;
    }
    if (action == ACT_SHADERS_SUBTAB) {
        m_shaderSubTab = std::clamp(param, 0, 3);
        m_scrollY = 0;
        m_maxScrollY = 0;
        m_hoverWidgetId = -1;
        m_hoverTipWidgetId = -1;
        m_dirty.store(true, std::memory_order_release);
        return;
    }
    if (action == ACT_SCROLL_STEP) {
        if (m_maxScrollY > 0) {
            const int nextS = std::clamp(m_scrollY + param, 0, m_maxScrollY);
            if (nextS != m_scrollY) {
                m_scrollY = nextS;
                m_dirty.store(true, std::memory_order_release);
            }
        }
        return;
    }
    if (action == ACT_START_BIND) {
        if (param >= 0 && param < HK_COUNT) {
            m_capturingAction.store(param, std::memory_order_release);
            m_captureStartMs.store(GetTickCount64(), std::memory_order_release);
            bool ru = false;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                ru = IsRussianUiEffective(GetVRConfig().uiLanguage);
            }
            SetStatusLocked(ru
                ? L"Нажмите клавишу (Ctrl/Alt/Shift + клавиша) | Esc: отмена | Del: отвязать"
                : L"Press a key (Ctrl/Alt/Shift + key) | Esc: cancel | Del: clear");
        }
        return;
    }

    bool ru = false;
    std::wstring savedNote;
    bool postSaveModeLook = false;
    bool postRandomLook = false;
    bool postClearModeLook = false;
    int  postQuickPhotoSky = -1;
    bool postApplyQuickStylePair = false;
    int  postQuickStyleVal = VR_RTX_STYLE_PHOTOREAL;
    bool postPushRtx = false;
    VRRtxSettings postRtxSettings{};
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        ru = IsRussianUiEffective(cfg.uiLanguage);

        switch (action) {
            case ACT_SET_LANG: {
                cfg.uiLanguage = std::clamp(param, 1, 2);
                ru = IsRussianUiEffective(cfg.uiLanguage);
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Язык: Русский" : L"Language: English";
                break;
            }
            case ACT_SET_UI_MODE: {
                cfg.uiSimpleMode = (param < 0) ? !cfg.uiSimpleMode : (param != 0);
                SaveVRConfigUnlocked(cfg);
                m_scrollY = 0;
                savedNote = cfg.uiSimpleMode
                    ? (ru ? L"Режим меню: Базовый (скрыты редкие и сложные параметры)"
                          : L"Menu Mode: Simple (showing essential VR settings)")
                    : (ru ? L"Режим меню: Все опции (полный контроль)"
                          : L"Menu Mode: All (showing all advanced & experimental options)");
                break;
            }
            case ACT_APPLY_QUICK_PRESET: {
                if (param == 0) {
                    // Comfort preset
                    cfg.stereoMethod = VR_STEREO_DUAL_EYE;
                    cfg.nativeVrResolution = true;
                    cfg.vrResolutionScale = 1.00f;
                    cfg.horizonLock = 0.70f;
                    cfg.comfortVignette = VR_VIGNETTE_MED;
                    cfg.comfortFadeTransitions = true;
                    cfg.driveSteerMode = VR_STEER_THUMBSTICK;
                    cfg.smTurnMode = SM_TURN_SNAP_45;
                    cfg.gForceHeadStrength = 0.0f;
                    cfg.lookToApexStrength = 0.0f;
                    cfg.vrUpscalerMode = VR_UPSCALE_OFF_CAS;
                    cfg.fovCropScale = 1.00f;
                    cfg.enableRearviewMirror = false;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    OpenXRManager::Get().ResetNativeResRuntimeOk();
                    SaveVRConfigUnlocked(cfg);
                    savedNote = ru ? L"Пресет 'Комфорт' применён (горизонт 70%, виньетка, щелчки 45°)"
                                   : L"Applied 'Comfort' preset (70% horizon lock, vignette, 45° snap turn)";
                } else if (param == 1) {
                    // Balanced preset
                    cfg.stereoMethod = VR_STEREO_DUAL_EYE;
                    cfg.nativeVrResolution = true;
                    cfg.vrResolutionScale = 1.00f;
                    cfg.horizonLock = 0.00f;
                    cfg.comfortVignette = VR_VIGNETTE_OFF;
                    cfg.comfortFadeTransitions = false;
                    cfg.disableCarGlassReflections = true;
                    cfg.fixCockpitAutoExposure = true;
                    cfg.fixDistantCarShadows = true;
                    cfg.enableDrivingHaptics = true;
                    cfg.smTurnMode = SM_TURN_SMOOTH;
                    cfg.smEnableWeaponRecoil = true;
                    cfg.smEnableCombatHaptics = true;
                    cfg.vrUpscalerMode = VR_UPSCALE_OFF_CAS;
                    cfg.fovCropScale = 1.00f;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    OpenXRManager::Get().ResetNativeResRuntimeOk();
                    SaveVRConfigUnlocked(cfg);
                    savedNote = ru ? L"Пресет 'Баланс' применён (Dual-Eye, 1.00x, полный эффект VR)"
                                   : L"Applied 'Balanced' preset (Dual-Eye, 1.00x, full immersion)";
                } else {
                    // Max FPS preset
                    cfg.stereoMethod = VR_STEREO_DUAL_EYE;
                    cfg.nativeVrResolution = true;
                    cfg.vrResolutionScale = 0.85f;
                    cfg.vrUpscalerMode = VR_UPSCALE_FSR1;
                    cfg.casSharpening = 0.40f;
                    cfg.fovCropScale = 0.85f;
                    cfg.enableXrDepthSubmit = true;
                    cfg.enableRearviewMirror = false;
                    cfg.disableVsync = true;
                    OpenXRManager::Get().ResetNativeResRuntimeOk();
                    SaveVRConfigUnlocked(cfg);
                    savedNote = ru ? L"Пресет 'Макс. FPS' применён (0.85x + FSR 1.0 + обрезка FOV 85%)"
                                   : L"Applied 'Max FPS' preset (0.85x + FSR 1.0 + 85% FOV crop)";
                }
                break;
            }
            case ACT_PRESET_STEP: {
                int nextP = ((cfg.presetIndex + param) % 5 + 5) % 5;
                SetSeatPresetUnlocked(cfg, nextP);
                savedNote = GetPresetNameLoc(cfg.presetIndex, ru);
                break;
            }
            case ACT_TOGGLE_HANDEDNESS: {
                ToggleCockpitVsDefaultUnlocked(cfg);
                savedNote = GetPresetNameLoc(cfg.presetIndex, ru);
                break;
            }
            case ACT_OFFSET_X: {
                cfg.offsetX = std::clamp(std::roundf((cfg.offsetX + param * 0.05f) * 100.0f) / 100.0f, -2.5f, 2.5f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_OFFSET_Y: {
                cfg.offsetY = std::clamp(std::roundf((cfg.offsetY + param * 0.05f) * 100.0f) / 100.0f, -2.0f, 5.0f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_OFFSET_Z: {
                cfg.offsetZ = std::clamp(std::roundf((cfg.offsetZ + param * 0.05f) * 100.0f) / 100.0f, -10.0f, 5.0f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_OFFSET: {
                cfg.offsetX = cfg.offsetY = cfg.offsetZ = 0.0f;
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Смещение камеры сброшено" : L"Seat offset reset";
                break;
            }
            case ACT_RESET_CAR_PROFILE: {
                ResetActiveCarProfileUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                std::wstring profW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
                wchar_t msg[128] = {};
                swprintf_s(msg, ru ? L"Профиль [%ls] сброшен по умолчанию" : L"Reset car profile [%ls]", profW.c_str());
                savedNote = msg;
                break;
            }
            case ACT_EXPORT_CAR_PROFILES: {
                int n = ExportCarProfilesUnlocked(cfg);
                wchar_t msg[128] = {};
                if (n < 0) {
                    savedNote = ru ? L"Ошибка записи файла cars_profiles.ini" : L"Failed to write cars_profiles.ini";
                } else {
                    swprintf_s(msg, ru ? L"Экспортировано профилей: %d (cars_profiles.ini)"
                                       : L"Exported %d car profiles (cars_profiles.ini)", n);
                    savedNote = msg;
                }
                break;
            }
            case ACT_IMPORT_CAR_PROFILES: {
                int n = ImportCarProfilesUnlocked(cfg);
                wchar_t msg[128] = {};
                if (n < 0) {
                    savedNote = ru ? L"Файл Documents\\Maniaplanet\\cars_profiles.ini не найден"
                                   : L"File Documents\\Maniaplanet\\cars_profiles.ini not found";
                } else if (n == 0) {
                    savedNote = ru ? L"Профили в cars_profiles.ini не найдены"
                                   : L"No car profiles found in cars_profiles.ini";
                } else {
                    swprintf_s(msg, ru ? L"Импортировано профилей: %d (cars_profiles.ini)"
                                       : L"Imported %d car profiles (cars_profiles.ini)", n);
                    savedNote = msg;
                }
                break;
            }
            case ACT_HORIZON_STEP: {
                cfg.horizonLock = std::clamp(std::roundf((cfg.horizonLock + param * 0.05f) * 100.0f) / 100.0f, 0.0f, 1.0f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_ADAPTIVE_HORIZON: {
                cfg.adaptiveHorizon = !cfg.adaptiveHorizon;
                if (cfg.adaptiveHorizon && cfg.horizonLock < 0.05f) {
                    cfg.horizonLock = 0.65f;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.adaptiveHorizon
                    ? (ru ? L"Адаптивный горизонт: ВКЛ" : L"Adaptive Horizon: ON")
                    : (ru ? L"Адаптивный горизонт: ВЫКЛ" : L"Adaptive Horizon: OFF");
                break;
            }
            case ACT_TOGGLE_GLASS: {
                cfg.disableCarGlassReflections = !cfg.disableCarGlassReflections;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.disableCarGlassReflections
                    ? (ru ? L"Стёкла в салоне скрыты" : L"Car glass hidden in cockpit")
                    : (ru ? L"Стёкла в салоне включены" : L"Car glass visible");
                break;
            }
            case ACT_TOGGLE_COCKPIT_EXP_FIX: {
                cfg.fixCockpitAutoExposure = !cfg.fixCockpitAutoExposure;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.fixCockpitAutoExposure
                    ? (ru ? L"Анти-пересвет салона: ВКЛ" : L"Cockpit exposure fix: ON")
                    : (ru ? L"Анти-пересвет салона: ВЫКЛ" : L"Cockpit exposure fix: OFF");
                break;
            }
            case ACT_COCKPIT_EXP_BIAS: {
                cfg.cockpitExposureBias = std::clamp(std::roundf((cfg.cockpitExposureBias + param * 0.10f) * 100.0f) / 100.0f, -1.50f, 1.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_DISTANT_CAR_SHADOWS: {
                cfg.fixDistantCarShadows = !cfg.fixDistantCarShadows;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.fixDistantCarShadows
                    ? (ru ? L"Тени дальних машин: ВКЛ" : L"Distant car shadows: ON")
                    : (ru ? L"Тени дальних машин: ВЫКЛ" : L"Distant car shadows: OFF");
                break;
            }
            case ACT_CAR_SHADOW_DIST_SCALE: {
                cfg.carShadowDistScale = std::clamp(std::roundf((cfg.carShadowDistScale + param * 0.25f) * 100.0f) / 100.0f, 1.00f, 4.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_WORLD_SCALE: {
                cfg.worldScale = std::clamp(std::roundf((cfg.worldScale + param * 0.05f) * 100.0f) / 100.0f, 0.25f, 2.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_IPD_SCALE: {
                cfg.ipdScale = std::clamp(std::roundf((cfg.ipdScale + param * 0.05f) * 100.0f) / 100.0f, 0.25f, 2.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RECENTER_VR: {
                outNeedRecenter = true;
                savedNote = ru ? L"VR-поза рецентрирована" : L"VR pose recentered";
                break;
            }
            case ACT_FORCE_MODE: {
                cfg.forceMode = (cfg.forceMode == VR_FORCE_QUAD) ? VR_FORCE_AUTO : VR_FORCE_QUAD;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_STEREO_METHOD: {
                cfg.stereoMethod = (cfg.stereoMethod == VR_STEREO_DUAL_EYE) ? VR_STEREO_AER : VR_STEREO_DUAL_EYE;
                SaveVRConfigUnlocked(cfg);
                savedNote = (cfg.stereoMethod == VR_STEREO_DUAL_EYE)
                    ? (ru ? L"Метод стерео: Оба глаза (синхронно)" : L"Stereo Method: Dual-Eye (Sync)")
                    : (ru ? L"Метод стерео: По очереди (AER)" : L"Stereo Method: Alternate Eye (AER)");
                break;
            }
            case ACT_TOGGLE_NATIVE_RES: {
                cfg.nativeVrResolution = !cfg.nativeVrResolution;
                if (cfg.nativeVrResolution) {
                    OpenXRManager::Get().ResetNativeResRuntimeOk();
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.nativeVrResolution
                    ? (ru ? L"Нативное разрешение VR: ВКЛ" : L"Native VR Resolution: ON")
                    : (ru ? L"Нативное разрешение VR: ВЫКЛ" : L"Native VR Resolution: OFF");
                break;
            }
            case ACT_RES_SCALE: {
                static const float kSteps[] = { 0.75f, 0.85f, 1.00f, 1.15f, 1.25f, 1.40f };
                int best = 2;
                float bestDiff = 99.0f;
                for (int i = 0; i < 6; ++i) {
                    float d = std::fabs(cfg.vrResolutionScale - kSteps[i]);
                    if (d < bestDiff) { bestDiff = d; best = i; }
                }
                int nextIdx = std::clamp(best + param, 0, 5);
                cfg.vrResolutionScale = kSteps[nextIdx];
                cfg.nativeVrResolution = true;
                OpenXRManager::Get().ResetNativeResRuntimeOk();
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_SQUARE_ASPECT: {
                cfg.vrSquareAspectRender = !cfg.vrSquareAspectRender;
                if (cfg.vrSquareAspectRender) {
                    cfg.nativeVrResolution = true;
                    OpenXRManager::Get().ResetNativeResRuntimeOk();
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.vrSquareAspectRender
                    ? (ru ? L"Формат рендера VR: Квадрат 1:1 (+FPS)" : L"VR Render Aspect: Native 1:1 (+FPS)")
                    : (ru ? L"Формат рендера VR: 16:9 Классика" : L"VR Render Aspect: 16:9 Classic");
                break;
            }
            case ACT_TOGGLE_REUSE_PSSM: {
                cfg.reuseDualEyePssm = !cfg.reuseDualEyePssm;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.reuseDualEyePssm
                    ? (ru ? L"Общие тени PSSM (2 гл.): ВКЛ" : L"Shared Dual-Eye PSSM: ON")
                    : (ru ? L"Общие тени PSSM (2 гл.): ВЫКЛ" : L"Shared Dual-Eye PSSM: OFF");
                break;
            }
            case ACT_TOGGLE_HUD_LOCK: {
                cfg.hudHeadLocked = !cfg.hudHeadLocked;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HUD_DIST: {
                cfg.hudDistance = std::clamp(std::roundf((cfg.hudDistance + param * 0.05f) * 100.0f) / 100.0f, 0.80f, 5.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HUD_WIDTH: {
                cfg.hudWidth = std::clamp(std::roundf((cfg.hudWidth + param * 0.05f) * 100.0f) / 100.0f, 0.60f, 5.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HUD_HEIGHT: {
                cfg.hudHeightOffset = std::clamp(std::roundf((cfg.hudHeightOffset + param * 0.02f) * 100.0f) / 100.0f, -1.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_EDITOR_UI_MODE: {
                cfg.editorUiMode = ((cfg.editorUiMode + param) % 4 + 4) % 4;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_PAINTER_UI_MODE: {
                cfg.painterUiMode = ((cfg.painterUiMode + param) % 4 + 4) % 4;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_CTRL_MENU_SHOW: {
                cfg.showControllersInMenu = !cfg.showControllersInMenu;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_VSYNC: {
                cfg.disableVsync = !cfg.disableVsync;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_EDITOR_HINTS: {
                cfg.showEditorHints = !cfg.showEditorHints;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_VIGNETTE_STEP: {
                cfg.comfortVignette = ((cfg.comfortVignette + param) % 4 + 4) % 4;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_COMFORT_FADE: {
                cfg.comfortFadeTransitions = !cfg.comfortFadeTransitions;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.comfortFadeTransitions
                    ? (ru ? L"Плавное затемнение при переходах: ВКЛ" : L"Smooth fade on transitions: ON")
                    : (ru ? L"Плавное затемнение при переходах: ВЫКЛ" : L"Smooth fade on transitions: OFF");
                break;
            }
            case ACT_MIRROR_MODE: {
                cfg.desktopMirrorMode = ((cfg.desktopMirrorMode + param) % VR_MIRROR_COUNT + VR_MIRROR_COUNT) % VR_MIRROR_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MIRROR_ZOOM: {
                cfg.desktopMirrorZoom = std::clamp(std::roundf((cfg.desktopMirrorZoom + param * 0.05f) * 100.0f) / 100.0f, 1.00f, 1.40f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_MIRROR_CROP: {
                cfg.desktopMirrorCrop16x9 = !cfg.desktopMirrorCrop16x9;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.desktopMirrorCrop16x9
                    ? (ru ? L"Кроп зеркала 16:9: ВКЛ" : L"Mirror 16:9 Crop: ON")
                    : (ru ? L"Кроп зеркала 16:9: ВЫКЛ" : L"Mirror 16:9 Crop: OFF");
                break;
            }
            case ACT_TOGGLE_HIDE_MENU_MIRROR: {
                cfg.hideMenuOnMirror = !cfg.hideMenuOnMirror;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.hideMenuOnMirror
                    ? (ru ? L"Меню VR скрыто на мониторе" : L"VR menu hidden on monitor")
                    : (ru ? L"Меню VR видно на мониторе" : L"VR menu visible on monitor");
                break;
            }
            case ACT_SCREEN_CURVE_STEP: {
                cfg.screenCurveDeg = std::clamp(std::roundf(cfg.screenCurveDeg + param * 5.0f), 0.0f, 70.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HUD_2D_OPACITY_STEP: {
                cfg.hud2dOpacity = std::clamp(std::roundf((cfg.hud2dOpacity + param * 0.05f) * 100.0f) / 100.0f, 0.20f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_STEER_NONLIN_STEP: {
                cfg.steerNonLinearity = std::clamp(std::roundf((cfg.steerNonLinearity + param * 0.10f) * 100.0f) / 100.0f, 1.00f, 2.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_STEER_CAP_STEP: {
                cfg.steerCap = std::clamp(std::roundf((cfg.steerCap + param * 0.05f) * 100.0f) / 100.0f, 0.20f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CAS_SHARPEN: {
                cfg.casSharpening = std::clamp(std::roundf((cfg.casSharpening + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::MarkLookDirty();
                break;
            }
            case ACT_UPSCALER_MODE: {
                cfg.vrUpscalerMode = ((cfg.vrUpscalerMode + param) % VR_UPSCALE_COUNT + VR_UPSCALE_COUNT) % VR_UPSCALE_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_FOV_CROP: {
                cfg.fovCropScale = std::clamp(std::roundf((cfg.fovCropScale + param * 0.05f) * 100.0f) / 100.0f, 0.70f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_XR_DEPTH: {
                cfg.enableXrDepthSubmit = !cfg.enableXrDepthSubmit;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.enableXrDepthSubmit
                    ? (ru ? L"[EXP] Буфер глубины OpenXR: ВКЛ" : L"[EXP] OpenXR Depth Submission: ON")
                    : (ru ? L"[EXP] Буфер глубины OpenXR: ВЫКЛ" : L"[EXP] OpenXR Depth Submission: OFF");
                break;
            }
            case ACT_GFORCE_HEAD: {
                cfg.gForceHeadStrength = std::clamp(std::roundf((cfg.gForceHeadStrength + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_LOOK_TO_APEX: {
                cfg.lookToApexStrength = std::clamp(std::roundf((cfg.lookToApexStrength + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_HAPTIC_CUES: {
                cfg.enableHapticRaceCues = !cfg.enableHapticRaceCues;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_EXP_DEFAULTS: {
                cfg.casSharpening = 0.0f;
                cfg.vrUpscalerMode = VR_UPSCALE_OFF_CAS;
                cfg.fovCropScale = 1.00f;
                cfg.enableXrDepthSubmit = false;
                cfg.comfortVignette = VR_VIGNETTE_OFF;
                cfg.comfortFadeTransitions = false;
                cfg.worldScale = 1.0f;
                cfg.ipdScale = 1.0f;
                cfg.gForceHeadStrength = 0.0f;
                cfg.lookToApexStrength = 0.0f;
                cfg.enableHapticRaceCues = false;
                cfg.enableRearviewMirror = false;
                cfg.enableTabletopReplay = false;
                cfg.rtxMode = VR_RTX_OFF;
                cfg.rtxDebugView = 0;
                if (GameHooks::IsInstalled()) {
                    GameHooks::ResetTabletopReplayState();
                }
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::UpdateRtxSettings(VRRtxSettings{});
                savedNote = ru ? L"[EXP] настройки сброшены к безопасным" : L"All [EXP] settings reset to defaults";
                break;
            }
            case ACT_RESET_TM_EXP_DEFAULTS: {
                cfg.comfortVignette = VR_VIGNETTE_OFF;
                cfg.comfortFadeTransitions = false;
                cfg.gForceHeadStrength = 0.0f;
                cfg.lookToApexStrength = 0.0f;
                cfg.enableHapticRaceCues = false;
                cfg.enableRearviewMirror = false;
                cfg.enableTabletopReplay = false;
                if (GameHooks::IsInstalled()) {
                    GameHooks::ResetTabletopReplayState();
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"[EXP] настройки комфорта сброшены" : L"[EXP] comfort settings reset";
                break;
            }
            case ACT_TOGGLE_REAR_MIRROR: {
                cfg.enableRearviewMirror = !cfg.enableRearviewMirror;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.enableRearviewMirror
                    ? (ru ? L"[EXP] 3D-зеркало заднего вида: ВКЛ" : L"[EXP] 3D Rearview Mirror: ON")
                    : (ru ? L"[EXP] 3D-зеркало заднего вида: ВЫКЛ" : L"[EXP] 3D Rearview Mirror: OFF");
                break;
            }
            case ACT_REAR_MIRROR_REFRESH: {
                int cur = std::clamp(cfg.rearMirrorRefreshDiv, 1, 3) - 1;
                cur = ((cur + param) % 3 + 3) % 3;
                cfg.rearMirrorRefreshDiv = cur + 1;
                SaveVRConfigUnlocked(cfg);
                wchar_t msg[96] = {};
                swprintf_s(msg, ru ? L"Зеркало: обновление раз в %d кадр(а)" : L"Mirror refresh: every %d frame(s)", cfg.rearMirrorRefreshDiv);
                savedNote = msg;
                break;
            }
            case ACT_PLACE_REAR_MIRROR: {
                if (!OpenXRManager::Get().IsInitialized() || !GameHooks::IsInRace()) {
                    savedNote = ru ? L"Зайдите в гонку, чтобы настроить зеркало рукой в VR"
                                   : L"Enter a race to grab & place the mirror in VR";
                } else {
                    cfg.enableRearviewMirror = true;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = REPOS_MODE_MIRROR;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_RESET_REAR_MIRROR: {
                ResetMirrorPlacementUnlocked(cfg);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                std::wstring profW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
                wchar_t msg[128] = {};
                swprintf_s(msg, ru ? L"Зеркало и задняя камера сброшены [%ls]" : L"Mirror & rear camera reset [%ls]", profW.c_str());
                savedNote = msg;
                break;
            }
            case ACT_MIRROR_CAM_X: {
                cfg.mirrorCamOffX = std::clamp(std::roundf((cfg.mirrorCamOffX + param * 0.05f) * 100.0f) / 100.0f, -1.50f, 1.50f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MIRROR_CAM_Y: {
                cfg.mirrorCamOffY = std::clamp(std::roundf((cfg.mirrorCamOffY + param * 0.05f) * 100.0f) / 100.0f, -1.20f, 2.50f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MIRROR_CAM_Z: {
                cfg.mirrorCamOffZ = std::clamp(std::roundf((cfg.mirrorCamOffZ + param * 0.05f) * 100.0f) / 100.0f, -3.50f, 2.50f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MIRROR_CAM_PITCH: {
                cfg.mirrorCamPitchDeg = std::clamp(std::roundf(cfg.mirrorCamPitchDeg + param * 1.0f), -30.0f, 30.0f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_TABLETOP_REPLAY: {
                cfg.enableTabletopReplay = !cfg.enableTabletopReplay;
                SaveVRConfigUnlocked(cfg);
                if (!cfg.enableTabletopReplay && GameHooks::IsInstalled()) {
                    GameHooks::ResetTabletopReplayState();
                }
                savedNote = cfg.enableTabletopReplay
                    ? (ru ? L"[EXP] Стол-диорама в повторах и наблюдении: ВКЛ" : L"[EXP] Replay / Spectator Tabletop Diorama: ON")
                    : (ru ? L"[EXP] Стол-диорама в повторах: ВЫКЛ" : L"[EXP] Replay / Spectator Tabletop Diorama: OFF");
                break;
            }
            case ACT_TABLETOP_SCALE_STEP: {
                cfg.tabletopReplayScale = std::clamp(std::roundf(cfg.tabletopReplayScale + param * 1.0f), 2.0f, 40.0f);
                SaveVRConfigUnlocked(cfg);
                if (GameHooks::IsInstalled()) {
                    GameHooks::ResetTabletopReplayState();
                }
                break;
            }
            case ACT_RESET_TABLETOP_POSE: {
                if (GameHooks::IsInstalled()) {
                    GameHooks::ResetTabletopReplayState();
                }
                savedNote = ru ? L"Камера стола-диорамы сброшена к машине" : L"Tabletop diorama camera reset to car";
                break;
            }
            case ACT_DRIVE_STEER_MODE: {
                cfg.driveSteerMode = (cfg.driveSteerMode == VR_STEER_AIR_WHEEL) ? VR_STEER_THUMBSTICK : VR_STEER_AIR_WHEEL;
                SaveVRConfigUnlocked(cfg);
                savedNote = (cfg.driveSteerMode == VR_STEER_AIR_WHEEL)
                    ? (ru ? L"Режим руления: Воздушный 3D-руль" : L"Steering Mode: Air Steering Wheel (3D)")
                    : (ru ? L"Режим руления: Левый стик" : L"Steering Mode: Thumbstick");
                break;
            }
            case ACT_AIR_WHEEL_RANGE: {
                cfg.airWheelRangeDeg = std::clamp(std::roundf(cfg.airWheelRangeDeg + param * 15.0f), 90.0f, 270.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_AIR_WHEEL_LIN: {
                cfg.airWheelLinearity = std::clamp(std::roundf((cfg.airWheelLinearity + param * 0.05f) * 100.0f) / 100.0f, 0.70f, 1.80f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_WHEEL_RADIUS: {
                cfg.wheelRadius = std::clamp(std::roundf((cfg.wheelRadius + param * 0.01f) * 100.0f) / 100.0f, 0.10f, 0.28f);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_WHEEL_FFB: {
                cfg.airWheelFfb = !cfg.airWheelFfb;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_STICKY_GRIP: {
                cfg.airWheelStickyGrip = !cfg.airWheelStickyGrip;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_WHEEL_LED: {
                cfg.airWheelLedStrip = !cfg.airWheelLedStrip;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_WHEEL_HANDS: {
                cfg.airWheelShowHands = !cfg.airWheelShowHands;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.airWheelShowHands
                    ? (ru ? L"3D-руки на воздушном руле: ВКЛ" : L"VR 3D Hands on Air Wheel: ON")
                    : (ru ? L"3D-руки на руле: ВЫКЛ (контроллеры)" : L"VR 3D Hands on Wheel: OFF (Controllers)");
                break;
            }
            case ACT_WHEEL_HAND_PITCH: {
                cfg.airWheelHandPitchDeg = std::clamp(std::roundf(cfg.airWheelHandPitchDeg + param * 5.0f), -90.0f, 90.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_WHEEL_HAND_YAW: {
                cfg.airWheelHandYawDeg = std::clamp(std::roundf(cfg.airWheelHandYawDeg + param * 5.0f), -90.0f, 90.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_WHEEL_HAND_ROLL: {
                cfg.airWheelHandRollDeg = std::clamp(std::roundf(cfg.airWheelHandRollDeg + param * 5.0f), -180.0f, 180.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_WHEEL_HAND_ANGLES: {
                cfg.airWheelHandPitchDeg = 0.0f;
                cfg.airWheelHandYawDeg = 0.0f;
                cfg.airWheelHandRollDeg = 0.0f;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Углы поворота 3D-рук сброшены (0°)" : L"3D hand rotation angles reset (0°)";
                break;
            }
            case ACT_FFB_SURFACE_GAIN:
            case ACT_FFB_DRIFT_GAIN:
            case ACT_FFB_IMPACT_GAIN:
            case ACT_FFB_SHIFT_TURBO_GAIN: {
                float* tgt = &cfg.ffbSurfaceGain;
                if (action == ACT_FFB_DRIFT_GAIN) tgt = &cfg.ffbDriftGain;
                else if (action == ACT_FFB_IMPACT_GAIN) tgt = &cfg.ffbImpactGain;
                else if (action == ACT_FFB_SHIFT_TURBO_GAIN) tgt = &cfg.ffbShiftTurboGain;
                *tgt = std::clamp(std::roundf((*tgt + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 2.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_FFB_GAINS: {
                cfg.ffbSurfaceGain = 1.0f;
                cfg.ffbDriftGain = 1.0f;
                cfg.ffbImpactGain = 1.0f;
                cfg.ffbShiftTurboGain = 1.0f;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Каналы виброотдачи и FFB сброшены (100%)" : L"All FFB / Haptics channels reset (100%)";
                break;
            }
            case ACT_PLACE_WHEEL: {
                if (!OpenXRManager::Get().IsInitialized() || !GameHooks::IsInRace()) {
                    savedNote = ru ? L"Зайдите в гонку, чтобы настроить руль рукой в VR"
                                   : L"Enter a race to grab & place the wheel in VR";
                } else {
                    cfg.driveSteerMode = VR_STEER_AIR_WHEEL;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = REPOS_MODE_WHEEL;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_RESET_WHEEL: {
                ResetWheelPlacementUnlocked(cfg);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                std::wstring profW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
                wchar_t msg[128] = {};
                swprintf_s(msg, ru ? L"Позиция руля сброшена [%ls]" : L"Air Wheel placement reset [%ls]", profW.c_str());
                savedNote = msg;
                break;
            }
            case ACT_TOGGLE_HIDE_RACE_HUD: {
                cfg.hideStandardRaceHud = !cfg.hideStandardRaceHud;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_COCKPIT_ONLY_HUD: {
                cfg.cockpitOnlyWheelAndHud = !cfg.cockpitOnlyWheelAndHud;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_AUTO_RESTORE_HUD: {
                cfg.autoRestoreHudOutsideCockpit = !cfg.autoRestoreHudOutsideCockpit;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_HUD_MINIMAL: {
                cfg.hudMinimalStyle = !cfg.hudMinimalStyle;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HUD_OPACITY: {
                cfg.hudPanelOpacity = std::clamp(std::roundf((cfg.hudPanelOpacity + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_HUD_PANEL: {
                if (param >= 0 && param < HUD_PANEL_COUNT) {
                    cfg.hudPanelEnabled[param] = !cfg.hudPanelEnabled[param];
                    SaveVRConfigUnlocked(cfg);
                }
                break;
            }
            case ACT_HUD_PANEL_WIDTH_DEC:
            case ACT_HUD_PANEL_WIDTH_INC: {
                if (param >= 0 && param < HUD_PANEL_COUNT) {
                    const float step = (action == ACT_HUD_PANEL_WIDTH_INC) ? 0.02f : -0.02f;
                    cfg.hudPanels[param].width = std::clamp(
                        std::roundf((cfg.hudPanels[param].width + step) * 100.0f) / 100.0f, 0.16f, 1.00f);
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    SaveVRConfigUnlocked(cfg);
                }
                break;
            }
            case ACT_PLACE_HUD_PANEL: {
                if (!OpenXRManager::Get().IsInitialized() || !GameHooks::IsInRace()) {
                    savedNote = ru ? L"Зайдите в гонку, чтобы настроить панель рукой в VR"
                                   : L"Enter a race to grab & place panels in VR";
                } else if (param >= 0 && param < HUD_PANEL_COUNT) {
                    cfg.hudPanelEnabled[param] = true;
                    SyncActiveProfileFromConfigUnlocked(cfg);
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = 1 + param;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_TOGGLE_PERF_STATS: {
                cfg.showPerfStats = !cfg.showPerfStats;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_ENABLE_ALL_HUD_PANELS: {
                for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
                    cfg.hudPanelEnabled[i] = true;
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Все 7 панелей гоночного HUD включены" : L"Enabled all 7 Race HUD panels";
                break;
            }
            case ACT_RESET_ALL_HUD_PANELS: {
                ResetAllHudPanelsPlacementUnlocked(cfg);
                SyncActiveProfileFromConfigUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                std::wstring profW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
                wchar_t msg[128] = {};
                swprintf_s(msg, ru ? L"Позиции всех 7 панелей HUD сброшены [%ls]" : L"Reset all 7 HUD panel poses [%ls]", profW.c_str());
                savedNote = msg;
                break;
            }
            case ACT_TOGGLE_DRIVING_HAPTICS: {
                cfg.enableDrivingHaptics = !cfg.enableDrivingHaptics;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_HAPTICS_STRENGTH: {
                cfg.drivingHapticsStrength = std::clamp(std::roundf((cfg.drivingHapticsStrength + param * 0.10f) * 100.0f) / 100.0f, 0.00f, 1.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_PRESET_COMPACT_KEYS: {
                ApplyCompactKeybinds(cfg.keybinds);
                SaveVRConfigUnlocked(cfg);
                savedNote = ru
                    ? L"Установлена компакт-раскладка (Alt + Стрелки / WASD)"
                    : L"Applied 60%/80% compact layout (Alt + Arrows / W/S/R)";
                break;
            }
            case ACT_RESET_DEFAULT_KEYS: {
                InitDefaultKeybinds(cfg.keybinds);
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Бинды клавиш сброшены по умолчанию" : L"Default keybinds restored";
                break;
            }
            case ACT_TOGGLE_CONTROLLERS: {
                cfg.enableControllers = !cfg.enableControllers;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CTRL_PROFILE_STEP: {
                cfg.controllerProfile = ((cfg.controllerProfile + param) % VR_CTRL_PROF_COUNT + VR_CTRL_PROF_COUNT) % VR_CTRL_PROF_COUNT;
                SaveVRConfigUnlocked(cfg);
                savedNote = GetCtrlProfileLoc(cfg.controllerProfile, ru);
                break;
            }
            case ACT_MENU_COMBO_STEP: {
                cfg.menuCtrlCombo = ((cfg.menuCtrlCombo + param) % VR_MENU_CTRL_COUNT + VR_MENU_CTRL_COUNT) % VR_MENU_CTRL_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_DEADZONE_STEP: {
                cfg.stickDeadzone = std::clamp(std::roundf((cfg.stickDeadzone + param * 0.02f) * 100.0f) / 100.0f, 0.0f, 0.35f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CTRL_RECENTER_STEP: {
                cfg.ctrlBindRecenter = ((cfg.ctrlBindRecenter + param) % VR_CTRL_BTN_COUNT + VR_CTRL_BTN_COUNT) % VR_CTRL_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CTRL_PRESET_STEP: {
                cfg.ctrlBindPreset = ((cfg.ctrlBindPreset + param) % VR_CTRL_BTN_COUNT + VR_CTRL_BTN_COUNT) % VR_CTRL_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CTRL_HAND_STEP: {
                cfg.ctrlBindHandedness = ((cfg.ctrlBindHandedness + param) % VR_CTRL_BTN_COUNT + VR_CTRL_BTN_COUNT) % VR_CTRL_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_EDITOR_VR: {
                cfg.enableEditorVR = !cfg.enableEditorVR;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MAP_SCALE_STEP: {
                cfg.editorMapWorldScale = std::clamp(std::roundf((cfg.editorMapWorldScale + param * 0.10f) * 100.0f) / 100.0f, 0.25f, 10.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_CONTROLLER_BINDS: {
                cfg.enableControllers = true;
                cfg.controllerProfile = VR_CTRL_PROF_AUTO;
                cfg.menuCtrlCombo = VR_MENU_CTRL_BTN_A;
                cfg.stickDeadzone = 0.06f;
                cfg.ctrlBindRecenter = VR_CTRL_BTN_L3;
                cfg.ctrlBindPreset = VR_CTRL_BTN_R3;
                cfg.ctrlBindHandedness = VR_CTRL_BTN_Y;
                cfg.enableEditorVR = true;
                cfg.showControllersInMenu = true;
                cfg.showEditorHints = true;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Настройки контроллеров сброшены по умолчанию" : L"Controller defaults restored";
                break;
            }
            case ACT_SM_AIM_MODE: {
                cfg.smAimMode = ((cfg.smAimMode + param) % 3 + 3) % 3;
                SaveVRConfigUnlocked(cfg);
                savedNote = GetSmAimModeLoc(cfg.smAimMode, ru);
                break;
            }
            case ACT_SM_TURN_MODE: {
                cfg.smTurnMode = ((cfg.smTurnMode + param) % 4 + 4) % 4;
                SaveVRConfigUnlocked(cfg);
                savedNote = GetSmTurnModeLoc(cfg.smTurnMode, ru);
                break;
            }
            case ACT_SM_TURN_SPEED_STEP: {
                cfg.smSmoothTurnSpeed = std::clamp(std::roundf((cfg.smSmoothTurnSpeed + param * 15.0f) / 5.0f) * 5.0f, 30.0f, 360.0f);
                if (cfg.smTurnMode != SM_TURN_SMOOTH) {
                    cfg.smTurnMode = SM_TURN_SMOOTH;
                }
                SaveVRConfigUnlocked(cfg);
                wchar_t spdMsg[96] = {};
                swprintf_s(spdMsg, ru ? L"Плавный поворот: %.0f°/с" : L"Smooth Turn: %.0f°/s", cfg.smSmoothTurnSpeed);
                savedNote = spdMsg;
                break;
            }
            case ACT_SM_MOVE_BASIS: {
                cfg.smMoveBasis = ((cfg.smMoveBasis + param) % 3 + 3) % 3;
                SaveVRConfigUnlocked(cfg);
                savedNote = GetSmMoveBasisLoc(cfg.smMoveBasis, ru);
                break;
            }
            case ACT_SM_TOGGLE_LASER: {
                cfg.smShowAimLaser = !cfg.smShowAimLaser;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.smShowAimLaser
                    ? (ru ? L"Лазерный прицел: ВКЛ" : L"Aim Laser Sight: ON")
                    : (ru ? L"Лазерный прицел: ВЫКЛ" : L"Aim Laser Sight: OFF");
                break;
            }
            case ACT_SM_TOGGLE_ORIG_BODY: {
                cfg.smShowOriginalBody = !cfg.smShowOriginalBody;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.smShowOriginalBody
                    ? (ru ? L"Оригинальные 3D руки и оружие: ВКЛ" : L"Original 3D Body & Weapon: ON")
                    : (ru ? L"Оригинальные 3D руки и оружие: ВЫКЛ" : L"Original 3D Body & Weapon: OFF");
                break;
            }
            case ACT_SM_TOGGLE_HIDE_TORSO: {
                cfg.smHideTorsoInFp = !cfg.smHideTorsoInFp;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.smHideTorsoInFp
                    ? (ru ? L"Скрыть торс (только руки): ВКЛ" : L"Hide Torso (Arms Only): ON")
                    : (ru ? L"Скрыть торс (только руки): ВЫКЛ" : L"Hide Torso (Arms Only): OFF");
                break;
            }
            case ACT_SM_BIND_SHOOT:
            case ACT_SM_BIND_ACTION:
            case ACT_SM_BIND_JUMP:
            case ACT_SM_BIND_SLOT1:
            case ACT_SM_BIND_SLOT2:
            case ACT_SM_BIND_SLOT3:
            case ACT_SM_BIND_SLOT4: {
                int* target = &cfg.smBindShoot;
                if (action == ACT_SM_BIND_ACTION)     target = &cfg.smBindAction;
                else if (action == ACT_SM_BIND_JUMP)  target = &cfg.smBindJump;
                else if (action == ACT_SM_BIND_SLOT1) target = &cfg.smBindSlot1;
                else if (action == ACT_SM_BIND_SLOT2) target = &cfg.smBindSlot2;
                else if (action == ACT_SM_BIND_SLOT3) target = &cfg.smBindSlot3;
                else if (action == ACT_SM_BIND_SLOT4) target = &cfg.smBindSlot4;
                *target = ((*target + param) % SM_BTN_COUNT + SM_BTN_COUNT) % SM_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                savedNote = GetSmCtrlBindLoc(*target, ru);
                break;
            }
            case ACT_SM_RESET_DEFAULTS: {
                cfg.smAimMode = SM_AIM_HAND;
                cfg.smTurnMode = SM_TURN_SMOOTH;
                cfg.smSmoothTurnSpeed = 120.0f;
                cfg.smMoveBasis = SM_MOVE_HEAD;
                cfg.smShowAimLaser = true;
                cfg.smShowOriginalBody = true;
                cfg.smHideTorsoInFp = false;
                cfg.smEnableWeaponRecoil = true;
                cfg.smRecoilStrength = 1.00f;
                cfg.smEnableCombatHaptics = true;
                cfg.smCombatHapticsStrength = 0.85f;
                cfg.smEnableJetpackHitHaptics = true;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Настройки ShootMania (прицел и отдача) сброшены"
                               : L"ShootMania aim, recoil & haptics reset to defaults";
                break;
            }
            case ACT_RESET_SM_BINDS_DEFAULTS: {
                cfg.smBindShoot = SM_BTN_RT;
                cfg.smBindAction = SM_BTN_LT;
                cfg.smBindJump = SM_BTN_A;
                cfg.smBindSlot1 = SM_BTN_RGRIP;
                cfg.smBindSlot2 = SM_BTN_LGRIP;
                cfg.smBindSlot3 = SM_BTN_B;
                cfg.smBindSlot4 = SM_BTN_X;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Кнопки ShootMania сброшены по умолчанию" : L"ShootMania combat binds reset to defaults";
                break;
            }
            case ACT_SM_TOGGLE_RECOIL: {
                cfg.smEnableWeaponRecoil = !cfg.smEnableWeaponRecoil;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_RECOIL_STRENGTH: {
                cfg.smRecoilStrength = std::clamp(
                    std::roundf((cfg.smRecoilStrength + param * 0.05f) * 100.0f) / 100.0f, 0.00f, 1.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_COMBAT_HAPTICS: {
                cfg.smEnableCombatHaptics = !cfg.smEnableCombatHaptics;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_HAPTICS_STRENGTH: {
                cfg.smCombatHapticsStrength = std::clamp(
                    std::roundf((cfg.smCombatHapticsStrength + param * 0.05f) * 100.0f) / 100.0f, 0.00f, 1.50f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_JETPACK_HIT_HAPTICS: {
                cfg.smEnableJetpackHitHaptics = !cfg.smEnableJetpackHitHaptics;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_HIDE_STD_HUD: {
                cfg.smHideStandardHud = !cfg.smHideStandardHud;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_HUD_MINIMAL: {
                cfg.smHudMinimalStyle = !cfg.smHudMinimalStyle;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_HUD_OPACITY: {
                cfg.smHudOpacity = std::clamp(
                    std::roundf((cfg.smHudOpacity + param * 0.05f) * 100.0f) / 100.0f, 0.00f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_HUD_PANEL: {
                if (param >= 0 && param < SM_HUD_PANEL_COUNT) {
                    cfg.smHudPanelEnabled[param] = !cfg.smHudPanelEnabled[param];
                    SaveVRConfigUnlocked(cfg);
                }
                break;
            }
            case ACT_SM_HUD_PANEL_ANCHOR: {
                if (param >= 0 && param < SM_HUD_PANEL_COUNT) {
                    const int curA = std::clamp(cfg.smHudPanelAnchor[param], 0, SM_HUD_ANCHOR_COUNT - 1);
                    const int nextA = (curA + 1) % SM_HUD_ANCHOR_COUNT;
                    cfg.smHudPanelAnchor[param] = nextA;
                    cfg.smHudPanels[param] = GetDefaultSmHudPanelPose(param, nextA);
                    SaveVRConfigUnlocked(cfg);
                    savedNote = GetSmHudAnchorLoc(nextA, ru);
                }
                break;
            }
            case ACT_SM_HUD_PANEL_WIDTH_DEC:
            case ACT_SM_HUD_PANEL_WIDTH_INC: {
                if (param >= 0 && param < SM_HUD_PANEL_COUNT) {
                    const int anchor = std::clamp(cfg.smHudPanelAnchor[param], 0, SM_HUD_ANCHOR_COUNT - 1);
                    const float step = (action == ACT_SM_HUD_PANEL_WIDTH_INC) ? 0.02f : -0.02f;
                    cfg.smHudPanels[param].width = std::roundf((cfg.smHudPanels[param].width + step) * 100.0f) / 100.0f;
                    cfg.smHudPanels[param] = ClampSmHudPanelPose(cfg.smHudPanels[param], anchor);
                    SaveVRConfigUnlocked(cfg);
                }
                break;
            }
            case ACT_SM_PLACE_HUD_PANEL: {
                if (!OpenXRManager::Get().IsInitialized() || !GameHooks::IsInShootMania()) {
                    savedNote = ru ? L"Зайдите в ShootMania, чтобы настроить панель рукой в VR"
                                   : L"Enter ShootMania to grab & place panels in VR";
                } else if (param >= 0 && param < SM_HUD_PANEL_COUNT) {
                    cfg.smHudPanelEnabled[param] = true;
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = REPOS_MODE_SM_HUD_BASE + param;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_SM_ENABLE_ALL_HUD_PANELS: {
                for (int i = 0; i < SM_HUD_PANEL_COUNT; ++i) {
                    cfg.smHudPanelEnabled[i] = true;
                }
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Все 4 панели HUD ShootMania включены" : L"Enabled all 4 ShootMania HUD panels";
                break;
            }
            case ACT_SM_RESET_ALL_HUD_PANELS: {
                ResetAllSmHudPanelsPlacementUnlocked(cfg);
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Позиции и привязки HUD ShootMania сброшены" : L"Reset all 4 ShootMania HUD poses & anchors";
                break;
            }
            case ACT_TMVS_TOGGLE_ENABLED: {
                cfg.tmvsEnabled = !cfg.tmvsEnabled;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::SetEnabled(cfg.tmvsEnabled);
                savedNote = cfg.tmvsEnabled
                    ? (ru ? L"Шейдеры TM-Vibrant-Shaders: ВКЛ" : L"TM-Vibrant-Shaders: ON")
                    : (ru ? L"Шейдеры TM-Vibrant-Shaders: ВЫКЛ" : L"TM-Vibrant-Shaders: OFF");
                break;
            }
            case ACT_TMVS_PRESET_STEP: {
                TMVSBridge::StepPreset(param >= 0 ? 1 : -1);
                TMVSUiSnapshot snap{};
                TMVSBridge::GetUiSnapshot(snap);
                std::wstring pn(snap.activePresetName, snap.activePresetName + strlen(snap.activePresetName));
                wchar_t msg[128] = {};
                swprintf_s(msg, ru ? L"Пресет TMVS: %ls" : L"TMVS Preset: %ls", pn.c_str());
                savedNote = msg;
                if (!cfg.randomLookMode) postSaveModeLook = true;
                break;
            }
            case ACT_TMVS_INTENSITY_STEP: {
                TMVSBridge::StepIntensity(param >= 0 ? 1 : -1);
                break;
            }
            case ACT_TMVS_TOGGLE_AUTO_MOOD: {
                TMVSBridge::ToggleAutoMood();
                break;
            }
            case ACT_TMVS_TOGGLE_MAP_LOOKS: {
                TMVSBridge::ToggleUseMapLooks();
                break;
            }
            case ACT_TMVS_VR_QUALITY_STEP: {
                cfg.tmvsVrQuality = ((cfg.tmvsVrQuality + (param >= 0 ? 1 : -1)) % 3 + 3) % 3;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::SetVrQuality(cfg.tmvsVrQuality);
                break;
            }
            case ACT_TMVS_TOGGLE_AUTO_QUALITY: {
                TMVSBridge::ToggleBoolSetting("AutoQuality");
                break;
            }
            case ACT_TMVS_TARGET_FPS_STEP: {
                static const float kFpsSteps[4] = { 60.0f, 72.0f, 90.0f, 120.0f };
                TMVSUiSnapshot snap{};
                TMVSBridge::GetUiSnapshot(snap);
                int idx = 0;
                for (int i = 0; i < 4; ++i) {
                    if (std::fabs(snap.targetFps - kFpsSteps[i]) < 4.0f) { idx = i; break; }
                }
                idx = ((idx + (param >= 0 ? 1 : -1)) % 4 + 4) % 4;
                TMVSBridge::AdjustFloatSetting("TargetFPS", kFpsSteps[idx] - snap.targetFps, 30.0f, 240.0f);
                break;
            }
            case ACT_TMVS_COPY_SHARE: {
                wchar_t msg[160] = {};
                TMVSBridge::CopyShareCode(msg, 160, ru);
                savedNote = msg;
                break;
            }
            case ACT_TMVS_PASTE_SHARE: {
                wchar_t msg[160] = {};
                TMVSBridge::PasteShareCode(msg, 160, ru);
                savedNote = msg;
                break;
            }
            case ACT_TMVS_RESET_PRESET: {
                TMVSBridge::ResetCurrentPreset();
                savedNote = ru ? L"Пресет TMVS сброшен к значениям по умолчанию" : L"TMVS preset reset to defaults";
                break;
            }
            case ACT_TMVS_RESET_EXP: {
                cfg.tmvsExpLensDrops = false;
                cfg.tmvsExpRoadReflections = false;
                cfg.tmvsExpVolumetricClouds = false;
                cfg.tmvsExpMotionBlur = false;
                cfg.tmvsExpDof = false;
                cfg.tmvsExpLensFlare = false;
                cfg.tmvsExpChromaticAberration = false;
                cfg.tmvsExpVignetteGrain = false;
                cfg.tmvsExpEngineTweaks = false;
                cfg.tmvsExpDebugView = false;
                cfg.rtxMode = VR_RTX_OFF;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::ResetExpDefaultsToSafe();
                TMVSBridge::UpdateRtxSettings(VRRtxSettings{});
                savedNote = ru ? L"Все [EXP] эффекты TMVS сброшены к безопасным" : L"All [EXP] TMVS effects reset to safe defaults";
                break;
            }
            case ACT_TMVS_AO:            TMVSBridge::AdjustFloatSetting("AOStrength", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_SHADOWS:       TMVSBridge::AdjustFloatSetting("ShadowStrength", param * 0.05f, 0.0f, 1.0f); break;
            case ACT_TMVS_SOFT_SHADOWS:  TMVSBridge::AdjustOptionFloat("SoftShadows", param * 0.25f, 0.0f, 4.0f); break;
            case ACT_TMVS_GI:            TMVSBridge::AdjustFloatSetting("GlobalIllumination", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_NEON_LIGHT:    TMVSBridge::AdjustFloatSetting("NeonLight", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_FLOODLIGHTS:   TMVSBridge::AdjustFloatSetting("Floodlights", param * 0.1f, 0.0f, 3.0f); break;
            case ACT_TMVS_BLOOM:         TMVSBridge::AdjustFloatSetting("Bloom", param * 0.02f, 0.0f, 0.4f); break;
            case ACT_TMVS_VOLUMETRIC:    TMVSBridge::AdjustFloatSetting("VolumetricLight", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_GOD_RAYS:      TMVSBridge::AdjustFloatSetting("GodRays", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_HEADLIGHTS:    TMVSBridge::AdjustFloatSetting("CarHeadlights", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_NEON_TRAIL:    TMVSBridge::AdjustFloatSetting("NeonTrail", param * 0.2f, 0.0f, 3.0f); break;
            case ACT_TMVS_SKY_MODE:      TMVSBridge::StepIntSetting("SkyMode", param >= 0 ? 1 : -1, 0, 5, true); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_GAME_NIGHT:    TMVSBridge::ToggleBoolSetting("GameNight"); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_NIGHT_DEPTH:   TMVSBridge::AdjustFloatSetting("NightDepth", param * 0.05f, 0.0f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_ENGINE_MOON:   TMVSBridge::StepIntSetting("EngineMoon", param >= 0 ? 1 : -1, 0, 2, true); break;
            case ACT_TMVS_BH_MOON:       TMVSBridge::AdjustOptionFloat("BlackHoleMoon", param * 0.1f, 0.25f, 2.0f); break;
            case ACT_TMVS_SKY_BRIGHT:    TMVSBridge::AdjustFloatSetting("SkyBrightness", param * 0.1f, 0.2f, 3.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_SKY_ROT:       TMVSBridge::AdjustFloatSetting("SkyRotation", param * 15.0f, 0.0f, 360.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_FOG:           TMVSBridge::AdjustFloatSetting("FogDensity", param * 0.1f, 0.0f, 6.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_RAIN:          TMVSBridge::AdjustFloatSetting("Rain", param * 0.1f, 0.0f, 2.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_SNOW:          TMVSBridge::AdjustFloatSetting("Snow", param * 0.1f, 0.0f, 2.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_SNOW_COVER:    TMVSBridge::AdjustFloatSetting("SnowCover", param * 0.1f, 0.0f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_WETNESS:       TMVSBridge::AdjustFloatSetting("Wetness", param * 0.1f, 0.0f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_LIGHTNING:     TMVSBridge::AdjustFloatSetting("Lightning", param * 0.1f, 0.0f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_SPRAY:         TMVSBridge::AdjustFloatSetting("Spray", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_WEATHER_SOUND: TMVSBridge::AdjustFloatSetting("WeatherSound", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_WATER_CLARITY: TMVSBridge::AdjustFloatSetting("WaterClarity", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_WATER_LOOK:    TMVSBridge::StepIntSetting("WaterLook", param >= 0 ? 1 : -1, 0, 3, true); break;
            case ACT_TMVS_EXPOSURE:      TMVSBridge::AdjustFloatSetting("Exposure", param * 0.1f, -2.0f, 2.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_CONTRAST:      TMVSBridge::AdjustFloatSetting("Contrast", param * 0.02f, 0.7f, 1.5f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_SATURATION:    TMVSBridge::AdjustFloatSetting("Saturation", param * 0.05f, 0.0f, 2.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_VIBRANCE:      TMVSBridge::AdjustFloatSetting("Vibrance", param * 0.05f, -0.5f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_TEMPERATURE:   TMVSBridge::AdjustFloatSetting("Temperature", param * 0.05f, -1.0f, 1.0f); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_TONE_CURVE:    TMVSBridge::StepIntSetting("ToneCurve", param >= 0 ? 1 : -1, 0, 3, true); if (!cfg.randomLookMode) postSaveModeLook = true; break;
            case ACT_TMVS_AA: {
                cfg.tmvsSmaaQuality = ((cfg.tmvsSmaaQuality + (param >= 0 ? 1 : -1)) % 4 + 4) % 4;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::SetSmaaQuality(cfg.tmvsSmaaQuality);
                break;
            }
            case ACT_TMVS_SHARPEN:       TMVSBridge::AdjustFloatSetting("Sharpen", param * 0.05f, 0.0f, 1.0f); break;
            case ACT_TMVS_AUTO_SUPPRESS_SHARPEN: {
                cfg.tmvsAutoSuppressSharpenWithCas = !cfg.tmvsAutoSuppressSharpenWithCas;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::SetAutoSuppressSharpen(cfg.tmvsAutoSuppressSharpenWithCas);
                break;
            }
            case ACT_TMVS_HDR_STAGE:     TMVSBridge::ToggleOptionBool("HdrStage"); break;
            case ACT_TMVS_ENGINE_LIGHTS: TMVSBridge::ToggleOptionBool("EngineLightDraws"); break;

            case ACT_TMVS_EXP_LENS_DROPS:
                cfg.tmvsExpLensDrops = !cfg.tmvsExpLensDrops;
                SaveVRConfigUnlocked(cfg);
                if (cfg.tmvsExpLensDrops) TMVSBridge::ToggleBoolSetting("LensDrops");
                else { TMVSUiSnapshot sp{}; TMVSBridge::GetUiSnapshot(sp); if (sp.lensDrops) TMVSBridge::ToggleBoolSetting("LensDrops"); }
                break;
            case ACT_TMVS_EXP_ROAD_REFL:
                cfg.tmvsExpRoadReflections = !cfg.tmvsExpRoadReflections;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::AdjustFloatSetting("Reflections", 0.0f, 0.0f, 2.0f); // mark look dirty
                break;
            case ACT_TMVS_EXP_PUDDLES:   TMVSBridge::AdjustFloatSetting("Puddles", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_EXP_REFL_STR:  TMVSBridge::AdjustFloatSetting("Reflections", param * 0.1f, 0.0f, 2.0f); break;
            case ACT_TMVS_EXP_VOL_CLOUDS:
                cfg.tmvsExpVolumetricClouds = !cfg.tmvsExpVolumetricClouds;
                SaveVRConfigUnlocked(cfg);
                if (cfg.tmvsExpVolumetricClouds) { TMVSUiSnapshot sp{}; TMVSBridge::GetUiSnapshot(sp); if (sp.volumetricClouds < 0.05f) TMVSBridge::AdjustFloatSetting("VolumetricClouds", 0.5f, 0.0f, 1.0f); }
                else TMVSBridge::AdjustFloatSetting("VolumetricClouds", 0.0f, 0.0f, 1.0f);
                break;
            case ACT_TMVS_EXP_CLOUD_STR: TMVSBridge::AdjustFloatSetting("VolumetricClouds", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_EXP_MOTION_BLUR:
                cfg.tmvsExpMotionBlur = !cfg.tmvsExpMotionBlur;
                SaveVRConfigUnlocked(cfg);
                if (cfg.tmvsExpMotionBlur) { TMVSUiSnapshot sp{}; TMVSBridge::GetUiSnapshot(sp); if (sp.motionBlur < 0.05f) TMVSBridge::AdjustFloatSetting("MotionBlur", 0.35f, 0.0f, 1.5f); }
                else TMVSBridge::AdjustFloatSetting("MotionBlur", 0.0f, 0.0f, 1.5f);
                break;
            case ACT_TMVS_EXP_MB_STR:    TMVSBridge::AdjustFloatSetting("MotionBlur", param * 0.1f, 0.0f, 1.5f); break;
            case ACT_TMVS_EXP_DOF:
                cfg.tmvsExpDof = !cfg.tmvsExpDof;
                SaveVRConfigUnlocked(cfg);
                if (cfg.tmvsExpDof) { TMVSUiSnapshot sp{}; TMVSBridge::GetUiSnapshot(sp); if (sp.depthOfField < 0.05f) TMVSBridge::AdjustFloatSetting("DepthOfField", 0.3f, 0.0f, 1.0f); }
                else TMVSBridge::AdjustFloatSetting("DepthOfField", 0.0f, 0.0f, 1.0f);
                break;
            case ACT_TMVS_EXP_DOF_STR:   TMVSBridge::AdjustFloatSetting("DepthOfField", param * 0.1f, 0.0f, 1.0f); break;
            case ACT_TMVS_EXP_LENS_FLARE:
                cfg.tmvsExpLensFlare = !cfg.tmvsExpLensFlare;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::AdjustFloatSetting("LensFlare", 0.0f, 0.0f, 1.5f);
                break;
            case ACT_TMVS_EXP_FLARE_STR: TMVSBridge::AdjustFloatSetting("LensFlare", param * 0.1f, 0.0f, 1.5f); break;
            case ACT_TMVS_EXP_CA:
                cfg.tmvsExpChromaticAberration = !cfg.tmvsExpChromaticAberration;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::AdjustFloatSetting("ChromaticAberration", 0.0f, 0.0f, 1.0f);
                break;
            case ACT_TMVS_EXP_CA_STR:    TMVSBridge::AdjustFloatSetting("ChromaticAberration", param * 0.05f, 0.0f, 1.0f); break;
            case ACT_TMVS_EXP_VIG_GRAIN:
                cfg.tmvsExpVignetteGrain = !cfg.tmvsExpVignetteGrain;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::AdjustFloatSetting("Vignette", 0.0f, 0.0f, 1.0f);
                break;
            case ACT_TMVS_EXP_VIG_STR:   TMVSBridge::AdjustFloatSetting("Vignette", param * 0.05f, 0.0f, 1.0f); break;
            case ACT_TMVS_EXP_GRAIN_STR: TMVSBridge::AdjustFloatSetting("FilmGrain", param * 0.01f, 0.0f, 0.15f); break;
            case ACT_TMVS_EXP_TWEAKS:
                cfg.tmvsExpEngineTweaks = !cfg.tmvsExpEngineTweaks;
                SaveVRConfigUnlocked(cfg);
                TMVSBridge::MarkLookDirty();
                break;
            case ACT_TMVS_EXP_VIEW_DIST:    TMVSBridge::StepIntSetting("ViewDistance", param >= 0 ? 1 : -1, 0, 4, true); break;
            case ACT_TMVS_EXP_BLOCK_DETAIL: TMVSBridge::StepIntSetting("BlockDetail", param >= 0 ? 1 : -1, 0, 4, true); break;
            case ACT_TMVS_EXP_DEBUG_TOGGLE:
                cfg.tmvsExpDebugView = !cfg.tmvsExpDebugView;
                SaveVRConfigUnlocked(cfg);
                if (!cfg.tmvsExpDebugView) {
                    TMVSBridge::StepIntSetting("DebugView", 0, 0, 0, false);
                }
                TMVSBridge::MarkLookDirty();
                break;
            case ACT_TMVS_EXP_DEBUG_VIEW:   TMVSBridge::StepIntSetting("DebugView", param >= 0 ? 1 : -1, 0, 7, true); break;
            case ACT_RTX_SET_MODE:
            case ACT_RTX_MODE:
            case ACT_RTX_QUALITY:
            case ACT_RTX_REFL_QUALITY:
            case ACT_RTX_GI:
            case ACT_RTX_REFL:
            case ACT_RTX_SHADOW:
            case ACT_RTX_RANGE:
            case ACT_RTX_DEBUG_VIEW:
            case ACT_RTX_SET_STYLE:
            case ACT_RTX_CLEARCOAT:
            case ACT_RTX_ROAD_SHEEN:
            case ACT_RTX_WET_ASPHALT:
            case ACT_RTX_LOCAL_SPEC:
            case ACT_RTX_FOLIAGE_GLOW:
            case ACT_RTX_ATMO_GLOW:
            case ACT_RTX_WATER_REFL: {
                if (action == ACT_RTX_SET_MODE) {
                    cfg.rtxMode = std::clamp(param, 0, VR_RTX_COUNT - 1);
                    VRRtxStatus rtxSt{};
                    VRRtx::GetStatus(rtxSt);
                    if (cfg.rtxMode == VR_RTX_OFF) {
                        savedNote = ru ? L"Движок света: Стандарт TMVS (для любых GPU)"
                                       : L"Lighting Engine: Standard TMVS (any GPU)";
                    } else if (cfg.rtxMode == VR_RTX_VOXEL) {
                        savedNote = ru ? L"Движок света: 3D Voxel GI (без RT-ядер; дубли TMVS отключены)"
                                       : L"Lighting Engine: 3D Voxel GI (non-RT; dup TMVS muted)";
                    } else if (rtxSt.dxrProbed && !rtxSt.dxrSupported) {
                        savedNote = ru ? L"DXR 1.1 не поддерживается — авто-переключение на 3D Voxel GI"
                                       : L"DXR 1.1 unavailable — auto-fallback to 3D Voxel GI";
                    } else {
                        savedNote = ru ? L"Движок света: Hardware RTX (DXR 1.1; дубли TMVS отключены)"
                                       : L"Lighting Engine: Hardware RTX (DXR 1.1; dup TMVS muted)";
                    }
                } else if (action == ACT_RTX_MODE) {
                    cfg.rtxMode = ((cfg.rtxMode + (param >= 0 ? 1 : -1)) % VR_RTX_COUNT + VR_RTX_COUNT) % VR_RTX_COUNT;
                } else if (action == ACT_RTX_QUALITY) {
                    cfg.rtxQuality = ((cfg.rtxQuality + (param >= 0 ? 1 : -1)) % 3 + 3) % 3;
                } else if (action == ACT_RTX_REFL_QUALITY) {
                    cfg.rtxReflectQuality = ((cfg.rtxReflectQuality + (param >= 0 ? 1 : -1)) % 3 + 3) % 3;
                    if (cfg.rtxReflectQuality == 0) {
                        savedNote = ru ? L"Отражения: Низкое (баз. 640-960p, макс. FPS)"
                                       : L"Reflections: Low (base 640-960p, max FPS)";
                    } else if (cfg.rtxReflectQuality == 1) {
                        savedNote = ru ? L"Отражения: Среднее (до 1280p, баланс)"
                                       : L"Reflections: Medium (up to 1280p, balanced)";
                    } else {
                        savedNote = ru ? L"Отражения: Высокое (до 1920p натив, чёткое зеркало)"
                                       : L"Reflections: High (up to 1920p native, sharp mirror)";
                    }
                } else if (action == ACT_RTX_GI) {
                    cfg.rtxGiStrength = std::clamp(std::roundf((cfg.rtxGiStrength + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 2.0f);
                } else if (action == ACT_RTX_REFL) {
                    cfg.rtxReflectStrength = std::clamp(std::roundf((cfg.rtxReflectStrength + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 2.0f);
                } else if (action == ACT_RTX_SHADOW) {
                    cfg.rtxShadowStrength = std::clamp(std::roundf((cfg.rtxShadowStrength + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                } else if (action == ACT_RTX_RANGE) {
                    cfg.rtxMaxRange = std::clamp(std::roundf((cfg.rtxMaxRange + param * 8.0f)), 24.0f, 128.0f);
                } else if (action == ACT_RTX_DEBUG_VIEW) {
                    cfg.rtxDebugView = ((cfg.rtxDebugView + (param >= 0 ? 1 : -1)) % 6 + 6) % 6;
                } else if (action == ACT_RTX_SET_STYLE) {
                    const int st = std::clamp(param, 0, static_cast<int>(VR_RTX_STYLE_CINEMATIC));
                    ApplyRtxStylePresetToConfigUnlocked(cfg, st);
                    TMVSBridge::ApplyVisualStyleTmvsPairing(st);
                    if (!cfg.randomLookMode) postSaveModeLook = true;
                    if (st == VR_RTX_STYLE_CLASSIC) {
                        savedNote = ru ? L"Стиль: Классика (исходный RTX/Voxel, TMVS кривая)"
                                       : L"Style: Classic (baseline RTX/Voxel, TMVS curve)";
                    } else if (st == VR_RTX_STYLE_PHOTOREAL) {
                        savedNote = ru ? L"Стиль: Фотореализм (лак, микро-блеск, листва, AgX)"
                                       : L"Style: Photoreal (clearcoat, road sheen, foliage SSS, AgX)";
                    } else {
                        savedNote = ru ? L"Стиль: Кино / Неон (мокрый асфальт, лужи, блики, AgX)"
                                       : L"Style: Cinematic / Neon (wet puddles, neon GGX, AgX)";
                    }
                } else if (action == ACT_RTX_CLEARCOAT) {
                    cfg.rtxClearcoat = std::clamp(std::roundf((cfg.rtxClearcoat + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_ROAD_SHEEN) {
                    cfg.rtxRoadSheen = std::clamp(std::roundf((cfg.rtxRoadSheen + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_WET_ASPHALT) {
                    cfg.rtxWetAsphalt = std::clamp(std::roundf((cfg.rtxWetAsphalt + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_LOCAL_SPEC) {
                    cfg.rtxLocalSpec = std::clamp(std::roundf((cfg.rtxLocalSpec + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 2.0f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_FOLIAGE_GLOW) {
                    cfg.rtxFoliageGlow = std::clamp(std::roundf((cfg.rtxFoliageGlow + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_ATMO_GLOW) {
                    cfg.rtxAtmoGlow = std::clamp(std::roundf((cfg.rtxAtmoGlow + param * 0.1f) * 100.0f) / 100.0f, 0.0f, 1.5f);
                    cfg.rtxStylePreset = VR_RTX_STYLE_CUSTOM;
                } else if (action == ACT_RTX_WATER_REFL) {
                    cfg.rtxWaterReflections = !cfg.rtxWaterReflections;
                    savedNote = cfg.rtxWaterReflections
                        ? (ru ? L"RT-отражения на воде (360°): ВКЛ" : L"360° RT Water Reflections: ON")
                        : (ru ? L"RT-отражения на воде (360°): ВЫКЛ" : L"360° RT Water Reflections: OFF");
                }
                if (action != ACT_RTX_DEBUG_VIEW) {
                    SaveVRConfigUnlocked(cfg);
                }
                VRRtxSettings rs{};
                rs.mode = cfg.rtxMode;
                rs.quality = cfg.rtxQuality;
                rs.reflectQuality = cfg.rtxReflectQuality;
                rs.giStrength = cfg.rtxGiStrength;
                rs.reflectStrength = cfg.rtxReflectStrength;
                rs.shadowStrength = cfg.rtxShadowStrength;
                rs.maxRange = cfg.rtxMaxRange;
                rs.debugView = cfg.rtxDebugView;
                rs.stylePreset = cfg.rtxStylePreset;
                rs.clearcoat = cfg.rtxClearcoat;
                rs.roadSheen = cfg.rtxRoadSheen;
                rs.wetAsphalt = cfg.rtxWetAsphalt;
                rs.localSpec = cfg.rtxLocalSpec;
                rs.foliageGlow = cfg.rtxFoliageGlow;
                rs.atmoGlow = cfg.rtxAtmoGlow;
                rs.waterReflections = cfg.rtxWaterReflections;
                TMVSBridge::UpdateRtxSettings(rs);
                break;
            }
            case ACT_QUICK_AUTO_SETUP: {
                VRRtxStatus rtxSt{};
                VRRtx::GetStatus(rtxSt);
                cfg.tmvsEnabled = true;
                cfg.rtxMode = rtxSt.dxrSupported ? VR_RTX_DXR : VR_RTX_VOXEL;
                cfg.rtxWaterReflections = true;
                cfg.stereoMethod = VR_STEREO_DUAL_EYE;
                cfg.nativeVrResolution = true;
                cfg.vrResolutionScale = 1.00f;
                cfg.quickSetupCompleted = true;
                ApplyRtxStylePresetToConfigUnlocked(cfg, VR_RTX_STYLE_PHOTOREAL);
                OpenXRManager::Get().ResetNativeResRuntimeOk();
                SaveVRConfigUnlocked(cfg);
                postApplyQuickStylePair = true;
                postQuickStyleVal = VR_RTX_STYLE_PHOTOREAL;
                postRtxSettings.mode = cfg.rtxMode;
                postRtxSettings.quality = cfg.rtxQuality;
                postRtxSettings.reflectQuality = cfg.rtxReflectQuality;
                postRtxSettings.giStrength = cfg.rtxGiStrength;
                postRtxSettings.reflectStrength = cfg.rtxReflectStrength;
                postRtxSettings.shadowStrength = cfg.rtxShadowStrength;
                postRtxSettings.maxRange = cfg.rtxMaxRange;
                postRtxSettings.debugView = cfg.rtxDebugView;
                postRtxSettings.stylePreset = cfg.rtxStylePreset;
                postRtxSettings.clearcoat = cfg.rtxClearcoat;
                postRtxSettings.roadSheen = cfg.rtxRoadSheen;
                postRtxSettings.wetAsphalt = cfg.rtxWetAsphalt;
                postRtxSettings.localSpec = cfg.rtxLocalSpec;
                postRtxSettings.foliageGlow = cfg.rtxFoliageGlow;
                postRtxSettings.atmoGlow = cfg.rtxAtmoGlow;
                postRtxSettings.waterReflections = cfg.rtxWaterReflections;
                postPushRtx = true;
                savedNote = rtxSt.dxrSupported
                    ? (ru ? L"Авто-настройка: Hardware RTX (DXR) + Фотореализм + Dual-Eye 1.0x"
                          : L"Auto Setup: Hardware RTX (DXR) + Photoreal + Dual-Eye 1.0x")
                    : (ru ? L"Авто-настройка: 3D Voxel GI (без RT) + Фотореализм + Dual-Eye 1.0x"
                          : L"Auto Setup: 3D Voxel GI (non-RT) + Photoreal + Dual-Eye 1.0x");
                break;
            }
            case ACT_QUICK_DISMISS_ONBOARD: {
                cfg.quickSetupCompleted = true;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_TOGGLE_RANDOM_LOOK: {
                cfg.randomLookMode = !cfg.randomLookMode;
                SaveVRConfigUnlocked(cfg);
                if (cfg.randomLookMode) {
                    postRandomLook = true;
                    savedNote = ru ? L"Случайный свет/небо/погода: ВКЛ" : L"Random Lighting/Sky/Weather: ON";
                } else {
                    savedNote = ru ? L"Случайный свет: ВЫКЛ (ручной выбор по режиму)" : L"Random Lighting: OFF (per-mode saved)";
                }
                break;
            }
            case ACT_SHUFFLE_LOOK_NOW: {
                postRandomLook = true;
                savedNote = ru ? L"Подобран новый гармоничный свет и небо" : L"Applied a new random harmonious look";
                break;
            }
            case ACT_CLEAR_MODE_LOOK: {
                postClearModeLook = true;
                savedNote = ru ? L"Сохранённый свет для этого режима сброшен" : L"Cleared saved lighting for current mode";
                break;
            }
            case ACT_TOGGLE_CHAT_HUD: {
                cfg.enableChatHud = !cfg.enableChatHud;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.enableChatHud
                    ? (ru ? L"3D VR-чат: ВКЛ" : L"3D VR Chat HUD: ON")
                    : (ru ? L"3D VR-чат: ВЫКЛ" : L"3D VR Chat HUD: OFF");
                break;
            }
            case ACT_TOGGLE_CHAT_AUTOFADE: {
                cfg.chatAutoFade = !cfg.chatAutoFade;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CHAT_FADE_SEC: {
                cfg.chatFadeSec = std::clamp(std::roundf(cfg.chatFadeSec + param * 2.0f), 3.0f, 60.0f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CHAT_OPACITY: {
                cfg.chatOpacity = std::clamp(std::roundf((cfg.chatOpacity + param * 0.05f) * 100.0f) / 100.0f, 0.25f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_CHAT_WIDTH: {
                cfg.chatPose.width = std::clamp(std::roundf((cfg.chatPose.width + param * 0.04f) * 100.0f) / 100.0f, 0.20f, 1.20f);
                cfg.chatPose = ClampHudPanelPose(cfg.chatPose);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_PLACE_CHAT_HUD: {
                if (!OpenXRManager::Get().IsInitialized() || (!GameHooks::IsInRace() && !GameHooks::IsInShootMania())) {
                    savedNote = ru ? L"Зайдите в гонку или ShootMania, чтобы двигать чат рукой"
                                   : L"Enter a race or ShootMania to grab & place Chat HUD";
                } else {
                    cfg.enableChatHud = true;
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = REPOS_MODE_CHAT;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_RESET_CHAT_POSE: {
                cfg.chatPose = GetDefaultChatPose();
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Позиция 3D-чата сброшена" : L"3D Chat HUD pose reset";
                break;
            }
            case ACT_CTRL_PEEK_HUD_STEP: {
                cfg.ctrlBindPeekHud = ((cfg.ctrlBindPeekHud + param) % VR_CTRL_BTN_COUNT + VR_CTRL_BTN_COUNT) % VR_CTRL_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_SM_TOGGLE_HIT_INDICATOR: {
                cfg.smEnableHitIndicator = !cfg.smEnableHitIndicator;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.smEnableHitIndicator
                    ? (ru ? L"3D-индикатор попаданий и хитмаркер: ВКЛ" : L"3D Damage Direction & Hitmarker: ON")
                    : (ru ? L"3D-индикатор попаданий и хитмаркер: ВЫКЛ" : L"3D Damage Direction & Hitmarker: OFF");
                break;
            }
            case ACT_PHOTO_TOGGLE_FREE_CAM: {
                if (GameHooks::IsInstalled()) {
                    GameHooks::TogglePhotoMode();
                    savedNote = GameHooks::IsPhotoModeActive()
                        ? (ru ? L"VR Фоторежим: ВКЛ (стик L — полёт, R — поворот, A — фото, B — пауза)"
                              : L"VR Photo Mode: ON (L-stick fly, R-stick turn/elev, A photo, B pause)")
                        : (ru ? L"VR Фоторежим: ВЫКЛ" : L"VR Photo Mode: OFF");
                }
                break;
            }
            case ACT_PHOTO_RESET_CAM: {
                if (GameHooks::IsInstalled()) {
                    GameHooks::ResetPhotoCamToCurrent();
                    savedNote = ru ? L"Камера фоторежима сброшена к машине" : L"Photo camera reset to car";
                }
                break;
            }
            case ACT_PHOTO_PAUSE_TOGGLE: {
                OpenXRManager::Get().SendReplayPauseToggle();
                savedNote = ru ? L"Пауза/воспроизведение повтора (Space)" : L"Replay Pause/Resume (Space)";
                break;
            }
            case ACT_PHOTO_QUICK_SKY: {
                postQuickPhotoSky = param;
                savedNote = ru ? L"Небо фоторежима переключено" : L"Photo Mode sky switched";
                break;
            }
            case ACT_PHOTO_CAPTURE_PNG: {
                OpenXRManager::Get().RequestCleanPhotoCapture();
                savedNote = ru ? L"Захват чистого PNG в Изображения\\Trackmania2_VR_Photos..."
                               : L"Capturing clean PNG to Pictures\\Trackmania2_VR_Photos...";
                break;
            }
            case ACT_TOGGLE_MR_PASSTHROUGH: {
                cfg.enableMrPassthrough = !cfg.enableMrPassthrough;
                SaveVRConfigUnlocked(cfg);
                savedNote = cfg.enableMrPassthrough
                    ? (ru ? L"[EXP] Окно MR Passthrough: ВКЛ" : L"[EXP] MR Passthrough Window: ON")
                    : (ru ? L"[EXP] Окно MR Passthrough: ВЫКЛ" : L"[EXP] MR Passthrough Window: OFF");
                break;
            }
            case ACT_TOGGLE_MR_PT_COCKPIT: {
                cfg.mrPassthroughCockpitOnly = !cfg.mrPassthroughCockpitOnly;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_PLACE_MR_PASSTHROUGH: {
                if (!OpenXRManager::Get().IsInitialized()) {
                    savedNote = ru ? L"Требуется активный VR-шлем (OpenXR)" : L"Requires active OpenXR headset";
                } else {
                    cfg.enableMrPassthrough = true;
                    SaveVRConfigUnlocked(cfg);
                    outStartReposMode = REPOS_MODE_PASSTHROUGH;
                    m_open.store(false, std::memory_order_release);
                    m_hoverWidgetId = -1;
                    m_hoverTipWidgetId = -1;
                    m_pressedWidgetId = -1;
                    m_vrRepeatWidgetId = -1;
                }
                break;
            }
            case ACT_MR_PT_WIDTH: {
                cfg.mrPassthroughPose.width = std::clamp(std::roundf((cfg.mrPassthroughPose.width + param * 0.04f) * 100.0f) / 100.0f, 0.16f, 1.50f);
                cfg.mrPassthroughPose = ClampHudPanelPose(cfg.mrPassthroughPose);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MR_PT_HEIGHT: {
                cfg.mrPassthroughHeight = std::clamp(std::roundf((cfg.mrPassthroughHeight + param * 0.03f) * 100.0f) / 100.0f, 0.12f, 0.85f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MR_PT_FEATHER: {
                cfg.mrPassthroughFeather = std::clamp(std::roundf((cfg.mrPassthroughFeather + param * 0.01f) * 100.0f) / 100.0f, 0.01f, 0.20f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_MR_PT_OPACITY: {
                cfg.mrPassthroughOpacity = std::clamp(std::roundf((cfg.mrPassthroughOpacity + param * 0.05f) * 100.0f) / 100.0f, 0.20f, 1.00f);
                SaveVRConfigUnlocked(cfg);
                break;
            }
            case ACT_RESET_MR_PT_POSE: {
                cfg.mrPassthroughPose = GetDefaultPassthroughPose();
                cfg.mrPassthroughHeight = 0.34f;
                cfg.mrPassthroughFeather = 0.06f;
                cfg.mrPassthroughOpacity = 1.00f;
                SaveVRConfigUnlocked(cfg);
                savedNote = ru ? L"Окно MR Passthrough сброшено" : L"MR Passthrough window reset";
                break;
            }
            case ACT_CTRL_PASSTHROUGH_STEP: {
                cfg.ctrlBindPassthrough = ((cfg.ctrlBindPassthrough + param) % VR_CTRL_BTN_COUNT + VR_CTRL_BTN_COUNT) % VR_CTRL_BTN_COUNT;
                SaveVRConfigUnlocked(cfg);
                break;
            }
            default:
                break;
        }
    }

    if (postApplyQuickStylePair) {
        TMVSBridge::SetEnabled(true);
        TMVSBridge::ApplyVisualStyleTmvsPairing(postQuickStyleVal);
    }
    if (postPushRtx) {
        TMVSBridge::UpdateRtxSettings(postRtxSettings);
    }
    if (postQuickPhotoSky >= 0) {
        TMVSBridge::ApplyQuickPhotoSky(postQuickPhotoSky);
    }
    if (postRandomLook || postSaveModeLook || postClearModeLook) {
        char envKey[64] = {};
        if (!GameHooks::GetActiveEnvKey(envKey, sizeof(envKey)) || envKey[0] == '\0') {
            strcpy_s(envKey, "Global");
        }
        if (postRandomLook) {
            TMVSBridge::ApplyRandomHarmoniousLook(envKey);
        } else if (postClearModeLook) {
            TMVSBridge::ClearSavedLookForEnv(envKey);
        } else if (postSaveModeLook) {
            TMVSBridge::SaveCurrentLookForEnv(envKey);
        }
    }

    if (!savedNote.empty()) {
        SetStatusLocked(savedNote);
    } else {
        m_dirty.store(true, std::memory_order_release);
    }
}

void VRSettingsUI::RebuildCanvasAndUploadLocked() {
    if (!m_dibDC || !m_dibPixels || !m_tex || !m_context) return;

    VRConfig cfg;
    bool ru = false;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        cfg = GetVRConfig();
        ru = IsRussianUiEffective(cfg.uiLanguage);
    }
    const int capAct = m_capturingAction.load(std::memory_order_acquire);
    const int curPage = std::clamp(m_page, 0, PAGE_COUNT - 1);
    const bool simple = cfg.uiSimpleMode;

    const bool hooksReady = GameHooks::IsInstalled();
    const bool inSm   = hooksReady && GameHooks::IsInShootMania();
    const bool inRace = hooksReady && GameHooks::IsInRace();
    const bool isVr   = OpenXRManager::Get().IsInitialized();

    ShootManiaLiveState smLive{};
    ShootManiaHudData smHud{};
    if (inSm) {
        GameHooks::GetShootManiaLiveState(smLive);
        GameHooks::GetShootManiaHudData(smHud);
    }

    // Clear entire 1200x760 canvas
    RECT fullRc{ 0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight) };
    HBRUSH bgBr = CreateSolidBrush(RGB(13, 18, 28));
    FillRect(m_dibDC, &fullRc, bgBr);
    DeleteObject(bgBr);

    DrawBox(m_dibDC, { 1, 1, static_cast<LONG>(kWidth - 1), static_cast<LONG>(kHeight - 1) },
            RGB(13, 18, 28), RGB(50, 74, 106), 24);

    // Chrome Layout Constants
    constexpr int kSideLeft  = 16, kSideRight = 244, kSideTop = 70, kSideBot = 682;
    constexpr int kPaneLeft  = 256, kPaneRight = 1184, kPaneTop = 70, kPaneBot = 682;
    constexpr int kViewLeft  = 264, kViewRight = 1156, kViewTop = 118, kViewBot = 676;
    constexpr int kViewH     = kViewBot - kViewTop;
    constexpr int kScrollX0  = 1162, kScrollX1 = 1180;
    const RECT kViewClipRect{ kViewLeft - 4, kViewTop, kViewRight + 4, kViewBot };

    m_widgets.clear();
    int nextId = 1;
    bool clipToView = false;

    enum BtnStyle : int {
        BTN_DEFAULT = 0,
        BTN_TOGGLE  = 1,
        BTN_ACCENT  = 2,
        BTN_AMBER   = 3,
        BTN_CLOSE   = 4
    };

    auto pushWidget = [&](const RECT& r, int action, int param, bool isButton, const UiTip* tip) -> int {
        RECT eff = r;
        if (clipToView) {
            eff.left   = (std::max)(eff.left,   kViewClipRect.left);
            eff.top    = (std::max)(eff.top,    kViewClipRect.top);
            eff.right  = (std::min)(eff.right,  kViewClipRect.right);
            eff.bottom = (std::min)(eff.bottom, kViewClipRect.bottom);
            if (eff.right <= eff.left || eff.bottom <= eff.top) {
                return -1;
            }
        }
        const int id = nextId++;
        Widget w{};
        w.id = id;
        w.rc = eff;
        w.action = action;
        w.param = param;
        w.isButton = isButton;
        if (tip) {
            w.tipTitleRu = tip->titleRu;
            w.tipTitleEn = tip->titleEn;
            w.tipRu      = tip->bodyRu;
            w.tipEn      = tip->bodyEn;
        }
        m_widgets.push_back(w);
        return id;
    };

    auto addBtnStyled = [&](const RECT& r, int action, int param,
                            const wchar_t* label, bool active, BtnStyle style,
                            const UiTip* tip = nullptr) {
        const int id = pushWidget(r, action, param, true, tip);
        const bool hov = (id != -1 && id == m_hoverWidgetId);

        COLORREF fill   = RGB(28, 41, 60);
        COLORREF border = RGB(56, 80, 110);
        COLORREF txtCol = RGB(238, 246, 255);

        if (style == BTN_CLOSE) {
            fill   = hov ? RGB(178, 50, 58) : RGB(114, 34, 42);
            border = hov ? RGB(255, 118, 118) : RGB(178, 68, 76);
        } else if (style == BTN_TOGGLE) {
            if (active) {
                fill   = hov ? RGB(28, 138, 114) : RGB(20, 108, 90);
                border = hov ? RGB(105, 248, 210) : RGB(62, 214, 178);
                txtCol = RGB(236, 255, 248);
            } else {
                fill   = hov ? RGB(42, 56, 76) : RGB(28, 38, 52);
                border = hov ? RGB(105, 145, 190) : RGB(58, 78, 104);
                txtCol = RGB(176, 194, 216);
            }
        } else if (style == BTN_AMBER) {
            fill   = active ? (hov ? RGB(126, 84, 24) : RGB(98, 66, 20))
                            : (hov ? RGB(64, 46, 22)  : RGB(44, 32, 16));
            border = active ? (hov ? RGB(255, 226, 128) : RGB(246, 192, 74))
                            : (hov ? RGB(246, 192, 74)  : RGB(166, 116, 42));
            txtCol = RGB(255, 232, 172);
        } else if (style == BTN_ACCENT) {
            fill   = hov ? RGB(38, 110, 168) : RGB(24, 80, 126);
            border = hov ? RGB(126, 224, 255) : RGB(74, 184, 244);
        } else {
            if (active) {
                fill   = hov ? RGB(42, 116, 172) : RGB(32, 90, 138);
                border = hov ? RGB(130, 226, 255) : RGB(84, 194, 252);
            } else if (hov) {
                fill   = RGB(42, 62, 90);
                border = RGB(114, 205, 250);
            }
        }
        DrawBox(m_dibDC, r, fill, border, 7);
        DrawStr(m_dibDC, m_fontTab, r, label, txtCol, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    };

    auto addRowBox = [&](int y, int h, const wchar_t* label, int rightKeepW,
                         const UiTip* tip = nullptr, COLORREF labelCol = RGB(234, 242, 250),
                         bool fullWidth = true, int col = 0) -> RECT {
        RECT r = fullWidth
            ? RECT{ 268, y, 1152, y + h }
            : (col == 0 ? RECT{ 268, y, 703, y + h } : RECT{ 717, y, 1152, y + h });
        DrawBox(m_dibDC, r, RGB(21, 31, 45), RGB(35, 51, 73), 8);
        if (tip && (tip->bodyRu || tip->bodyEn)) {
            pushWidget(r, ACT_NONE, 0, false, tip);
        }
        if (label) {
            DrawStr(m_dibDC, m_fontRow,
                    { r.left + 14, r.top, r.right - rightKeepW, r.bottom },
                    label, labelCol, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        }
        return r;
    };

    auto addToggleBtn = [&](const RECT& r, int act, int param, bool on, const UiTip* tip = nullptr, int btnW = 92) {
        addBtnStyled({ r.right - btnW, r.top + 4, r.right - 8, r.bottom - 4 },
                     act, param,
                     on ? (ru ? L"ВКЛ" : L"ON") : (ru ? L"ВЫКЛ" : L"OFF"),
                     on, BTN_TOGGLE, tip);
    };

    auto addStepper = [&](const RECT& r, int valWidth, int act, const wchar_t* valStr,
                          const UiTip* tip = nullptr, int stepLeft = -1, int stepRight = 1,
                          bool arrows = false, int customBtnW = 36) {
        const int btnW = customBtnW;
        const int y1 = r.top + 4;
        const int y2 = r.bottom - 4;
        RECT rPlus{ r.right - 8 - btnW, y1, r.right - 8, y2 };
        RECT rVal{ rPlus.left - 5 - valWidth, y1, rPlus.left - 5, y2 };
        RECT rMinus{ rVal.left - 5 - btnW, y1, rVal.left - 5, y2 };
        addBtnStyled(rMinus, act, stepLeft, arrows ? L"<" : L"-", false, BTN_DEFAULT, tip);
        DrawBox(m_dibDC, rVal, RGB(14, 20, 30), RGB(44, 62, 88), 6);
        DrawStr(m_dibDC, m_fontRow, rVal, valStr, RGB(230, 244, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        addBtnStyled(rPlus, act, stepRight, arrows ? L">" : L"+", false, BTN_DEFAULT, tip);
    };

    auto addSection = [&](int& y, const wchar_t* titleRu, const wchar_t* titleEn, bool amber = false) {
        const wchar_t* title = ru ? titleRu : titleEn;
        DrawStr(m_dibDC, m_fontSection, { 270, y + 4, 1148, y + 24 },
                title, amber ? RGB(248, 198, 92) : RGB(122, 208, 248),
                DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawBox(m_dibDC, { 270, y + 24, 1150, y + 26 },
                amber ? RGB(104, 74, 30) : RGB(36, 56, 82),
                amber ? RGB(104, 74, 30) : RGB(36, 56, 82), 0);
        y += 30;
    };

    auto addInfoBanner = [&](int& y, int h, COLORREF fill, COLORREF bdr,
                             const wchar_t* line1, COLORREF col1,
                             const wchar_t* line2 = nullptr, COLORREF col2 = RGB(160, 205, 228)) {
        RECT r{ 268, y, 1152, y + h };
        DrawBox(m_dibDC, r, fill, bdr, 8);
        if (line2) {
            DrawStr(m_dibDC, m_fontSmall, { r.left + 14, r.top + 4, r.right - 14, r.top + h / 2 },
                    line1, col1, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            DrawStr(m_dibDC, m_fontSmall, { r.left + 14, r.top + h / 2, r.right - 14, r.bottom - 4 },
                    line2, col2, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        } else {
            DrawStr(m_dibDC, m_fontSmall, { r.left + 14, r.top + 2, r.right - 14, r.bottom - 2 },
                    line1, col1, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        }
        y += h + 8;
    };

    auto addUnlockAllBanner = [&](int& y, const wchar_t* msgRu, const wchar_t* msgEn, const UiTip* tip = nullptr) {
        RECT r{ 268, y, 1152, y + 36 };
        DrawBox(m_dibDC, r, RGB(18, 28, 42), RGB(44, 68, 98), 8);
        DrawStr(m_dibDC, m_fontSmall, { r.left + 14, r.top, r.right - 224, r.bottom },
                ru ? msgRu : msgEn, RGB(158, 196, 228), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        addBtnStyled({ r.right - 216, r.top + 4, r.right - 8, r.bottom - 4 },
                     ACT_SET_UI_MODE, 0,
                     ru ? L"Показать все опции" : L"Show All Options",
                     false, BTN_ACCENT, tip);
        y += 44;
    };

    // =========================================================================
    // 1. HEADER BAR (x=16..1184, y=12..62)
    // =========================================================================
    DrawBox(m_dibDC, { 16, 12, static_cast<LONG>(kWidth - 16), 62 },
            RGB(20, 30, 44), RGB(38, 56, 82), 10);

    DrawStr(m_dibDC, m_fontTitle, { 28, 16, 212, 58 }, L"ManiaPlanet VR",
            RGB(145, 224, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

    DrawBox(m_dibDC, { 214, 21, 314, 53 },
            isVr ? RGB(16, 56, 44) : RGB(44, 36, 24),
            isVr ? RGB(52, 200, 148) : RGB(196, 144, 60), 7);
    DrawStr(m_dibDC, m_fontSmall, { 216, 21, 312, 53 },
            isVr ? L"OpenXR VR" : (ru ? L"Монитор" : L"Desktop"),
            isVr ? RGB(130, 252, 200) : RGB(248, 208, 130),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    wchar_t ctxBuf[128] = {};
    if (inSm) {
        if (smHud.valid && smHud.isSpawned) {
            swprintf_s(ctxBuf, ru ? L"ShootMania | Броня %d/%d | Патр. %d/%d"
                                  : L"ShootMania | Armor %d/%d | Ammo %d/%d",
                       smHud.armor, (std::max)(smHud.armorMax, smHud.armor),
                       smHud.ammoShots, smHud.ammoMaxShots);
        } else {
            wcscpy_s(ctxBuf, ru ? L"ShootMania Storm (активен)" : L"ShootMania Storm (Active)");
        }
    } else {
        std::wstring hdrProfW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
        swprintf_s(ctxBuf, ru ? L"Авто/режим: %ls" : L"Profile: %ls", hdrProfW.c_str());
    }
    DrawBox(m_dibDC, { 322, 21, 616, 53 }, RGB(17, 34, 52), RGB(46, 108, 158), 7);
    DrawStr(m_dibDC, m_fontSmall, { 330, 21, 608, 53 }, ctxBuf,
            inSm ? RGB(140, 248, 204) : RGB(162, 224, 255),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);

    static const UiTip kTipSimpleMode{
        L"Режим меню: Базовый / Все опции", L"Menu Complexity: Simple / All",
        L"Базовый режим скрывает редкие тонкие параметры; 'Все опции' открывает полный набор настроек.",
        L"Simple mode hides advanced/niche sliders; 'All' exposes every tuning and [EXP] option."
    };
    addBtnStyled({ 624, 20, 720, 54 }, ACT_SET_UI_MODE, 1,
                 ru ? L"Базовый" : L"Simple", simple, BTN_DEFAULT, &kTipSimpleMode);
    addBtnStyled({ 722, 20, 822, 54 }, ACT_SET_UI_MODE, 0,
                 ru ? L"Все опции" : L"All Opts", !simple, BTN_DEFAULT, &kTipSimpleMode);

    static const UiTip kTipRecenterHdr{
        L"Быстрое рецентрирование VR", L"Quick VR Recenter",
        L"Ставит текущий взгляд прямо по центру и переносит меню VR прямо перед глазами.",
        L"Resets current HMD forward yaw/position and re-anchors the VR menu directly in front of you."
    };
    addBtnStyled({ 832, 20, 954, 54 }, ACT_RECENTER_VR, 0,
                 ru ? L"Рецентр" : L"Recenter", false, BTN_ACCENT, &kTipRecenterHdr);

    static const UiTip kTipLang{
        L"Язык интерфейса VR", L"Interface Language",
        L"Мгновенно переключает язык всех разделов меню и 3D-панелей HUD (RU / EN).",
        L"Instantly switches language across all settings pages and 3D HUD cards (EN / RU)."
    };
    addBtnStyled({ 964, 20, 1020, 54 }, ACT_SET_LANG, VR_LANG_EN, L"EN", !ru, BTN_DEFAULT, &kTipLang);
    addBtnStyled({ 1026, 20, 1082, 54 }, ACT_SET_LANG, VR_LANG_RU, L"RU", ru, BTN_DEFAULT, &kTipLang);

    static const UiTip kTipClose{
        L"Закрыть меню настроек", L"Close Settings Menu",
        L"Закрывает окно и возвращается в игру (или нажмите Esc / клавишу меню).",
        L"Closes the settings panel and returns to the game (or press Esc / menu toggle key)."
    };
    addBtnStyled({ 1096, 20, 1172, 54 }, ACT_CLOSE, 0, L"X", false, BTN_CLOSE, &kTipClose);

    // =========================================================================
    // 2. LEFT NAVIGATION SIDEBAR (x=16..244, y=70..682)
    // =========================================================================
    DrawBox(m_dibDC, { kSideLeft, kSideTop, kSideRight, kSideBot },
            RGB(17, 24, 37), RGB(34, 50, 74), 10);

    auto addSidebarItem = [&](int y, int h, int pageId, const wchar_t* labelRu, const wchar_t* labelEn,
                              const UiTip* tip = nullptr, bool amber = false) {
        RECT r{ 24, y, 236, y + h };
        const bool sel = (curPage == pageId);
        const int id = pushWidget(r, ACT_SET_PAGE, pageId, true, tip);
        const bool hov = (id != -1 && id == m_hoverWidgetId);

        COLORREF fill   = sel ? (amber ? RGB(66, 46, 20) : RGB(26, 60, 94))
                              : (hov ? RGB(28, 40, 58) : RGB(21, 30, 44));
        COLORREF border = sel ? (amber ? RGB(246, 192, 74) : RGB(78, 186, 248))
                              : (hov ? RGB(62, 92, 130) : RGB(28, 40, 58));
        COLORREF txt    = sel ? (amber ? RGB(255, 228, 152) : RGB(238, 248, 255))
                              : (amber ? RGB(236, 198, 132) : RGB(192, 212, 236));
        DrawBox(m_dibDC, r, fill, border, 7);
        if (sel) {
            COLORREF barCol = amber ? RGB(252, 202, 82) : RGB(88, 218, 255);
            DrawBox(m_dibDC, { r.left + 2, r.top + 5, r.left + 6, r.bottom - 5 }, barCol, barCol, 2);
        }
        DrawStr(m_dibDC, sel ? m_fontTab : m_fontRow, { r.left + 14, r.top, r.right - 8, r.bottom },
                ru ? labelRu : labelEn, txt, DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    };

    auto addSidebarHeader = [&](int y, const wchar_t* txtRu, const wchar_t* txtEn, bool isLive) {
        const wchar_t* t = ru ? txtRu : txtEn;
        if (isLive) {
            DrawBox(m_dibDC, { 26, y + 6, 33, y + 13 }, RGB(64, 238, 168), RGB(64, 238, 168), 6);
            DrawStr(m_dibDC, m_fontSection, { 38, y, 236, y + 20 }, t,
                    RGB(118, 244, 192), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        } else {
            DrawStr(m_dibDC, m_fontSection, { 26, y, 236, y + 20 }, t,
                    RGB(122, 156, 194), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        }
    };

    static const UiTip kTipSideQuick{ L"Быстрый старт и пресеты", L"Quick Start & Presets",
        L"Готовые профили комфорта/FPS и самые важные настройки активной игры в одном месте.",
        L"One-click VR presets and essential controls tailored to your currently running game." };
    static const UiTip kTipSideTmCam{ L"Trackmania: Камера и салон", L"Trackmania: Camera & Cockpit",
        L"Пресет сиденья, смещение X/Y/Z, горизонт, скрытие стёкол, анти-пересвет и дальние тени.",
        L"Seat preset, XYZ offset, horizon lock, cockpit glass toggle, exposure fix & distant shadows." };
    static const UiTip kTipSideTmWhl{ L"Trackmania: Руль и FFB", L"Trackmania: Wheel & FFB",
        L"Выбор стика или воздушного 3D-руля, расположение руками, 3D-руки и каналы вибрации.",
        L"Thumbstick vs 3D Air Wheel steering, hand orientation angles and driving FFB tuning." };
    static const UiTip kTipSideTmHud{ L"Trackmania: HUD гонки", L"Trackmania: Race HUD",
        L"7 независимых 3D-панелей в кабине, скрытие 2D UI и настройка рукой.",
        L"7 modular cockpit 3D telemetry panels, 2D UI suppression & Grab-to-Place positioning." };
    static const UiTip kTipSideTmExp{ L"Trackmania: Комфорт [EXP]", L"Trackmania: Comfort [EXP]",
        L"Виньетка, плавные переходы, инерция головы, 3D-зеркало заднего вида и стол-диорама.",
        L"Comfort vignette, fade transitions, G-Force head, 3D Rearview Mirror & Tabletop Diorama." };
    static const UiTip kTipSideSmCbt{ L"ShootMania: Прицел и отдача", L"ShootMania: Aim & Recoil",
        L"Прицеливание рукой/головой, поворот, ходьба, тело от 1-го лица, отдача и виброотдача боя.",
        L"Hand/HMD aiming, smooth/snap turning, walk basis, 1st-person body, recoil & combat haptics." };
    static const UiTip kTipSideSmHud{ L"ShootMania: HUD боя", L"ShootMania: Combat HUD",
        L"4 боевые карточки с привязкой к визору, запястью или оружию и настройкой рукой в VR.",
        L"4 modular combat cards anchored to Head Visor, Left Wrist or Weapon Hand with Grab-to-Place." };
    static const UiTip kTipSideSmBnd{ L"ShootMania: Боевые кнопки", L"ShootMania: Combat Binds",
        L"Переназначение выстрела, джетпака, прыжка и слотов 1–4 на кнопки VR-контроллеров.",
        L"Rebind Fire, Jetpack/Action, Jump and Skill Slots 1–4 across VR controller buttons." };
    static const UiTip kTipSideDisp{ L"Общие: Графика и VR", L"General: Display & VR",
        L"Режим VR/кинотеатр, Dual-Eye/AER, разрешение шлема, зеркало на экран, FSR/NIS и масштаб.",
        L"6DoF/Quad, Dual-Eye/AER stereo, HMD resolution, Desktop Mirror, upscaling & world scale." };
    static const UiTip kTipSideShaders{ L"Общие: Шейдеры (TM-Vibrant-Shaders)", L"General: Shaders (TMVS)",
        L"Встроенное ядро TM-Vibrant-Shaders: пресеты, свет, небеса, погода со звуком и [EXP] рискованные эффекты для VR.",
        L"Built-in TM-Vibrant-Shaders core: presets, lighting, custom skies, weather audio & [EXP] VR-risky effects." };
    static const UiTip kTipSideEdit{ L"Общие: Редакторы карт и авто", L"General: Map & Car Editors",
        L"Режим VR для редактора трасс и покраски машин, масштаб карты и подсказки кнопок.",
        L"VR UI mode for Map Editor & Car Painter, map scale and controller cheat-sheet overlay." };
    static const UiTip kTipSideCtrl{ L"Общие: Контроллеры", L"General: Controllers",
        L"Профиль шлема OpenXR, мёртвая зона, 3D-модели в меню и кнопка вызова этого меню.",
        L"OpenXR controller profile, thumbstick deadzone, 3D menu models & VR menu toggle combo." };
    static const UiTip kTipSideKeys{ L"Общие: Горячие клавиши", L"General: Keybinds",
        L"Назначение клавиш клавиатуры, включая пресет для компактных 60%/80% клавиатур.",
        L"Keyboard shortcut bindings including one-click 60%/80% tenkeyless compact preset." };

    int sy = 78;
    addSidebarItem(sy, 34, PAGE_QUICK, L"★ Быстрый старт", L"★ Quick Start", &kTipSideQuick);
    sy += 42;

    addSidebarHeader(sy, L"TRACKMANIA", L"TRACKMANIA", inRace); sy += 21;
    addSidebarItem(sy, 30, PAGE_TM_CAMERA,  L"Камера и салон", L"Camera & Cockpit", &kTipSideTmCam); sy += 33;
    addSidebarItem(sy, 30, PAGE_TM_WHEEL,   L"Руль и FFB",     L"Wheel & FFB",      &kTipSideTmWhl); sy += 33;
    addSidebarItem(sy, 30, PAGE_TM_HUD,     L"HUD гонки",      L"Race HUD",         &kTipSideTmHud); sy += 33;
    addSidebarItem(sy, 30, PAGE_TM_COMFORT, L"Комфорт [EXP]",  L"Comfort [EXP]",    &kTipSideTmExp, true); sy += 39;

    addSidebarHeader(sy, L"SHOOTMANIA", L"SHOOTMANIA", inSm); sy += 21;
    addSidebarItem(sy, 30, PAGE_SM_COMBAT,  L"Прицел и отдача", L"Aim & Recoil",    &kTipSideSmCbt); sy += 33;
    addSidebarItem(sy, 30, PAGE_SM_HUD,     L"HUD боя",         L"Combat HUD",      &kTipSideSmHud); sy += 33;
    addSidebarItem(sy, 30, PAGE_SM_BINDS,   L"Боевые кнопки",   L"Combat Binds",    &kTipSideSmBnd); sy += 39;

    addSidebarHeader(sy, L"ОБЩИЕ", L"GENERAL", false); sy += 21;
    addSidebarItem(sy, 28, PAGE_GEN_DISPLAY,     L"Графика и VR",     L"Display & VR",    &kTipSideDisp); sy += 31;
    addSidebarItem(sy, 28, PAGE_GEN_SHADERS,     L"Шейдеры (TMVS)",   L"Shaders (TMVS)",  &kTipSideShaders); sy += 31;
    addSidebarItem(sy, 28, PAGE_GEN_EDITORS,     L"Редакторы",        L"Editors",         &kTipSideEdit); sy += 31;
    addSidebarItem(sy, 28, PAGE_GEN_CONTROLLERS, L"Контроллеры",      L"Controllers",     &kTipSideCtrl); sy += 31;
    addSidebarItem(sy, 28, PAGE_GEN_KEYBINDS,    L"Клавиши",          L"Keybinds",        &kTipSideKeys);

    // Bottom sidebar mode status box (y=600..674)
    DrawBox(m_dibDC, { 24, 600, 236, 674 }, RGB(19, 28, 42), RGB(40, 62, 92), 8);
    DrawStr(m_dibDC, m_fontSmall, { 32, 605, 228, 628 },
            simple ? (ru ? L"Режим: Базовый" : L"Mode: Simple")
                   : (ru ? L"Режим: Все опции" : L"Mode: All Options"),
            simple ? RGB(145, 224, 255) : RGB(248, 212, 130),
            DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    addBtnStyled({ 32, 632, 228, 666 }, ACT_SET_UI_MODE, -1,
                 simple ? (ru ? L"Показать все опции" : L"Switch to All")
                        : (ru ? L"Скрыть сложные" : L"Switch to Simple"),
                 !simple, BTN_ACCENT, &kTipSimpleMode);

    // =========================================================================
    // 3. RIGHT CONTENT PANE FRAME + PAGE HEADER (x=256..1184, y=70..682)
    // =========================================================================
    DrawBox(m_dibDC, { kPaneLeft, kPaneTop, kPaneRight, kPaneBot },
            RGB(17, 25, 38), RGB(34, 50, 74), 10);

    const wchar_t* pageTitle = L"";
    const wchar_t* pageDesc  = L"";
    switch (curPage) {
        case PAGE_QUICK:
            pageTitle = ru ? L"Быстрый старт — готовые пресеты и главное" : L"Quick Start — Presets & Essentials";
            pageDesc  = ru ? L"Выберите готовый профиль под комфорт или FPS, либо настройте ключевые опции активной игры."
                           : L"Pick a 1-click preset for comfort or max FPS, or tweak essential controls for the current game.";
            break;
        case PAGE_TM_CAMERA:
            pageTitle = ru ? L"Trackmania — Камера, сиденье и обзор" : L"Trackmania — Camera, Seat & Visibility";
            pageDesc  = ru ? L"Настройка положения водителя, горизонта, лобового стекла, анти-пересвета салона и теней дальних машин."
                           : L"Configure cockpit seat offset, horizon lock, windshield glass, anti-blowout exposure and distant shadows.";
            break;
        case PAGE_TM_WHEEL:
            pageTitle = ru ? L"Trackmania — Руль и виброотдача (FFB)" : L"Trackmania — Steering Wheel & FFB";
            pageDesc  = ru ? L"Выбор между управлением стиком или виртуальным 3D-рулём в воздухе и тонкая настройка FFB-отдачи."
                           : L"Choose between Thumbstick or 3D Air Steering Wheel, tune 3D hand pose and haptic FFB feedback.";
            break;
        case PAGE_TM_HUD:
            pageTitle = ru ? L"Trackmania — Модульный 3D HUD гонки" : L"Trackmania — Modular 3D Race HUD";
            pageDesc  = ru ? L"7 отдельных карточек телеметрии в салоне (спидометр, таймер, чекпоинты, шины, компас) и размер."
                           : L"7 independent cockpit cards (speed, timer, splits, tires, compass) with Grab-to-Place setup.";
            break;
        case PAGE_TM_COMFORT:
            pageTitle = ru ? L"Trackmania — Комфорт и экспериментальное [EXP]" : L"Trackmania — Comfort & Experimental [EXP]";
            pageDesc  = ru ? L"Виньетка, плавные переходы, реакции камеры на перегрузки, 3D-зеркало заднего вида и диорама повторов."
                           : L"Comfort vignette, smooth fade transitions, G-Force / Look-to-Apex, 3D Rearview Mirror & Tabletop Diorama.";
            break;
        case PAGE_SM_COMBAT:
            pageTitle = ru ? L"ShootMania Storm — Прицеливание, тело и отдача" : L"ShootMania Storm — Aim, Body & Recoil";
            pageDesc  = ru ? L"Наведение рукой или взглядом, плавный/щелчковый поворот, 1-е лицо и пружинная отдача с виброотдачей."
                           : L"Controller/HMD aiming, turning, walk basis, 1st-person body visibility, recoil & combat haptics.";
            break;
        case PAGE_SM_HUD:
            pageTitle = ru ? L"ShootMania Storm — Модульный 3D HUD боя" : L"ShootMania Storm — Modular Combat HUD";
            pageDesc  = ru ? L"4 карточки (Броня, Оружие, Таймер, Счёт) с привязкой к визору, запястью или оружию."
                           : L"4 combat cards (Armor, Weapon, Timer, Score) anchored to Head Visor, Left Wrist or Weapon Hand.";
            break;
        case PAGE_SM_BINDS:
            pageTitle = ru ? L"ShootMania Storm — Боевые кнопки VR" : L"ShootMania Storm — Combat Controller Binds";
            pageDesc  = ru ? L"Гибкая привязка стрельбы, джетпака, прыжка и слотов оружия/навыков к контроллерам."
                           : L"Rebind Fire, Jetpack/Action, Jump and Slots 1–4 across any VR controller buttons.";
            break;
        case PAGE_GEN_DISPLAY:
            pageTitle = ru ? L"Общие — Графика, стерео и разрешение" : L"General — Display, Stereo & Resolution";
            pageDesc  = ru ? L"Настройки OpenXR, Dual-Eye/AER, разрешение шлема, зеркало на монитор и [EXP] апскейлеры (TM и SM)."
                           : L"OpenXR stereo, Dual-Eye/AER, native HMD resolution, desktop mirror and [EXP] upscaling for both games.";
            break;
        case PAGE_GEN_SHADERS:
            pageTitle = ru ? L"Общие — Шейдеры TMVS, Voxel GI и RTX" : L"General — TMVS Shaders, Voxel GI & RTX";
            pageDesc  = ru ? L"Единый выбор движка света (Стандарт / 3D Voxel GI без RT / Hardware RTX) без конфликтов и лишней нагрузки."
                           : L"Unified Lighting Engine (Standard / 3D Voxel GI non-RT / Hardware RTX) with auto conflict-muting.";
            break;
        case PAGE_GEN_EDITORS:
            pageTitle = ru ? L"Общие — Редактор карт и покраска авто" : L"General — Map Editor & Car Painter";
            pageDesc  = ru ? L"Как отображать интерфейс редакторов в VR (на руке / пульт / полный) и масштаб мира карты."
                           : L"Configure VR panel layout in Map Editor & Car Painter, map world scale and controller hint cards.";
            break;
        case PAGE_GEN_CONTROLLERS:
            pageTitle = ru ? L"Общие — VR-контроллеры и глобальные кнопки" : L"General — Controllers & Global Shortcuts";
            pageDesc  = ru ? L"Выбор профиля контроллеров OpenXR, мёртвая зона стиков и шорткаты мода (Рецентр / Камера / Меню)."
                           : L"OpenXR controller profile, thumbstick deadzone, 3D menu shells & global VR shortcut bindings.";
            break;
        case PAGE_GEN_KEYBINDS:
            pageTitle = ru ? L"Общие — Горячие клавиши клавиатуры" : L"General — Keyboard Shortcuts";
            pageDesc  = ru ? L"Кликните кнопку справа и нажмите новую клавишу или комбинацию (Esc — отмена, Del — отвязать)."
                           : L"Click any bind button then press a key or combo (Esc cancels, Del/Bksp clears the binding).";
            break;
    }

    DrawStr(m_dibDC, m_fontTab, { 270, 74, 1170, 96 }, pageTitle,
            RGB(238, 246, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    DrawStr(m_dibDC, m_fontSmall, { 270, 94, 1170, 113 }, pageDesc,
            RGB(148, 184, 218), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    DrawBox(m_dibDC, { 264, 115, 1176, 117 }, RGB(38, 58, 84), RGB(38, 58, 84), 0);

    // =========================================================================
    // 4. SCROLLABLE VIEWPORT CONTENT
    // =========================================================================
    const int savedDc = SaveDC(m_dibDC);
    IntersectClipRect(m_dibDC, kViewClipRect.left, kViewClipRect.top, kViewClipRect.right, kViewClipRect.bottom);
    clipToView = true;

    int y = kViewTop + 6 - m_scrollY;
    int maxAbsBottom = kViewTop + 6;
    auto trackBottom = [&](int botY) {
        const int absBot = botY + m_scrollY;
        if (absBot > maxAbsBottom) maxAbsBottom = absBot;
    };

    wchar_t buf[160] = {};

    // Reusable tooltips
    static const UiTip kTipPresetComfort{
        L"Пресет 'Комфорт'", L"Comfort Preset",
        L"Фиксация горизонта 70%, средняя виньетка, плавное затемнение при переходах, поворот щелчками 45° и Dual-Eye.",
        L"70% horizon lock, medium spin vignette, load/respawn fade, 45° snap turn in SM and Dual-Eye stereo." };
    static const UiTip kTipPresetBalanced{
        L"Пресет 'Баланс' (рекомендуется)", L"Balanced Preset (Recommended)",
        L"Dual-Eye 1.00x, полный наклон в трассе, скрытие стёкол, анти-пересвет и дальние тени TM, плавный поворот и отдача SM.",
        L"Dual-Eye 1.00x, no vignette, glass/exposure/shadow fixes in TM, smooth turn, recoil & combat haptics in SM." };
    static const UiTip kTipPresetMaxFps{
        L"Пресет 'Макс. FPS'", L"Max FPS Preset",
        L"Масштаб 0.85x + AMD FSR 1.0 (резкость 40%) + обрезка краёв FOV 85% + OpenXR Depth SSW, отключает 3D-зеркало и VSync.",
        L"0.85x render scale + AMD FSR 1.0 (40% sharpen) + 85% FOV edge crop + OpenXR Depth, disables mirror & VSync." };

    static const UiTip kTipStereo{
        L"Метод стерео: Оба глаза / По очереди", L"Stereo Method: Dual-Eye vs AER",
        L"Dual-Eye рендерит оба глаза за один кадр без задержки между глазами. AER по очереди снижает нагрузку на слабых ПК.",
        L"Dual-Eye renders both eyes in one frame (smooth, zero eye lag). AER alternates eyes per frame for older GPUs." };
    static const UiTip kTipResScale{
        L"Масштаб рендера VR", L"VR Resolution Scale",
        L"Множитель нативного разрешения шлема. <1.00x повышает FPS, >1.00x даёт суперсэмплинг и чёткость вдали.",
        L"Multiplier of headset native resolution. Below 1.00x boosts FPS; above 1.00x sharpens distant track detail." };
    static const UiTip kTipMirrorMode{
        L"Зеркало игры на мониторе ПК", L"Desktop Window Mirror Mode",
        L"'Стабильный' и 'Один глаз' убирают рывки на мониторе (удобно для записи и стримов). 'Выключен' экономит GPU.",
        L"Stabilized / Single Eye remove jitter on the PC window for recording. Off/Black saves desktop blit overhead." };
    static const UiTip kTipPerfStats{
        L"Монитор производительности FPS / ms", L"Performance Monitor Overlay",
        L"Показывает плавающую VR-карточку FPS, CPU/GPU мс, метод стерео и предупреждение о репроекции (SSW/ASW).",
        L"Displays a floating VR card with FPS, CPU/GPU frametimes, stereo mode and reprojection status." };

    static const UiTip kTipTmPreset{
        L"Пресет камеры водителя", L"Driver Camera Preset",
        L"Переключает левый/правый/центр руль, капот или стандартную 3-ю камеру. Настройки запоминаются под каждую модель авто.",
        L"Switches Left/Right/Center cockpit, Hood or default game camera. Saved separately for every car model." };
    static const UiTip kTipTmHorizon{
        L"Фиксация горизонта в машине", L"Horizon Lock Strength",
        L"Удерживает взгляд горизонтально на петлях и поворотах: 0% — полное следование за авто, 100% — полный комфорт.",
        L"Stabilizes camera roll/pitch on walls and loops: 0% rolls with the car, 100% stays level with world horizon." };
    static const UiTip kTipTmSteer{
        L"Способ руления VR-контроллерами", L"VR Steering Mode",
        L"Выбор между управлением левым стиком или хватом за виртуальный 3D-руль (кнопки Grip). Клавиатура и рули ПК работают всегда.",
        L"Steer with Left Thumbstick or grab the virtual 3D Air Steering Wheel with Grip. Keyboard & physical wheels still work." };
    static const UiTip kTipTmGlass{
        L"Скрывать лобовое стекло", L"Hide Cockpit Glass",
        L"Убирает бликующие и тёмные материалы стёкол в видах из салона и капота, оставляя их на 3-м лице.",
        L"Removes distracting tinted/reflective glass meshes in Cockpit & Hood views while keeping them on 3rd-person view." };
    static const UiTip kTipTmHideHud{
        L"Скрывать стандартный 2D HUD", L"Hide Standard 2D Game HUD",
        L"Прячет плоский 2D-интерфейс гонки (спидометр и таймер), автоматически возвращая его на паузе, Tab, финише и подиуме.",
        L"Hides ManiaPlanet's flat 2D race HUD while driving and auto-restores it on Finish, Pause, Tab & Podium." };
    static const UiTip kTipTmExpFix{
        L"Анти-пересвет салона", L"Cockpit Auto-Exposure Fix",
        L"Изолирует замер яркости только за окном, чтобы трасса не выжигалась белым в закрытом салоне и без поломок в тоннелях.",
        L"Masks dark cockpit interiors (<1.85m) from auto-exposure metering so daylight stays crisp without breaking tunnels." };
    static const UiTip kTipTmExpBias{
        L"Сдвиг экспозиции салона (EV)", L"Cockpit Exposure Bias (EV)",
        L"Тонкая коррекция яркости трассы при виде из салона (-1.5 EV темнее .. +1.5 EV светлее).",
        L"Fine brightness adjustment for cockpit daylight view (-1.5 EV darker to +1.5 EV brighter)." };
    static const UiTip kTipTmShadows{
        L"Тени дальних машин", L"Distant Car Shadows",
        L"Расширяет каскады теней PSSM на дальних соперников, чтобы машины на дороге не казались 'парящими'.",
        L"Extends PSSM shadow cascades cleanly onto distant cars so opponents feel grounded on the track." };
    static const UiTip kTipTmShadowDist{
        L"Дальность теней (множитель)", L"Shadow Distance Scale",
        L"Увеличивает дистанцию отрисовки теней от 1.00x до 4.00x.",
        L"Multiplies distant car & track shadow cascade reach from 1.00x up to 4.00x." };

    static const UiTip kTipSmAim{
        L"Режим прицеливания (ShootMania)", L"Aiming Mode (ShootMania)",
        L"'Правая рука' — 3D-прицел следует за правым контроллером; 'Голова' — взглядом HMD; 'Классика' — мышью.",
        L"Right Hand points weapon/crosshair with VR controller; Head aims with HMD gaze; Classic keeps normal mouse aim." };
    static const UiTip kTipSmTurn{
        L"Режим поворота правым стиком", L"Right-Stick Turn Mode",
        L"'Щелчок 30°/45°' комфортнее против укачивания; 'Плавный' вращает непрерывно с заданной скоростью.",
        L"Snap 30°/45° avoids motion sickness; Smooth rotates continuously at the configured speed." };
    static const UiTip kTipSmBody{
        L"Оригинальное 3D тело и оружие", L"Original 3D Body & Gun",
        L"Синхронизирует руки и оружие персонажа ShootMania с вашими VR-контроллерами в пространстве.",
        L"Synchronizes ShootMania's native 3D arms and wrist weapon with your VR headset & controllers." };
    static const UiTip kTipSmTorso{
        L"Скрыть торс от 1-го лица", L"Hide Torso in 1st Person",
        L"Прячет нагрудник и тело в 1-м лице, оставляя только руки и оружие — чтобы грудь не перекрывала обзор вниз.",
        L"Hides chest/torso geometry in 1st-person VR so only arms & weapon remain, keeping downward sightlines clear." };
    static const UiTip kTipSmRecoil{
        L"Визуальная отдача 3D-оружия", L"Visual 3D Weapon Recoil",
        L"Пружинный откат и подброс руки при каждом выстреле (Laser/Rocket/Nucleus/Arrow). Серверный прицел не сбивается!",
        L"Spring-damped kickback/pitch/roll on your 3D hand mesh per shot. Purely visual — server aim stays 100% accurate!" };
    static const UiTip kTipSmHaptics{
        L"Боевая виброотдача контроллеров", L"Combat Weapon Haptics",
        L"Уникальный тактильный отклик для каждого вида оружия при выстреле.",
        L"Tailored OpenXR vibration impulse and frequency profile per ShootMania weapon." };
    static const UiTip kTipSmHideHud{
        L"Скрывать стандартный 2D HUD боя", L"Hide Standard Combat 2D HUD",
        L"Прячет стандартные полоски интерфейса в активном бою (возвращаются на паузе и по Tab) в пользу 3D-карточек.",
        L"Hides flat 2D ShootMania HUD during live combat (auto-restores on Pause/Tab) in favor of 3D cards." };

    if (curPage == PAGE_QUICK) {
        if (!cfg.quickSetupCompleted) {
            DrawBox(m_dibDC, { 268, y, 1152, y + 66 }, RGB(18, 48, 66), RGB(68, 198, 224), 9);
            DrawStr(m_dibDC, m_fontTab, { 282, y + 6, 740, y + 32 },
                    ru ? L"Добро пожаловать! Быстрая настройка VR + RTX" : L"Welcome! Quick VR + RTX Setup",
                    RGB(220, 248, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            DrawStr(m_dibDC, m_fontSmall, { 282, y + 32, 740, y + 58 },
                    ru ? L"Подберём движок света (DXR или Voxel GI), стиль Фотореализм и Dual-Eye 1.0x."
                       : L"Pick DXR or Voxel GI automatically, Photoreal AgX style & Dual-Eye 1.0x.",
                    RGB(165, 222, 245), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            addBtnStyled({ 748, y + 14, 948, y + 52 }, ACT_QUICK_AUTO_SETUP, 0,
                         ru ? L"Авто-настройка" : L"Auto Setup", true, BTN_TOGGLE);
            addBtnStyled({ 956, y + 14, 1068, y + 52 }, ACT_RECENTER_VR, 0,
                         ru ? L"Рецентр" : L"Recenter", false, BTN_ACCENT);
            addBtnStyled({ 1076, y + 14, 1142, y + 52 }, ACT_QUICK_DISMISS_ONBOARD, 0,
                         ru ? L"Скрыть" : L"Hide", false, BTN_DEFAULT);
            y += 74;
        }
        addSection(y, L"ГОТОВЫЕ ПРЕСЕТЫ VR (В 1 КЛИК)", L"1-CLICK VR PRESETS");
        {
            const bool isComfort = (cfg.horizonLock >= 0.60f && cfg.comfortVignette != VR_VIGNETTE_OFF &&
                                    cfg.driveSteerMode == VR_STEER_THUMBSTICK);
            const bool isMaxFps  = (cfg.vrUpscalerMode == VR_UPSCALE_FSR1 && cfg.vrResolutionScale <= 0.88f &&
                                    cfg.fovCropScale <= 0.90f);
            const bool isBalanced = !isComfort && !isMaxFps && (cfg.stereoMethod == VR_STEREO_DUAL_EYE) &&
                                    cfg.vrResolutionScale >= 0.98f && (cfg.horizonLock <= 0.05f);

            const struct {
                int id;
                const wchar_t* titleRu; const wchar_t* titleEn;
                const wchar_t* subRu;   const wchar_t* subEn;
                bool active;
                const UiTip* tip;
            } kPresets[3] = {
                { 0, L"Комфорт", L"Comfort",
                  L"Горизонт 70% • Виньетка • Щелчки 45°", L"70% Horizon • Vignette • 45° Snap",
                  isComfort, &kTipPresetComfort },
                { 1, L"Баланс", L"Balanced",
                  L"Dual-Eye 1.0x • Полный эффект VR", L"Dual-Eye 1.0x • Full Immersion",
                  isBalanced, &kTipPresetBalanced },
                { 2, L"Макс. FPS", L"Max FPS",
                  L"0.85x + FSR 1.0 • Кроп FOV 85%", L"0.85x + FSR 1.0 • 85% FOV Crop",
                  isMaxFps, &kTipPresetMaxFps }
            };
            const int cw = 286, gap = 13;
            for (int i = 0; i < 3; ++i) {
                RECT rc{ 268 + i * (cw + gap), y, 268 + i * (cw + gap) + cw, y + 66 };
                const int id = pushWidget(rc, ACT_APPLY_QUICK_PRESET, kPresets[i].id, true, kPresets[i].tip);
                const bool hov = (id != -1 && id == m_hoverWidgetId);
                const bool act = kPresets[i].active;
                COLORREF fill = act ? (hov ? RGB(28, 120, 102) : RGB(20, 92, 78))
                                    : (hov ? RGB(38, 56, 82)   : RGB(23, 35, 52));
                COLORREF bdr  = act ? (hov ? RGB(105, 248, 210) : RGB(62, 214, 178))
                                    : (hov ? RGB(114, 206, 252) : RGB(48, 72, 104));
                DrawBox(m_dibDC, rc, fill, bdr, 9);
                DrawStr(m_dibDC, m_fontTab, { rc.left + 10, rc.top + 8, rc.right - 10, rc.top + 34 },
                        ru ? kPresets[i].titleRu : kPresets[i].titleEn,
                        act ? RGB(232, 255, 246) : RGB(224, 240, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                DrawStr(m_dibDC, m_fontSmall, { rc.left + 8, rc.top + 34, rc.right - 8, rc.bottom - 8 },
                        ru ? kPresets[i].subRu : kPresets[i].subEn,
                        act ? RGB(165, 245, 218) : RGB(150, 186, 218), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            }
            y += 74;
        }

        addSection(y, L"ГРАФИКА И ОСВЕЩЕНИЕ (RTX / TMVS)", L"GRAPHICS & LIGHTING (RTX / TMVS)");
        {
            VRRtxStatus qRtx{};
            VRRtx::GetStatus(qRtx);
            const bool noRtQ = (qRtx.dxrProbed && !qRtx.dxrSupported);
            const wchar_t* engLbl[3] = {
                ru ? L"Стандарт (TMVS)" : L"Standard (TMVS)",
                ru ? L"3D Voxel GI" : L"3D Voxel GI",
                noRtQ ? (ru ? L"RTX (нет RT)" : L"RTX (No RT)") : L"Hardware RTX"
            };
            for (int i = 0; i < 3; ++i) {
                const int ex = 268 + i * 297;
                const bool act = (cfg.rtxMode == i);
                BtnStyle st = (i == 2 && noRtQ) ? BTN_AMBER : (act ? (i == 0 ? BTN_TOGGLE : BTN_ACCENT) : BTN_DEFAULT);
                addBtnStyled({ ex, y, ex + 290, y + 34 }, ACT_RTX_SET_MODE, i, engLbl[i], act, st);
            }
            y += 40;
            const wchar_t* styLbl[3] = {
                ru ? L"Классика" : L"Classic",
                ru ? L"Фотореализм (AgX)" : L"Photoreal (AgX)",
                ru ? L"Кино / Неон" : L"Cinematic / Neon"
            };
            for (int i = 0; i < 3; ++i) {
                const int sx = 268 + i * 297;
                const bool act = (cfg.rtxStylePreset == i);
                addBtnStyled({ sx, y, sx + 290, y + 32 }, ACT_RTX_SET_STYLE, i, styLbl[i], act,
                             act ? (i == 2 ? BTN_AMBER : BTN_ACCENT) : BTN_DEFAULT);
            }
            y += 38;
            {
                const int rowHQ = 36;
                RECT rL = addRowBox(y, rowHQ, ru ? L"Случайный свет/небо" : L"Random Look / Sky", 110, nullptr, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_RANDOM_LOOK, 0, cfg.randomLookMode);
                addBtnStyled({ 717, y, 1152, y + rowHQ }, ACT_SHUFFLE_LOOK_NOW, 0,
                             ru ? L"Перемешать свет и небо сейчас" : L"Shuffle Look & Sky Now", false, BTN_ACCENT);
                y += 42;
            }
        }

        if (inSm) {
            addSection(y, L"SHOOTMANIA STORM: ГЛАВНОЕ", L"SHOOTMANIA STORM: ESSENTIALS");
            const int rowH = 38, dy = 43;
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Прицеливание" : L"Aiming Mode", 232, &kTipSmAim, RGB(234, 242, 250), false, 0);
                addStepper(rL, 136, ACT_SM_AIM_MODE, GetSmAimModeLoc(cfg.smAimMode, ru), &kTipSmAim, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Поворот стиком" : L"Right-Stick Turn", 220, &kTipSmTurn, RGB(234, 242, 250), false, 1);
                addStepper(rR, 124, ACT_SM_TURN_MODE, GetSmTurnModeLoc(cfg.smTurnMode, ru), &kTipSmTurn, -1, 1, true, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Оригин. 3D тело и оружие" : L"Original 3D Body & Gun", 110, &kTipSmBody, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_SM_TOGGLE_ORIG_BODY, 0, cfg.smShowOriginalBody, &kTipSmBody);
                RECT rR = addRowBox(y, rowH, ru ? L"Скрыть торс от 1-го лица" : L"Hide Torso (1st Person)", 110, &kTipSmTorso, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_SM_TOGGLE_HIDE_TORSO, 0, cfg.smHideTorsoInFp, &kTipSmTorso);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Визуальная отдача оружия" : L"Visual Weapon Recoil", 110, &kTipSmRecoil, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_SM_TOGGLE_RECOIL, 0, cfg.smEnableWeaponRecoil, &kTipSmRecoil);
                RECT rR = addRowBox(y, rowH, ru ? L"Скрыть стандарт. 2D HUD" : L"Hide Standard 2D HUD", 110, &kTipSmHideHud, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_SM_TOGGLE_HIDE_STD_HUD, 0, cfg.smHideStandardHud, &kTipSmHideHud);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"3D VR-чат (в игре)" : L"3D VR Chat HUD", 110, nullptr, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_CHAT_HUD, 0, cfg.enableChatHud);
                RECT rR = addRowBox(y, rowH, ru ? L"3D-индикатор попаданий" : L"3D Hit Indicator", 110, nullptr, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_SM_TOGGLE_HIT_INDICATOR, 0, cfg.smEnableHitIndicator);
                y += dy;
            }
            {
                addBtnStyled({ 268, y, 703, y + 36 }, ACT_SET_PAGE, PAGE_SM_HUD,
                             ru ? L"Открыть 4 карточки HUD боя ->" : L"Configure 4 Combat HUD Cards ->",
                             false, BTN_ACCENT, &kTipSideSmHud);
                addBtnStyled({ 717, y, 1152, y + 36 }, ACT_SET_PAGE, PAGE_SM_BINDS,
                             ru ? L"Настроить боевые кнопки ->" : L"Configure Combat Binds ->",
                             false, BTN_DEFAULT, &kTipSideSmBnd);
                y += 44;
            }
        } else {
            addSection(y, L"TRACKMANIA: ГЛАВНОЕ", L"TRACKMANIA: ESSENTIALS");
            const int rowH = 38, dy = 43;
            {
                RECT r = addRowBox(y, rowH, ru ? L"Пресет камеры водителя" : L"Driver Camera Preset", 300, &kTipTmPreset, RGB(234, 242, 250), true);
                addStepper(r, 200, ACT_PRESET_STEP, GetPresetNameLoc(cfg.presetIndex, ru), &kTipTmPreset, -1, 1, true);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Способ руления (VR)" : L"VR Steering Mode", 204, &kTipTmSteer, RGB(234, 242, 250), false, 0);
                const bool isAir = (cfg.driveSteerMode == VR_STEER_AIR_WHEEL);
                addBtnStyled({ rL.right - 196, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_DRIVE_STEER_MODE, 0,
                             isAir ? (ru ? L"Возд. руль (3D)" : L"Air Wheel (3D)") : (ru ? L"Стик (Классика)" : L"Thumbstick"),
                             isAir, BTN_TOGGLE, &kTipTmSteer);

                RECT rR = addRowBox(y, rowH, ru ? L"Фиксация горизонта" : L"Horizon Lock", 184, &kTipTmHorizon, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.horizonLock * 100.0f)));
                addStepper(rR, 88, ACT_HORIZON_STEP, buf, &kTipTmHorizon, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Скрывать стекло в салоне" : L"Hide Cockpit Glass", 110, &kTipTmGlass, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_GLASS, 0, cfg.disableCarGlassReflections, &kTipTmGlass);
                RECT rR = addRowBox(y, rowH, ru ? L"Скрывать 2D HUD в гонке" : L"Hide 2D Game HUD", 110, &kTipTmHideHud, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_HIDE_RACE_HUD, 0, cfg.hideStandardRaceHud, &kTipTmHideHud);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Анти-пересвет салона" : L"Cockpit Auto-Exp Fix", 110, &kTipTmExpFix, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_COCKPIT_EXP_FIX, 0, cfg.fixCockpitAutoExposure, &kTipTmExpFix);
                RECT rR = addRowBox(y, rowH, ru ? L"Тени дальних машин" : L"Distant Car Shadows", 110, &kTipTmShadows, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_DISTANT_CAR_SHADOWS, 0, cfg.fixDistantCarShadows, &kTipTmShadows);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"3D VR-чат (в игре)" : L"3D VR Chat HUD", 110, nullptr, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_CHAT_HUD, 0, cfg.enableChatHud);
                if (GameHooks::IsInstalled() && GameHooks::IsSpectatorOrReplay()) {
                    addBtnStyled({ 717, y, 1152, y + rowH }, ACT_SET_PAGE, PAGE_TM_COMFORT,
                                 ru ? L"Открыть VR Фоторежим ->" : L"Open VR Photo Mode ->", false, BTN_ACCENT);
                } else {
                    RECT rR = addRowBox(y, rowH, ru ? L"RT-отражения воды (360°)" : L"360° RT Water Refl.", 110, nullptr, RGB(234, 242, 250), false, 1);
                    addToggleBtn(rR, ACT_RTX_WATER_REFL, 0, cfg.rtxWaterReflections);
                }
                y += dy;
            }
        }

        addSection(y, L"ОБЩИЕ: ЭКРАН И ПРОИЗВОДИТЕЛЬНОСТЬ", L"GENERAL: DISPLAY & PERFORMANCE");
        {
            const int rowH = 38, dy = 43;
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Метод стерео VR" : L"VR Stereo Method", 184, &kTipStereo, RGB(234, 242, 250), false, 0);
                const bool isDual = (cfg.stereoMethod == VR_STEREO_DUAL_EYE);
                const bool dualReady = GameHooks::IsDualEyeHookReady();
                const wchar_t* sLbl = isDual ? (dualReady ? (ru ? L"Оба глаза (Sync)" : L"Dual-Eye (Sync)")
                                                          : (ru ? L"Оба (AER откат)" : L"Dual (AER)"))
                                             : (ru ? L"По очереди (AER)" : L"Alternate (AER)");
                addBtnStyled({ rL.right - 176, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_STEREO_METHOD, 0,
                             sLbl, isDual, BTN_TOGGLE, &kTipStereo);

                RECT rR = addRowBox(y, rowH, ru ? L"Масштаб рендера VR" : L"VR Res Scale", 184, &kTipResScale, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2fx", cfg.vrResolutionScale);
                addStepper(rR, 88, ACT_RES_SCALE, buf, &kTipResScale, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Зеркало монитора" : L"Desktop Mirror", 220, &kTipMirrorMode, RGB(234, 242, 250), false, 0);
                addStepper(rL, 124, ACT_MIRROR_MODE, GetMirrorModeLoc(cfg.desktopMirrorMode, ru), &kTipMirrorMode, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Монитор FPS / CPU / GPU" : L"Perf Monitor (FPS/ms)", 110, &kTipPerfStats, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_PERF_STATS, 0, cfg.showPerfStats, &kTipPerfStats);
                y += dy;
            }
            {
                TMVSUiSnapshot tmSnap{};
                TMVSBridge::GetUiSnapshot(tmSnap);
                std::wstring pn(tmSnap.activePresetName, tmSnap.activePresetName + strlen(tmSnap.activePresetName));
                RECT rL = addRowBox(y, rowH, ru ? L"Шейдеры TMVS" : L"TMVS Shaders", 110, &kTipSideShaders, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TMVS_TOGGLE_ENABLED, 0, cfg.tmvsEnabled, &kTipSideShaders);
                RECT rR = addRowBox(y, rowH, ru ? L"Пресет TMVS" : L"TMVS Preset", 242, &kTipSideShaders, RGB(234, 242, 250), false, 1);
                addStepper(rR, 146, ACT_TMVS_PRESET_STEP, pn.c_str(), &kTipSideShaders, -1, 1, true, 34);
                y += dy;
                addBtnStyled({ 268, y, 1152, y + 34 }, ACT_SET_PAGE, PAGE_GEN_SHADERS,
                             ru ? L"Открыть все настройки шейдеров TM-Vibrant-Shaders (свет, небеса, погода, [EXP]) ->"
                                : L"Open Full TM-Vibrant-Shaders Controls (Lighting, Skies, Weather, [EXP]) ->",
                             false, BTN_ACCENT, &kTipSideShaders);
                y += 42;
            }
        }
        addUnlockAllBanner(y,
            simple ? L"Сейчас активен 'Базовый' режим. Переключите на 'Все опции' для тонкого тюнинга."
                   : L"Активен режим 'Все опции': видны абсолютно все настройки, 3D HUD и [EXP].",
            simple ? L"Simple mode is active. Switch to 'All Options' to unlock all advanced & [EXP] controls."
                   : L"'All Options' mode active: every advanced slider, HUD panel & [EXP] control is visible.",
            &kTipSimpleMode);
        trackBottom(y);
    } else if (curPage == PAGE_TM_CAMERA) {
        std::wstring profW(cfg.activeProfileKey.begin(), cfg.activeProfileKey.end());
        swprintf_s(buf, ru ? L"Профиль авто: %ls" : L"Active Car Profile: %ls", profW.c_str());
        DrawBox(m_dibDC, { 268, y, 916, y + 34 }, RGB(20, 42, 64), RGB(54, 130, 184), 7);
        DrawStr(m_dibDC, m_fontSmall, { 280, y, 908, y + 34 }, buf, RGB(155, 224, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        static const UiTip kTipResetCar{ L"Сбросить профиль текущей машины", L"Reset Current Car Profile",
            L"Возвращает посадку, руль, HUD и зеркало к настройкам по умолчанию только для этой модели авто.",
            L"Resets seat pose, wheel, HUD and mirror to defaults for the active car model only." };
        addBtnStyled({ 924, y, 1152, y + 34 }, ACT_RESET_CAR_PROFILE, 0,
                     ru ? L"Сбросить эту машину" : L"Reset This Car", false, BTN_DEFAULT, &kTipResetCar);
        y += 42;

        addSection(y, L"ПОСАДКА И ПРЕСЕТ КАМЕРЫ", L"SEAT POSITION & CAMERA PRESET");
        const int rowH = 38, dy = 43;
        {
            RECT r = addRowBox(y, rowH, ru ? L"Пресет камеры" : L"Camera Preset", 308, &kTipTmPreset, RGB(234, 242, 250), true);
            addStepper(r, 208, ACT_PRESET_STEP, GetPresetNameLoc(cfg.presetIndex, ru), &kTipTmPreset, -1, 1, true);
            y += dy;
        }
        static const UiTip kTipOffX{ L"Смещение сиденья X (влево / вправо)", L"Seat Offset X (Left / Right)",
            L"Двигает камеру по ширине салона под центр руля. Сохраняется отдельно для этой модели машины.",
            L"Moves cockpit view left/right to align with the steering wheel. Saved per car model." };
        static const UiTip kTipOffY{ L"Смещение сиденья Y (вверх / вниз)", L"Seat Offset Y (Up / Down)",
            L"Регулирует высоту глаз водителя над торпедо. Сохраняется отдельно для этой модели машины.",
            L"Adjusts driver eye height above dashboard. Saved per car model." };
        static const UiTip kTipOffZ{ L"Смещение сиденья Z (вперёд / назад)", L"Seat Offset Z (Fwd / Back)",
            L"Придвигает или отодвигает сиденье от руля. Сохраняется отдельно для этой модели машины.",
            L"Moves seat closer to or farther from the steering wheel. Saved per car model." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Смещение X (Л / П)" : L"Seat X (Left / Right)", 186, &kTipOffX, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%+.2f m", cfg.offsetX);
            addStepper(rL, 90, ACT_OFFSET_X, buf, &kTipOffX, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Смещение Y (В / Н)" : L"Seat Y (Up / Down)", 186, &kTipOffY, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%+.2f m", cfg.offsetY);
            addStepper(rR, 90, ACT_OFFSET_Y, buf, &kTipOffY, -1, 1, false, 34);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Смещение Z (Вп / Наз)" : L"Seat Z (Fwd / Back)", 186, &kTipOffZ, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%+.2f m", cfg.offsetZ);
            addStepper(rL, 90, ACT_OFFSET_Z, buf, &kTipOffZ, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Фиксация горизонта" : L"Horizon Lock", 186, &kTipTmHorizon, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.horizonLock * 100.0f)));
            addStepper(rR, 90, ACT_HORIZON_STEP, buf, &kTipTmHorizon, -1, 1, false, 34);
            y += dy;
        }
        {
            static const UiTip kTipAdaptiveH{ L"Адаптивный горизонт", L"Adaptive Horizon",
                L"Плавно (квадратично) отпускает фиксацию горизонта на крутых рампах, стенах и мёртвых петлях.",
                L"Smoothly (quadratically) releases Horizon Lock on steep ramps, walls, and loops." };
            RECT r = addRowBox(y, rowH, ru ? L"Адаптивный горизонт (отпуск на петлях и стенах)" : L"Adaptive Horizon (Release on Loops & Ramps)", 110, &kTipAdaptiveH, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_TOGGLE_ADAPTIVE_HORIZON, 0, cfg.adaptiveHorizon, &kTipAdaptiveH);
            y += dy;
        }
        {
            static const UiTip kTipResetOff{ L"Сбросить смещение X/Y/Z", L"Reset Seat Offset X/Y/Z",
                L"Обнуляет ручную подстройку X, Y, Z для текущего пресета камеры.",
                L"Zeroes out manual X, Y, Z offsets for the current camera preset." };
            static const UiTip kTipHanded{ L"Салон <-> Стандартная камера", L"Cockpit <-> Default Camera",
                L"Быстрое переключение между вашим пресетом салона и стандартным видом от 3-го лица.",
                L"Quickly toggles between your saved Cockpit preset and Game Cam Default." };
            addBtnStyled({ 268, y, 554, y + 38 }, ACT_RECENTER_VR, 0, ru ? L"Рецентрировать VR" : L"Recenter VR Pose", false, BTN_ACCENT, &kTipRecenterHdr);
            addBtnStyled({ 566, y, 852, y + 38 }, ACT_RESET_OFFSET, 0, ru ? L"Сбросить X/Y/Z" : L"Reset Seat X/Y/Z", false, BTN_DEFAULT, &kTipResetOff);
            addBtnStyled({ 864, y, 1152, y + 38 }, ACT_TOGGLE_HANDEDNESS, 0, ru ? L"Салон <-> Стандарт" : L"Cockpit <-> Default", false, BTN_DEFAULT, &kTipHanded);
            y += 46;
        }

        addSection(y, L"ОБЗОР, ЯРКОСТЬ И ТЕНИ", L"VISIBILITY, EXPOSURE & SHADOWS");
        {
            RECT r = addRowBox(y, rowH, ru ? L"Скрывать лобовое стекло в салоне и на капоте" : L"Hide Windshield Glass in Cockpit & Hood", 150, &kTipTmGlass, RGB(234, 242, 250), true);
            addBtnStyled({ r.right - 140, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_TOGGLE_GLASS, 0,
                         cfg.disableCarGlassReflections ? (ru ? L"ВКЛ (Скрыто)" : L"ON (Hidden)") : (ru ? L"ВЫКЛ (Видно)" : L"OFF (Visible)"),
                         cfg.disableCarGlassReflections, BTN_TOGGLE, &kTipTmGlass);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Анти-пересвет салона (автоэкспозиция)" : L"Cockpit Anti-Blowout Auto-Exposure Fix", 110, &kTipTmExpFix, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_TOGGLE_COCKPIT_EXP_FIX, 0, cfg.fixCockpitAutoExposure, &kTipTmExpFix);
            y += dy;
        }
        if (cfg.fixCockpitAutoExposure || !simple) {
            RECT r = addRowBox(y, rowH, ru ? L"Коррекция экспозиции салона (EV)" : L"Cockpit Exposure Bias (EV)", 210, &kTipTmExpBias, RGB(195, 224, 248), true);
            swprintf_s(buf, L"%+.1f EV", cfg.cockpitExposureBias);
            addStepper(r, 110, ACT_COCKPIT_EXP_BIAS, buf, &kTipTmExpBias);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Тени дальних машин на трассе" : L"Distant Opponent Car Shadows", 110, &kTipTmShadows, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_TOGGLE_DISTANT_CAR_SHADOWS, 0, cfg.fixDistantCarShadows, &kTipTmShadows);
            y += dy;
        }
        if (cfg.fixDistantCarShadows || !simple) {
            RECT r = addRowBox(y, rowH, ru ? L"Дальность теней (множитель)" : L"Shadow Distance Multiplier", 210, &kTipTmShadowDist, RGB(195, 224, 248), true);
            swprintf_s(buf, L"%.2fx", cfg.carShadowDistScale);
            addStepper(r, 110, ACT_CAR_SHADOW_DIST_SCALE, buf, &kTipTmShadowDist);
            y += dy;
        }

        if (!simple) {
            addSection(y, L"ОБМЕН ПРОФИЛЯМИ МАШИН", L"SHARE CAR PROFILES");
            static const UiTip kTipExport{ L"Экспорт всех профилей авто", L"Export Car Profiles",
                L"Сохраняет все настройки камер, рулей и HUD машин в Documents\\Maniaplanet\\cars_profiles.ini.",
                L"Saves all car seat/wheel/HUD profiles to Documents\\Maniaplanet\\cars_profiles.ini for sharing." };
            static const UiTip kTipImport{ L"Импорт профилей авто", L"Import Car Profiles",
                L"Загружает готовые профили машин из Documents\\Maniaplanet\\cars_profiles.ini.",
                L"Imports saved car profiles from Documents\\Maniaplanet\\cars_profiles.ini." };
            addBtnStyled({ 268, y, 703, y + 38 }, ACT_EXPORT_CAR_PROFILES, 0,
                         ru ? L"Экспорт в cars_profiles.ini" : L"Export to cars_profiles.ini", false, BTN_DEFAULT, &kTipExport);
            addBtnStyled({ 717, y, 1152, y + 38 }, ACT_IMPORT_CAR_PROFILES, 0,
                         ru ? L"Импорт из cars_profiles.ini" : L"Import from cars_profiles.ini", false, BTN_DEFAULT, &kTipImport);
            y += 46;
        } else {
            addUnlockAllBanner(y,
                L"Экспорт/импорт профилей (cars_profiles.ini) скрыт в базовом режиме.",
                L"Profile Export/Import (cars_profiles.ini) is hidden in Simple mode.",
                &kTipSimpleMode);
        }
        trackBottom(y);
    } else if (curPage == PAGE_TM_WHEEL) {
        addSection(y, L"СПОСОБ УПРАВЛЕНИЯ", L"STEERING INPUT MODE");
        const int rowH = 38, dy = 43;
        const bool isAir = (cfg.driveSteerMode == VR_STEER_AIR_WHEEL);
        {
            RECT r = addRowBox(y, rowH, ru ? L"Способ руления VR-контроллерами" : L"VR Controller Steering Mode", 280, &kTipTmSteer, RGB(234, 242, 250), true);
            addBtnStyled({ r.right - 268, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_DRIVE_STEER_MODE, 0,
                         isAir ? (ru ? L"Воздушный руль (3D)" : L"Air Steering Wheel (3D)")
                               : (ru ? L"Стик (Классика)" : L"Thumbstick (Classic)"),
                         isAir, BTN_TOGGLE, &kTipTmSteer);
            y += dy;
        }

        addSection(y, L"ВОЗДУШНЫЙ 3D-РУЛЬ", L"3D AIR STEERING WHEEL");
        if (!isAir) {
            addInfoBanner(y, 44, RGB(18, 30, 44), RGB(44, 72, 104),
                          ru ? L"Сейчас выбрано управление стиком. Переключите способ руления выше на 'Воздушный руль (3D)', чтобы открыть его настройки."
                             : L"Thumbstick steering is active. Switch mode above to 'Air Steering Wheel (3D)' to reveal wheel settings.",
                          RGB(165, 208, 242));
        } else {
            static const UiTip kTipPlaceWheel{ L"Двигать 3D-руль рукой в VR", L"Grab & Place Wheel in VR",
                L"Зажмите Grip чтобы перенести 3D-руль в кабину, правым стиком меняйте размер, X выровняет угол.",
                L"Hold Grip to place the 3D wheel, Right Stick to resize, X to level angle, Trigger/B when done." };
            static const UiTip kTipStickyGrip{ L"Прилипающий хват (Sticky Grip)", L"Sticky Wheel Grip",
                L"Если ВКЛ — короткий тап Grip захватывает/отпускает обод, без нужды постоянно держать курок Grip.",
                L"When ON, tap Grip once to latch/release the rim without holding Grip continuously." };
            static const UiTip kTipWheelLed{ L"LED-тахометр на ободе", L"LED RPM Strip on Wheel",
                L"Светодиодная полоса сверху 3D-руля показывает обороты двигателя и активацию Turbo.",
                L"Shows live engine RPM and Turbo boost LEDs along the top of the 3D steering wheel." };
            static const UiTip kTipWheelHands{ L"3D-руки на воздушном руле", L"VR 3D Hands on Wheel",
                L"Показывает 3D-ладони на ободе при рулении и позволяет настроить углы кистей под ваш шлем.",
                L"Renders 3D hands gripping the wheel rim; lets you adjust wrist angles to match your controllers." };
            static const UiTip kTipWheelRadius{ L"Радиус виртуального 3D-руля", L"Air Wheel Radius",
                L"Размер 3D-руля в метрах (сохраняется отдельно для каждой модели машины).",
                L"Size of the virtual 3D steering wheel in meters (saved per car model)." };

            {
                RECT rL = addRowBox(y, rowH, ru ? L"Радиус 3D-руля" : L"Air Wheel Radius", 186, &kTipWheelRadius, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f m", cfg.wheelRadius);
                addStepper(rL, 90, ACT_WHEEL_RADIUS, buf, &kTipWheelRadius, -1, 1, false, 34);

                addBtnStyled({ 717, y, 1020, y + rowH }, ACT_PLACE_WHEEL, 0,
                             ru ? L"Двигать руль рукой" : L"Place Wheel by Hand", false, BTN_ACCENT, &kTipPlaceWheel);
                addBtnStyled({ 1028, y, 1152, y + rowH }, ACT_RESET_WHEEL, 0,
                             ru ? L"Сбросить" : L"Reset", false, BTN_DEFAULT);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Прилипающий хват (тап Grip)" : L"Sticky Grip (Tap Grip)", 110, &kTipStickyGrip, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_STICKY_GRIP, 0, cfg.airWheelStickyGrip, &kTipStickyGrip);
                RECT rR = addRowBox(y, rowH, ru ? L"LED-тахометр на ободе" : L"LED RPM Strip on Rim", 110, &kTipWheelLed, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_WHEEL_LED, 0, cfg.airWheelLedStrip, &kTipWheelLed);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"3D-руки на руле" : L"VR 3D Hands on Wheel", 110, &kTipWheelHands, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_WHEEL_HANDS, 0, cfg.airWheelShowHands, &kTipWheelHands);
                static const UiTip kTipCockpitOnly{ L"Руль и HUD только в салоне", L"Cockpit-Only Wheel & HUD",
                    L"Автоматически прячет воздушный руль и 3D-панели HUD при переключении на капот или 3-е лицо.",
                    L"Auto-hides Air Wheel & 3D HUD panels when outside Cockpit views." };
                RECT rR = addRowBox(y, rowH, ru ? L"Только в салоне" : L"Cockpit-Only", 110, &kTipCockpitOnly, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_COCKPIT_ONLY_HUD, 0, cfg.cockpitOnlyWheelAndHud, &kTipCockpitOnly);
                y += dy;
            }
            if (!simple) {
                static const UiTip kTipWheelRange{ L"Угол поворота возд. руля", L"Wheel Lock-to-Lock Angle",
                    L"Полный ход от упора до упора (90°..270°). Меньше угол — резче руление.",
                    L"Total lock-to-lock wheel rotation angle (90°..270°)." };
                static const UiTip kTipWheelLin{ L"Нелинейность руления", L"Steering Linearity Curve",
                    L">1.0 делает центр мягче и точнее на высокой скорости; 1.0 — линейно.",
                    L"Above 1.0 softens center response at high speed; 1.0 is linear." };
                RECT rL = addRowBox(y, rowH, ru ? L"Угол возд. руля" : L"Wheel Lock Angle", 186, &kTipWheelRange, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d°", static_cast<int>(std::lround(cfg.airWheelRangeDeg)));
                addStepper(rL, 90, ACT_AIR_WHEEL_RANGE, buf, &kTipWheelRange, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Нелинейность" : L"Steer Linearity", 186, &kTipWheelLin, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2f", cfg.airWheelLinearity);
                addStepper(rR, 90, ACT_AIR_WHEEL_LIN, buf, &kTipWheelLin, -1, 1, false, 34);
                y += dy;

                if (cfg.airWheelShowHands) {
                    auto fmtDeg = [&](int deg) {
                        if (deg == 0) swprintf_s(buf, L"0°");
                        else swprintf_s(buf, L"%+d°", deg);
                    };
                    static const UiTip kTipHandRot{ L"Углы поворота 3D-рук", L"3D Hand Rotation Angles",
                        L"Поворот открытых 3D-ладоней (Накл/Пов/Крен), чтобы кисти идеально сидели на вашем шлеме.",
                        L"Adjusts Pitch/Yaw/Roll of the 3D hand meshes to match your VR controller ergonomics." };
                    RECT r = addRowBox(y, rowH, ru ? L"Углы рук:" : L"Hand Angles:", 770, &kTipHandRot, RGB(195, 224, 248), true);
                    DrawStr(m_dibDC, m_fontSmall, { 366, r.top, 412, r.bottom }, ru ? L"Накл:" : L"Pitch:", RGB(180, 214, 240), DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
                    fmtDeg(static_cast<int>(std::lround(cfg.airWheelHandPitchDeg)));
                    addStepper({ 414, r.top, 558, r.bottom }, 56, ACT_WHEEL_HAND_PITCH, buf, &kTipHandRot, -1, 1, false, 30);

                    DrawStr(m_dibDC, m_fontSmall, { 556, r.top, 598, r.bottom }, ru ? L"Пов:" : L"Yaw:", RGB(180, 214, 240), DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
                    fmtDeg(static_cast<int>(std::lround(cfg.airWheelHandYawDeg)));
                    addStepper({ 600, r.top, 744, r.bottom }, 56, ACT_WHEEL_HAND_YAW, buf, &kTipHandRot, -1, 1, false, 30);

                    DrawStr(m_dibDC, m_fontSmall, { 742, r.top, 790, r.bottom }, ru ? L"Крен:" : L"Roll:", RGB(180, 214, 240), DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
                    fmtDeg(static_cast<int>(std::lround(cfg.airWheelHandRollDeg)));
                    addStepper({ 792, r.top, 944, r.bottom }, 64, ACT_WHEEL_HAND_ROLL, buf, &kTipHandRot, -1, 1, false, 30);

                    addBtnStyled({ 952, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_RESET_WHEEL_HAND_ANGLES, 0,
                                 ru ? L"Сброс углов" : L"Reset Angles", false, BTN_DEFAULT, &kTipHandRot);
                    y += dy;
                }
            } else {
                addUnlockAllBanner(y,
                    L"Угол руля (90-270°), нелинейность и углы 3D-рук скрыты в базовом режиме.",
                    L"Lock angle, linearity and 3D hand Euler angles are hidden in Simple mode.",
                    &kTipSimpleMode);
            }
        }

        addSection(y, L"ВИБРООТДАЧА И FFB", L"DRIVING HAPTICS & FFB");
        static const UiTip kTipWheelFfb{ L"Псевдо-FFB возд. руля", L"Air Wheel Pseudo-FFB",
            L"Добавляет нагрузку поворота, трение заноса и тряску дороги в руки при удержании 3D-руля.",
            L"Delivers cornering load, slip scrub and road chatter while holding the 3D Air Wheel." };
        static const UiTip kTipDrvHaptics{ L"Виброотдача вождения (VR-руки)", L"Driving Haptics (VR Only)",
            L"Телеметрическая вибрация для VR-контроллеров при грунте, заносах, прыжках и передачах.",
            L"Telemetry-driven VR controller vibration on offroad surfaces, drifts, landings & gear shifts." };
        static const UiTip kTipHapticStr{ L"Общая сила вибрации / FFB", L"Master Haptics / FFB Gain",
            L"Главный усилитель всех каналов тактильной отдачи во время гонки (0%..150%).",
            L"Master gain scaling all driving haptics and FFB channels (0%..150%)." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Псевдо-FFB возд. руля" : L"Air Wheel Pseudo-FFB", 110, &kTipWheelFfb, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_WHEEL_FFB, 0, cfg.airWheelFfb, &kTipWheelFfb);
            RECT rR = addRowBox(y, rowH, ru ? L"Виброотдача вождения" : L"Driving Haptics (VR)", 110, &kTipDrvHaptics, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_DRIVING_HAPTICS, 0, cfg.enableDrivingHaptics, &kTipDrvHaptics);
            y += dy;
        }
        if (cfg.enableDrivingHaptics || (isAir && cfg.airWheelFfb)) {
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Общая сила вибрации" : L"Master Haptics Gain", 186, &kTipHapticStr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.drivingHapticsStrength * 100.0f)));
                addStepper(rL, 90, ACT_HAPTICS_STRENGTH, buf, &kTipHapticStr, -1, 1, false, 34);
                addBtnStyled({ 717, y, 1152, y + rowH }, ACT_RESET_FFB_GAINS, 0,
                             ru ? L"Сбросить все каналы FFB (100%)" : L"Reset All FFB Channels (100%)",
                             false, BTN_DEFAULT);
                y += dy;
            }
            if (!simple) {
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"FFB: Грунт и кочки" : L"FFB: Surface / Offroad", 186, nullptr, RGB(195, 224, 248), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.ffbSurfaceGain * 100.0f)));
                    addStepper(rL, 90, ACT_FFB_SURFACE_GAIN, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"FFB: Занос / Снос" : L"FFB: Drift / Slip", 186, nullptr, RGB(195, 224, 248), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.ffbDriftGain * 100.0f)));
                    addStepper(rR, 90, ACT_FFB_DRIFT_GAIN, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"FFB: Удары / Приземл." : L"FFB: Impacts / Land", 186, nullptr, RGB(195, 224, 248), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.ffbImpactGain * 100.0f)));
                    addStepper(rL, 90, ACT_FFB_IMPACT_GAIN, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"FFB: Передачи / Turbo" : L"FFB: Shifts / Turbo", 186, nullptr, RGB(195, 224, 248), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.ffbShiftTurboGain * 100.0f)));
                    addStepper(rR, 90, ACT_FFB_SHIFT_TURBO_GAIN, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
            } else {
                addUnlockAllBanner(y,
                    L"4 отдельных канала FFB (Грунт, Занос, Удары, Turbo) скрыты в базовом режиме.",
                    L"Individual 4 FFB channel gains (Surface, Drift, Impact, Turbo) are hidden in Simple mode.",
                    &kTipSimpleMode);
            }
        } else {
            addInfoBanner(y, 38, RGB(18, 28, 42), RGB(40, 62, 92),
                          ru ? L"Включите Псевдо-FFB или Виброотдачу вождения, чтобы настроить силу отдачи."
                             : L"Enable Pseudo-FFB or Driving Haptics above to adjust force and channel gains.",
                          RGB(152, 188, 220));
        }
        trackBottom(y);
    } else if (curPage == PAGE_TM_HUD) {
        addSection(y, L"ОБЩИЕ НАСТРОЙКИ HUD ГОНКИ", L"GLOBAL RACE HUD BEHAVIOR");
        const int rowH = 38, dy = 43;
        static const UiTip kTipAutoRestore{ L"Авто-возврат 2D HUD вне салона", L"Auto-Restore 2D HUD Outside",
            L"При виде от 3-го лица или с капота временно возвращает стандартный 2D HUD игры.",
            L"Automatically restores ManiaPlanet's flat 2D HUD when switching to Hood or 3rd-person view." };
        static const UiTip kTipMinimal{ L"Минималистичный стиль (без рамки)", L"Minimal Frameless HUD Style",
            L"Убирает тёмные карточки под текстом, оставляя только чёткие цифры с тенью прямо в воздухе.",
            L"Strips solid card frames, floating clean shadowed telemetry numbers directly in cockpit space." };
        static const UiTip kTipOpacity{ L"Прозрачность фона карточек", L"Card Background Opacity",
            L"Регулирует непрозрачность тёмной подложки всех 7 карточек HUD.",
            L"Adjusts background opacity of all 7 Race HUD cards." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Скрывать 2D HUD в гонке" : L"Hide Standard 2D HUD", 110, &kTipTmHideHud, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_HIDE_RACE_HUD, 0, cfg.hideStandardRaceHud, &kTipTmHideHud);
            RECT rR = addRowBox(y, rowH, ru ? L"HUD и руль только в салоне" : L"Cockpit-Only Wheel & HUD", 110, nullptr, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_COCKPIT_ONLY_HUD, 0, cfg.cockpitOnlyWheelAndHud);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Возврат 2D HUD вне салона" : L"Auto-Restore 2D Outside", 110, &kTipAutoRestore, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_AUTO_RESTORE_HUD, 0, cfg.autoRestoreHudOutsideCockpit, &kTipAutoRestore);
            RECT rR = addRowBox(y, rowH, ru ? L"Минимализм (без рамок)" : L"Minimal Frameless Style", 110, &kTipMinimal, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_HUD_MINIMAL, 0, cfg.hudMinimalStyle, &kTipMinimal);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Прозрачность карточек" : L"Card Bg Opacity", 186, &kTipOpacity, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.hudPanelOpacity * 100.0f)));
            addStepper(rL, 90, ACT_HUD_OPACITY, buf, &kTipOpacity, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Монитор FPS / CPU / GPU" : L"Perf Monitor (FPS/ms)", 110, &kTipPerfStats, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_PERF_STATS, 0, cfg.showPerfStats, &kTipPerfStats);
            y += dy + 4;
        }

        addSection(y, L"7 НЕЗАВИСИМЫХ ПАНЕЛЕЙ ТЕЛЕМЕТРИИ", L"7 MODULAR TELEMETRY CARDS");
        static const UiTip kTipPlacePanel{ L"Перенести панель рукой в VR", L"Grab & Place Panel in VR",
            L"Закрывает меню в гонке: зажмите Grip и поставьте карточку куда угодно, правый стик меняет размер.",
            L"Exits menu in a race: hold Grip to place this card anywhere in 3D, Right Stick to resize, Trigger/B when done." };
        const wchar_t* panelTitles[HUD_PANEL_COUNT] = {
            ru ? L"1. Спидометр, обороты и газы"  : L"1. Speed, RPM & Inputs",
            ru ? L"2. Таймер и обратный отсчёт"  : L"2. Race Timer & Countdown",
            ru ? L"3. Чекпоинты и сплит"        : L"3. Checkpoints & Split",
            ru ? L"4. Место, рекорд и медали"     : L"4. Rank, PB & Medals",
            ru ? L"5. Колёса, пробуксовка, грунт" : L"5. 4-Wheel Grip & Surface",
            ru ? L"6. Компас след. чекпоинта"     : L"6. Next-CP 3D Compass",
            ru ? L"7. Всплывающий сплит (3.2с)"   : L"7. Pop-up Split Delta (3.2s)"
        };
        for (int p = 0; p < HUD_PANEL_COUNT; ++p) {
            RECT r = addRowBox(y, rowH, panelTitles[p], 560, &kTipPlacePanel, RGB(234, 242, 250), true);
            const bool on = cfg.hudPanelEnabled[p];
            addBtnStyled({ 602, r.top + 4, 686, r.bottom - 4 }, ACT_TOGGLE_HUD_PANEL, p,
                         on ? (ru ? L"ВКЛ" : L"ON") : (ru ? L"ВЫКЛ" : L"OFF"), on, BTN_TOGGLE);

            addBtnStyled({ 698, r.top + 4, 734, r.bottom - 4 }, ACT_HUD_PANEL_WIDTH_DEC, p, L"-", false, BTN_DEFAULT);
            RECT rVal{ 739, r.top + 4, 845, r.bottom - 4 };
            DrawBox(m_dibDC, rVal, RGB(14, 20, 30), RGB(44, 62, 88), 6);
            swprintf_s(buf, L"%.2f m", cfg.hudPanels[p].width);
            DrawStr(m_dibDC, m_fontRow, rVal, buf, RGB(230, 244, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            addBtnStyled({ 850, r.top + 4, 886, r.bottom - 4 }, ACT_HUD_PANEL_WIDTH_INC, p, L"+", false, BTN_DEFAULT);

            addBtnStyled({ 898, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_PLACE_HUD_PANEL, p,
                         ru ? L"Двигать рукой (в гонке)" : L"Move by Hand (In Race)",
                         false, BTN_ACCENT, &kTipPlacePanel);
            y += dy;
        }
        {
            addBtnStyled({ 268, y + 2, 703, y + 40 }, ACT_ENABLE_ALL_HUD_PANELS, 0,
                         ru ? L"Включить все 7 панелей" : L"Enable All 7 Panels", false, BTN_DEFAULT);
            addBtnStyled({ 717, y + 2, 1152, y + 40 }, ACT_RESET_ALL_HUD_PANELS, 0,
                         ru ? L"Сбросить позиции всех 7 панелей" : L"Reset All 7 Panel Poses", false, BTN_DEFAULT);
            y += 48;
        }
        addSection(y, L"3D VR-ЧАТ И БЫСТРЫЙ ПРОСМОТР (PEEK HUD)", L"3D VR CHAT HUD & PEEK HUD");
        {
            RECT rL = addRowBox(y, rowH, ru ? L"3D VR-чат в гонке" : L"Enable 3D VR Chat", 110, nullptr, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_CHAT_HUD, 0, cfg.enableChatHud);
            RECT rR = addRowBox(y, rowH, ru ? L"Авто-скрытие чата" : L"Auto-Fade Inactive Chat", 110, nullptr, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_CHAT_AUTOFADE, 0, cfg.chatAutoFade);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Время до затухания" : L"Fade After (sec)", 186, nullptr, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%.0f s", cfg.chatFadeSec);
            addStepper(rL, 90, ACT_CHAT_FADE_SEC, buf, nullptr, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Прозрачность чата" : L"Chat Opacity", 186, nullptr, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.chatOpacity * 100.0f)));
            addStepper(rR, 90, ACT_CHAT_OPACITY, buf, nullptr, -1, 1, false, 34);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Ширина окна чата" : L"Chat Width", 186, nullptr, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%.2f m", cfg.chatPose.width);
            addStepper(rL, 90, ACT_CHAT_WIDTH, buf, nullptr, -1, 1, false, 34);
            addBtnStyled({ 717, y, 956, y + rowH }, ACT_PLACE_CHAT_HUD, 0,
                         ru ? L"Двигать чат рукой" : L"Grab & Place Chat", false, BTN_ACCENT);
            addBtnStyled({ 964, y, 1152, y + rowH }, ACT_RESET_CHAT_POSE, 0,
                         ru ? L"Сброс позы" : L"Reset Pose", false, BTN_DEFAULT);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Кнопка Peek HUD (показать HUD и чат удержанием)" : L"Peek HUD Hold Button (show HUD & chat)", 280, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 180, ACT_CTRL_PEEK_HUD_STEP, GetCtrlBtnLoc(cfg.ctrlBindPeekHud, ru), nullptr, -1, 1, true);
            y += dy;
        }
        addInfoBanner(y, 48, RGB(18, 34, 52), RGB(48, 108, 156),
                      ru ? L"2D HUD игры скрывается в гонке и сам включается на финише, паузе, Tab и подиуме. Раскладка сохраняется для модели авто."
                         : L"Game 2D HUD hides while racing and auto-shows on Finish, Pause, Tab & Podium. Layout saves per 3D car model.",
                      RGB(160, 222, 255),
                      ru ? L"В режиме перемещения: Grip — перенести, правый стик — размер, X — выровнять, Курок / B — готово."
                         : L"Grab-to-Place: hold Grip to drag/tilt, Right Stick to resize, X to level, Trigger or B when done.",
                      RGB(140, 210, 185));
        trackBottom(y);
    } else if (curPage == PAGE_TM_COMFORT) {
        addSection(y, L"БАЗОВЫЙ КОМФОРТ В VR", L"VR COMFORT ESSENTIALS");
        const int rowH = 38, dy = 43;
        static const UiTip kTipVignette{ L"Виньетка комфорта", L"Dynamic Comfort Vignette",
            L"Мягко сужает периферическое зрение при резком заносе, вращении или высоком прыжке.",
            L"Smoothly narrows peripheral FOV during fast spins and high jumps to reduce motion sickness." };
        static const UiTip kTipFade{ L"Плавное затемнение при переходах", L"Smooth Transition Fade",
            L"Затемняет экран при загрузках, фризах, смене режимов и респавнах (Trackmania и ShootMania).",
            L"Softens load freezes, camera cuts and respawns across Trackmania and ShootMania." };
        static const UiTip kTipRaceCues{ L"[EXP] Вибросигналы старта и чекпоинтов", L"[EXP] Haptic Race Cues",
            L"Тактильный отсчёт 3-2-1-GO и быстрая двойная/одиночная вибрация при проезде чекпоинта (+ или - время).",
            L"Countdown 3-2-1-GO pulses and ahead/behind checkpoint split confirmation taps." };
        {
            RECT r = addRowBox(y, rowH, ru ? L"Виньетка комфорта (при заносах/прыжках)" : L"Comfort Vignette (Spin / Air)", 280, &kTipVignette, RGB(234, 242, 250), true);
            addStepper(r, 170, ACT_VIGNETTE_STEP, GetVignetteLoc(cfg.comfortVignette, ru), &kTipVignette, -1, 1, true);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Затемнение при загрузках" : L"Smooth Load / Respawn Fade", 110, &kTipFade, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_COMFORT_FADE, 0, cfg.comfortFadeTransitions, &kTipFade);
            RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Вибросигналы 3-2-1 / CP" : L"[EXP] Haptic Race Cues", 110, &kTipRaceCues, RGB(255, 224, 152), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_HAPTIC_CUES, 0, cfg.enableHapticRaceCues, &kTipRaceCues);
            y += dy + 2;
        }

        addSection(y, L"[EXP] ОЩУЩЕНИЕ ДВИЖЕНИЯ", L"[EXP] MOTION & GAZE IMMERSION", true);
        static const UiTip kTipGforce{ L"[EXP] Инерция головы (G-Force)", L"[EXP] Dynamic G-Force Head Inertia",
            L"Лёгкий сдвиг камеры от боковых и продольных перегрузок при торможении и прыжках.",
            L"Subtle stereo-safe camera shift responding to braking, cornering & landing G-forces." };
        static const UiTip kTipApex{ L"[EXP] Поворот взгляда в апекс", L"[EXP] Look-to-Apex Anticipation",
            L"Слегка доворачивает камеру в сторону поворота и дрифта (рекомендуется 15%..40%).",
            L"Subtly turns the view toward the upcoming corner apex based on steer & velocity (15%..40% suggested)." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Инерция G-Force" : L"[EXP] G-Force Head Inertia", 186, &kTipGforce, RGB(255, 224, 152), false, 0);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.gForceHeadStrength * 100.0f)));
            addStepper(rL, 90, ACT_GFORCE_HEAD, buf, &kTipGforce, -1, 1, false, 34);

            RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Взгляд в апекс" : L"[EXP] Look-to-Apex Gaze", 186, &kTipApex, RGB(255, 224, 152), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.lookToApexStrength * 100.0f)));
            addStepper(rR, 90, ACT_LOOK_TO_APEX, buf, &kTipApex, -1, 1, false, 34);
            y += dy + 2;
        }

        addSection(y, L"[EXP] 3D-ЗЕРКАЛО ЗАДНЕГО ВИДА", L"[EXP] VIRTUAL 3D REARVIEW MIRROR", true);
        static const UiTip kTipMirrorOn{ L"[EXP] Виртуальное 3D-зеркало заднего вида", L"[EXP] Virtual 3D Rearview Mirror",
            L"Отдельный рендер задней камеры внутри салона; точка съёмки и рамка настраиваются под каждую машину.",
            L"Renders an independent rear camera onto a movable 3D mirror quad saved per car model." };
        {
            RECT r = addRowBox(y, rowH, ru ? L"[EXP] Включить 3D-зеркало заднего вида" : L"[EXP] Enable Virtual 3D Rearview Mirror", 110, &kTipMirrorOn, RGB(255, 224, 152), true);
            addToggleBtn(r, ACT_TOGGLE_REAR_MIRROR, 0, cfg.enableRearviewMirror, &kTipMirrorOn);
            y += dy;
        }
        if (cfg.enableRearviewMirror) {
            {
                RECT r = addRowBox(y, rowH, ru ? L"Частота обновления и позиция:" : L"Refresh Rate & Placement:", 590, &kTipMirrorOn, RGB(230, 215, 175), true);
                swprintf_s(buf, ru ? L"1/%d кадр" : L"1/%d fr", std::clamp(cfg.rearMirrorRefreshDiv, 1, 3));
                addStepper({ 550, r.top, 738, r.bottom }, 84, ACT_REAR_MIRROR_REFRESH, buf, &kTipMirrorOn);
                addBtnStyled({ 746, r.top + 4, 982, r.bottom - 4 }, ACT_PLACE_REAR_MIRROR, 0,
                             ru ? L"Двигать зеркало рукой" : L"Place Mirror by Hand", false, BTN_ACCENT, &kTipMirrorOn);
                addBtnStyled({ 990, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_RESET_REAR_MIRROR, 0,
                             ru ? L"Сбросить" : L"Reset", false, BTN_DEFAULT);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Камера зеркала X (Л/П)" : L"Mirror Cam X (L/R)", 186, nullptr, RGB(255, 224, 152), false, 0);
                swprintf_s(buf, L"%+.2f m", cfg.mirrorCamOffX);
                addStepper(rL, 90, ACT_MIRROR_CAM_X, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Камера зеркала Y (Выс.)" : L"Mirror Cam Y (Height)", 186, nullptr, RGB(255, 224, 152), false, 1);
                swprintf_s(buf, L"%+.2f m", cfg.mirrorCamOffY);
                addStepper(rR, 90, ACT_MIRROR_CAM_Y, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Камера зеркала Z (Наз.)" : L"Mirror Cam Z (Back)", 186, nullptr, RGB(255, 224, 152), false, 0);
                swprintf_s(buf, L"%+.2f m", cfg.mirrorCamOffZ);
                addStepper(rL, 90, ACT_MIRROR_CAM_Z, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Камера зеркала Наклон" : L"Mirror Cam Pitch", 186, nullptr, RGB(255, 224, 152), false, 1);
                const int pDeg = static_cast<int>(std::lround(cfg.mirrorCamPitchDeg));
                if (pDeg == 0) swprintf_s(buf, L"0°"); else swprintf_s(buf, L"%+d°", pDeg);
                addStepper(rR, 90, ACT_MIRROR_CAM_PITCH, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
        }

        addSection(y, L"[EXP] СТОЛ-ДИОРАМА В ПОВТОРАХ", L"[EXP] REPLAY TABLETOP DIORAMA", true);
        static const UiTip kTipTabletop{ L"[EXP] Миниатюрная диорама в повторах", L"[EXP] Replay Tabletop Diorama",
            L"Превращает повторы и режим наблюдателя в миниатюрный стол перед вами (Grip переносит, 2 Grip масштабируют).",
            L"Turns replays & spectator cam into a miniature tabletop diorama (Grip moves, 2-Grip scales/rotates, B = cockpit)." };
        {
            RECT r = addRowBox(y, rowH, ru ? L"[EXP] Включить стол-диораму в повторах" : L"[EXP] Enable Tabletop Diorama in Replays", 110, &kTipTabletop, RGB(255, 224, 152), true);
            addToggleBtn(r, ACT_TOGGLE_TABLETOP_REPLAY, 0, cfg.enableTabletopReplay, &kTipTabletop);
            y += dy;
        }
        if (cfg.enableTabletopReplay) {
            RECT r = addRowBox(y, rowH, ru ? L"Масштаб миниатюры и сброс:" : L"Miniature Scale & Reset:", 520, &kTipTabletop, RGB(230, 215, 175), true);
            swprintf_s(buf, L"%dx", static_cast<int>(std::lround(cfg.tabletopReplayScale)));
            addStepper({ 620, r.top, 820, r.bottom }, 84, ACT_TABLETOP_SCALE_STEP, buf, &kTipTabletop);
            addBtnStyled({ 832, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_RESET_TABLETOP_POSE, 0,
                         ru ? L"Сбросить камеру диорамы" : L"Reset Diorama Pose", false, BTN_DEFAULT);
            y += dy;
        }

        addSection(y, L"[EXP] VR ФОТОРЕЖИМ В ПОВТОРАХ", L"[EXP] REPLAY VR PHOTO MODE", true);
        {
            const bool photoOn = GameHooks::IsInstalled() && GameHooks::IsPhotoModeActive();
            addBtnStyled({ 268, y, 608, y + rowH }, ACT_PHOTO_TOGGLE_FREE_CAM, 0,
                         photoOn ? (ru ? L"Свободная 6DoF камера: ВКЛ" : L"Free 6DoF Camera: ON")
                                 : (ru ? L"Свободная 6DoF камера: ВЫКЛ" : L"Free 6DoF Camera: OFF"),
                         photoOn, BTN_TOGGLE);
            addBtnStyled({ 616, y, 876, y + rowH }, ACT_PHOTO_RESET_CAM, 0,
                         ru ? L"Сброс к машине" : L"Reset to Car", false, BTN_DEFAULT);
            addBtnStyled({ 884, y, 1152, y + rowH }, ACT_PHOTO_PAUSE_TOGGLE, 0,
                         ru ? L"Пауза / Плей (Space)" : L"Pause / Play (Space)", false, BTN_DEFAULT);
            y += dy;
        }
        {
            const wchar_t* skyLbl[7] = {
                ru ? L"День" : L"Day", ru ? L"Закат" : L"Sunset", ru ? L"Ночь" : L"Night",
                ru ? L"Ч. дыра" : L"BlackHole", ru ? L"Аврора" : L"Aurora", ru ? L"Кольцо" : L"Ring",
                ru ? L"Рандом" : L"Random"
            };
            const int bw = 121, gap = 6;
            for (int i = 0; i < 7; ++i) {
                const int bx = 268 + i * (bw + gap);
                addBtnStyled({ bx, y, bx + bw, y + 34 }, ACT_PHOTO_QUICK_SKY, i, skyLbl[i], false, i == 6 ? BTN_AMBER : BTN_DEFAULT);
            }
            y += 40;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Поворот неба (азимут)" : L"Sky Rotation", 186, nullptr, RGB(234, 242, 250), false, 0);
            TMVSUiSnapshot tmPh{};
            TMVSBridge::GetUiSnapshot(tmPh);
            swprintf_s(buf, L"%.0f°", tmPh.skyRotation);
            addStepper(rL, 90, ACT_TMVS_SKY_ROT, buf, nullptr, -1, 1, false, 34);
            addBtnStyled({ 717, y, 1152, y + rowH }, ACT_PHOTO_CAPTURE_PNG, 0,
                         ru ? L"Сделать чистое фото (PNG)" : L"Take Clean Photo (PNG)", true, BTN_ACCENT);
            y += dy;
        }
        {
            wchar_t toast[128] = {};
            if (OpenXRManager::Get().GetLastPhotoToast(toast, 128)) {
                wchar_t msg[192] = {};
                swprintf_s(msg, ru ? L"Сохранено: Изображения\\Trackmania2_VR_Photos\\%ls"
                                   : L"Saved: Pictures\\Trackmania2_VR_Photos\\%ls", toast);
                DrawBox(m_dibDC, { 268, y, 1152, y + 28 }, RGB(17, 50, 44), RGB(54, 198, 152), 6);
                DrawStr(m_dibDC, m_fontSmall, { 278, y, 1142, y + 28 }, msg, RGB(150, 252, 210), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += 34;
            }
        }

        addBtnStyled({ 268, y + 4, 1152, y + 42 }, ACT_RESET_TM_EXP_DEFAULTS, 0,
                     ru ? L"Сбросить все [EXP] настройки Trackmania к безопасным (ВЫКЛ)"
                        : L"Reset All Trackmania [EXP] Settings (OFF)",
                     false, BTN_AMBER);
        y += 50;
        trackBottom(y);
    } else if (curPage == PAGE_SM_COMBAT) {
        addSection(y, L"ПРИЦЕЛИВАНИЕ И ПЕРЕМЕЩЕНИЕ", L"AIMING & LOCOMOTION");
        const int rowH = 38, dy = 43;
        static const UiTip kTipSmMove{ L"Базис направления ходьбы", L"Walk Movement Basis",
            L"От чего считается движение 'вперёд' на левом стике: взгляд шлема, левая рука или вектор прицела.",
            L"Reference frame for Left Stick walking: HMD gaze, Left Hand or Weapon Aim direction." };
        static const UiTip kTipSmTurnSpd{ L"Скорость плавного поворота", L"Smooth Turn Speed",
            L"Скорость вращения правым стиком в градусах в секунду (автоматически включает плавный поворот).",
            L"Right-stick continuous turning speed in deg/s (auto-switches turn mode to Smooth)." };
        static const UiTip kTipSmLaser{ L"Лазерный целеуказатель", L"Tactical Aim Laser",
            L"Тонкий прицельный луч из правой руки для точной наводки в пространстве без 2D-перекрестия.",
            L"Projects a tactical laser beam from your right hand in VR space for precise aiming." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Прицеливание" : L"Aiming Mode", 232, &kTipSmAim, RGB(234, 242, 250), false, 0);
            addStepper(rL, 136, ACT_SM_AIM_MODE, GetSmAimModeLoc(cfg.smAimMode, ru), &kTipSmAim, -1, 1, true, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Базис ходьбы" : L"Walk Basis", 232, &kTipSmMove, RGB(234, 242, 250), false, 1);
            addStepper(rR, 136, ACT_SM_MOVE_BASIS, GetSmMoveBasisLoc(cfg.smMoveBasis, ru), &kTipSmMove, -1, 1, true, 34);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Поворот стиком" : L"Turn Mode", 220, &kTipSmTurn, RGB(234, 242, 250), false, 0);
            addStepper(rL, 124, ACT_SM_TURN_MODE, GetSmTurnModeLoc(cfg.smTurnMode, ru), &kTipSmTurn, -1, 1, true, 34);
            if (cfg.smTurnMode == SM_TURN_SMOOTH || !simple) {
                RECT rR = addRowBox(y, rowH, ru ? L"Скорость поворота" : L"Smooth Turn Speed", 186, &kTipSmTurnSpd, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, ru ? L"%.0f°/с" : L"%.0f°/s", cfg.smSmoothTurnSpeed);
                addStepper(rR, 90, ACT_SM_TURN_SPEED_STEP, buf, &kTipSmTurnSpd, -1, 1, false, 34);
            } else {
                RECT rR = addRowBox(y, rowH, ru ? L"Лазерный целеуказатель" : L"Tactical Aim Laser", 110, &kTipSmLaser, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_SM_TOGGLE_LASER, 0, cfg.smShowAimLaser, &kTipSmLaser);
            }
            y += dy;
        }

        addSection(y, L"ТЕЛО ПЕРСОНАЖА (1-Е ЛИЦО VR)", L"1ST-PERSON BODY & LASER");
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Оригин. 3D тело/оружие" : L"Original 3D Body & Gun", 110, &kTipSmBody, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_SM_TOGGLE_ORIG_BODY, 0, cfg.smShowOriginalBody, &kTipSmBody);
            RECT rR = addRowBox(y, rowH, ru ? L"Скрыть торс от 1-го лица" : L"Hide Torso (1st Person)", 110, &kTipSmTorso, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_SM_TOGGLE_HIDE_TORSO, 0, cfg.smHideTorsoInFp, &kTipSmTorso);
            y += dy;
        }
        if (cfg.smTurnMode == SM_TURN_SMOOTH || !simple) {
            RECT r = addRowBox(y, rowH, ru ? L"Лазерный целеуказатель правой руки" : L"Right-Hand Tactical Aim Laser", 110, &kTipSmLaser, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_SM_TOGGLE_LASER, 0, cfg.smShowAimLaser, &kTipSmLaser);
            y += dy;
        }

        addSection(y, L"ОТДАЧА ОРУЖИЯ И ВИБРООТДАЧА БОЯ", L"WEAPON RECOIL & COMBAT HAPTICS");
        static const UiTip kTipRecoilStr{ L"Сила визуальной отдачи", L"Weapon Recoil Strength",
            L"Масштаб отката и подброса 3D-руки при выстреле (0%..150%). Не влияет на серверный прицел.",
            L"Scales 3D hand kickback/pitch on each shot (0%..150%). Server aim stays untouched." };
        static const UiTip kTipHapticStrSm{ L"Сила боевой виброотдачи", L"Combat Haptics Strength",
            L"Громкость импульсов OpenXR для выстрелов, попаданий и джетпака (0%..150%).",
            L"Master gain for OpenXR weapon fire, hit & jetpack vibrations (0%..150%)." };
        static const UiTip kTipHitJet{ L"Вибро: входящий урон, фраги и джетпак", L"Hit, Elim & Jetpack Haptics",
            L"Тяжёлый удар в обе руки при получении урона, подтверждение попадания/устранения и гул джетпака.",
            L"Heavy impact thump when damaged, crisp hit/elim confirmation and subtle jetpack thruster hum." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Визуальная отдача 3D-оружия" : L"Visual 3D Weapon Recoil", 110, &kTipSmRecoil, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_SM_TOGGLE_RECOIL, 0, cfg.smEnableWeaponRecoil, &kTipSmRecoil);
            if (cfg.smEnableWeaponRecoil) {
                RECT rR = addRowBox(y, rowH, ru ? L"Сила отдачи" : L"Recoil Strength", 186, &kTipRecoilStr, RGB(195, 224, 248), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.smRecoilStrength * 100.0f)));
                addStepper(rR, 90, ACT_SM_RECOIL_STRENGTH, buf, &kTipRecoilStr, -1, 1, false, 34);
            } else {
                addRowBox(y, rowH, ru ? L"Отдача выключена" : L"Recoil Disabled", 16, nullptr, RGB(125, 145, 170), false, 1);
            }
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Боевая виброотдача оружия" : L"Weapon Combat Haptics", 110, &kTipSmHaptics, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_SM_TOGGLE_COMBAT_HAPTICS, 0, cfg.smEnableCombatHaptics, &kTipSmHaptics);
            if (cfg.smEnableCombatHaptics) {
                RECT rR = addRowBox(y, rowH, ru ? L"Сила вибрации" : L"Haptics Strength", 186, &kTipHapticStrSm, RGB(195, 224, 248), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.smCombatHapticsStrength * 100.0f)));
                addStepper(rR, 90, ACT_SM_HAPTICS_STRENGTH, buf, &kTipHapticStrSm, -1, 1, false, 34);
            } else {
                addRowBox(y, rowH, ru ? L"Виброотдача выключена" : L"Haptics Disabled", 16, nullptr, RGB(125, 145, 170), false, 1);
            }
            y += dy;
        }
        if (cfg.smEnableCombatHaptics) {
            RECT r = addRowBox(y, rowH, ru ? L"Вибросигналы: входящий урон, устранения и джетпак" : L"Incoming Hit, Elimination & Jetpack Haptics", 110, &kTipHitJet, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_SM_TOGGLE_JETPACK_HIT_HAPTICS, 0, cfg.smEnableJetpackHitHaptics, &kTipHitJet);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"3D-индикатор попаданий и хитмаркер" : L"3D Damage Direction Indicator & Hitmarker", 110, nullptr, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_SM_TOGGLE_HIT_INDICATOR, 0, cfg.smEnableHitIndicator);
            y += dy;
        }

        addBtnStyled({ 268, y + 6, 1152, y + 44 }, ACT_SM_RESET_DEFAULTS, 0,
                     ru ? L"Сбросить настройки ShootMania (прицел и отдача) по умолчанию"
                        : L"Reset ShootMania Aim, Recoil & Haptics to Defaults",
                     false, BTN_DEFAULT);
        y += 52;
        trackBottom(y);
    } else if (curPage == PAGE_SM_HUD) {
        addSection(y, L"ОБЩИЕ НАСТРОЙКИ БОЕВОГО HUD", L"GLOBAL COMBAT HUD BEHAVIOR");
        const int rowH = 38, dy = 43;
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Скрыть стандарт. 2D HUD" : L"Hide Standard 2D HUD", 110, &kTipSmHideHud, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_SM_TOGGLE_HIDE_STD_HUD, 0, cfg.smHideStandardHud, &kTipSmHideHud);
            RECT rR = addRowBox(y, rowH, ru ? L"Минимализм (без рамки)" : L"Minimal Frameless Style", 110, nullptr, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_SM_TOGGLE_HUD_MINIMAL, 0, cfg.smHudMinimalStyle);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Прозрачность карточек" : L"Card Bg Opacity", 186, nullptr, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.smHudOpacity * 100.0f)));
            addStepper(rL, 90, ACT_SM_HUD_OPACITY, buf, nullptr, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Монитор FPS / CPU / GPU" : L"Perf Monitor (FPS/ms)", 110, &kTipPerfStats, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_PERF_STATS, 0, cfg.showPerfStats, &kTipPerfStats);
            y += dy + 4;
        }

        addSection(y, L"4 БОЕВЫЕ КАРТОЧКИ (ВИЗОР / ЗАПЯСТЬЕ / ОРУЖИЕ)", L"4 MODULAR COMBAT CARDS (VISOR / WRIST / HAND)");
        static const UiTip kTipSmAnchor{ L"Привязка карточки HUD", L"Combat HUD Card Anchor",
            L"Переключает крепление: Визор (голова), Лев. запястье (наручный экран) или Оружие (правая рука).",
            L"Cycles card attachment: Head Visor (gaze), Left Wrist (watch HUD) or Weapon Hand (gun-mounted)." };
        static const UiTip kTipSmPlace{ L"Двигать карточку рукой в VR", L"Grab & Place Card in VR",
            L"Включает перенос карточки рукой в пространстве её привязки (Grip — тянуть, стик — размер, X — выровнять).",
            L"Enter Grab-to-Place in ShootMania: hold Grip to drag relative to its anchor, Stick to resize, X to level." };
        const wchar_t* smPanelTitles[SM_HUD_PANEL_COUNT] = {
            ru ? L"Броня и стамина"  : L"Armor & Stamina",
            ru ? L"Оружие и патроны" : L"Weapon & Ammo",
            ru ? L"Таймер матча"     : L"Match Timer",
            ru ? L"Счёт и бой"       : L"Score & Combat"
        };
        for (int p = 0; p < SM_HUD_PANEL_COUNT; ++p) {
            RECT r = addRowBox(y, 40, smPanelTitles[p], 660, &kTipSmAnchor, RGB(234, 242, 250), true);
            const bool on = cfg.smHudPanelEnabled[p];
            addBtnStyled({ 466, r.top + 4, 540, r.bottom - 4 }, ACT_SM_TOGGLE_HUD_PANEL, p,
                         on ? (ru ? L"ВКЛ" : L"ON") : (ru ? L"ВЫКЛ" : L"OFF"), on, BTN_TOGGLE);

            const int anchor = std::clamp(cfg.smHudPanelAnchor[p], 0, SM_HUD_ANCHOR_COUNT - 1);
            addBtnStyled({ 548, r.top + 4, 706, r.bottom - 4 }, ACT_SM_HUD_PANEL_ANCHOR, p,
                         GetSmHudAnchorLoc(anchor, ru), anchor != SM_HUD_ANCHOR_HEAD, BTN_DEFAULT, &kTipSmAnchor);

            addBtnStyled({ 714, r.top + 4, 748, r.bottom - 4 }, ACT_SM_HUD_PANEL_WIDTH_DEC, p, L"-", false, BTN_DEFAULT);
            RECT rVal{ 753, r.top + 4, 845, r.bottom - 4 };
            DrawBox(m_dibDC, rVal, RGB(14, 20, 30), RGB(44, 62, 88), 6);
            swprintf_s(buf, ru ? L"%.2f м" : L"%.2f m", cfg.smHudPanels[p].width);
            DrawStr(m_dibDC, m_fontRow, rVal, buf, RGB(230, 244, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
            addBtnStyled({ 850, r.top + 4, 884, r.bottom - 4 }, ACT_SM_HUD_PANEL_WIDTH_INC, p, L"+", false, BTN_DEFAULT);

            addBtnStyled({ 894, r.top + 4, r.right - 8, r.bottom - 4 }, ACT_SM_PLACE_HUD_PANEL, p,
                         ru ? L"Двигать рукой (VR)" : L"Move by Hand (VR)", false, BTN_ACCENT, &kTipSmPlace);
            y += 45;
        }
        {
            addBtnStyled({ 268, y + 4, 703, y + 42 }, ACT_SM_ENABLE_ALL_HUD_PANELS, 0,
                         ru ? L"Включить все 4 панели" : L"Enable All 4 Panels", false, BTN_DEFAULT);
            addBtnStyled({ 717, y + 4, 1152, y + 42 }, ACT_SM_RESET_ALL_HUD_PANELS, 0,
                         ru ? L"Сбросить позиции и привязки (4)" : L"Reset All 4 Poses & Anchors", false, BTN_DEFAULT);
            y += 50;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"3D-индикатор попаданий и хитмаркер" : L"3D Damage Direction Indicator & Hitmarker", 110, nullptr, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_SM_TOGGLE_HIT_INDICATOR, 0, cfg.smEnableHitIndicator);
            y += dy;
        }
        addSection(y, L"3D VR-ЧАТ И БЫСТРЫЙ ПРОСМОТР (PEEK HUD)", L"3D VR CHAT HUD & PEEK HUD");
        {
            RECT rL = addRowBox(y, rowH, ru ? L"3D VR-чат в бою" : L"Enable 3D VR Chat", 110, nullptr, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_CHAT_HUD, 0, cfg.enableChatHud);
            RECT rR = addRowBox(y, rowH, ru ? L"Авто-скрытие чата" : L"Auto-Fade Inactive Chat", 110, nullptr, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_CHAT_AUTOFADE, 0, cfg.chatAutoFade);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Время до затухания" : L"Fade After (sec)", 186, nullptr, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%.0f s", cfg.chatFadeSec);
            addStepper(rL, 90, ACT_CHAT_FADE_SEC, buf, nullptr, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Прозрачность чата" : L"Chat Opacity", 186, nullptr, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.chatOpacity * 100.0f)));
            addStepper(rR, 90, ACT_CHAT_OPACITY, buf, nullptr, -1, 1, false, 34);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Ширина окна чата" : L"Chat Width", 186, nullptr, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%.2f m", cfg.chatPose.width);
            addStepper(rL, 90, ACT_CHAT_WIDTH, buf, nullptr, -1, 1, false, 34);
            addBtnStyled({ 717, y, 956, y + rowH }, ACT_PLACE_CHAT_HUD, 0,
                         ru ? L"Двигать чат рукой" : L"Grab & Place Chat", false, BTN_ACCENT);
            addBtnStyled({ 964, y, 1152, y + rowH }, ACT_RESET_CHAT_POSE, 0,
                         ru ? L"Сброс позы" : L"Reset Pose", false, BTN_DEFAULT);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Кнопка Peek HUD (показать HUD и чат удержанием)" : L"Peek HUD Hold Button (show HUD & chat)", 280, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 180, ACT_CTRL_PEEK_HUD_STEP, GetCtrlBtnLoc(cfg.ctrlBindPeekHud, ru), nullptr, -1, 1, true);
            y += dy;
        }
        addInfoBanner(y, 50, RGB(18, 34, 52), RGB(48, 108, 156),
                      ru ? L"Привязка: Визор (взгляд), Лев. запястье (часы) или Оружие (прав. рука); без контроллеров — авто-визор."
                         : L"Anchor: Head Visor, Left Wrist (watch HUD) or Weapon Hand; falls back to Head Visor on KB+Mouse.",
                      RGB(160, 222, 255),
                      ru ? L"В ручной настройке: Grip — перенести, стик — размер, X — выровнять, Курок/B — готово. Tab/Пауза — 2D HUD."
                         : L"Grab-to-Place: Grip to move, Stick to resize, X to level, Trigger/B when done. Pause/Tab restores 2D HUD.",
                      RGB(140, 210, 185));
        trackBottom(y);
    } else if (curPage == PAGE_SM_BINDS) {
        addSection(y, L"РАСКЛАДКА БОЕВЫХ КНОПОК VR", L"SHOOTMANIA COMBAT CONTROLLER BINDS");
        const struct {
            const wchar_t* labelRu;
            const wchar_t* labelEn;
            int action;
            int val;
        } kSmBinds[7] = {
            { L"Огонь / Стрельба",             L"Fire / Shoot",            ACT_SM_BIND_SHOOT,  cfg.smBindShoot  },
            { L"Действие / Джетпак / Ускор.",  L"Action / Jetpack / Dash", ACT_SM_BIND_ACTION, cfg.smBindAction },
            { L"Прыжок",                       L"Jump",                    ACT_SM_BIND_JUMP,   cfg.smBindJump   },
            { L"Навык / Оружие 1 (Slot 1)",    L"Skill / Weapon 1",        ACT_SM_BIND_SLOT1,  cfg.smBindSlot1  },
            { L"Навык / Оружие 2 (Slot 2)",    L"Skill / Weapon 2",        ACT_SM_BIND_SLOT2,  cfg.smBindSlot2  },
            { L"Навык / Оружие 3 (Slot 3)",    L"Skill / Weapon 3",        ACT_SM_BIND_SLOT3,  cfg.smBindSlot3  },
            { L"Навык / Оружие 4 (Slot 4)",    L"Skill / Weapon 4",        ACT_SM_BIND_SLOT4,  cfg.smBindSlot4  }
        };
        const int rowH = 40, dy = 46;
        for (const auto& b : kSmBinds) {
            RECT r = addRowBox(y, rowH, ru ? b.labelRu : b.labelEn, 320, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 224, b.action, GetSmCtrlBindLoc(b.val, ru), nullptr, -1, 1, true);
            y += dy;
        }
        addInfoBanner(y, 50, RGB(14, 22, 34), RGB(38, 60, 88),
                      ru ? L"Кнопка [A] при привязке к бою срабатывает мгновенно (например, Прыжок без задержки),"
                         : L"Button [A] fires combat actions immediately when bound (e.g., instant Jump),",
                      RGB(180, 215, 242),
                      ru ? L"а долгое удержание (0.65с) по-прежнему открывает или закрывает меню настроек VR."
                         : L"while holding [A] for 0.65s still opens or closes the VR Settings menu.",
                      RGB(145, 205, 220));
        addBtnStyled({ 268, y + 4, 1152, y + 44 }, ACT_RESET_SM_BINDS_DEFAULTS, 0,
                     ru ? L"Сбросить боевые кнопки ShootMania по умолчанию"
                        : L"Reset ShootMania Combat Binds to Defaults",
                     false, BTN_DEFAULT);
        y += 52;
        trackBottom(y);
    } else if (curPage == PAGE_GEN_DISPLAY) {
        addSection(y, L"СТЕРЕО-РЕНДЕР И РАЗРЕШЕНИЕ VR", L"VR STEREO & RESOLUTION");
        const int rowH = 38, dy = 43;
        static const UiTip kTipForceMode{ L"Режим VR: 6DoF / Киноэкран", L"VR Render Mode: 6DoF vs Cinema Quad",
            L"'Авто (6DoF VR)' даёт полноценное 3D с трекингом головы; 'Киноэкран (Quad)' выводит плоский виртуальный монитор.",
            L"Auto (6DoF VR) renders full stereoscopic 3D; Cinema Quad displays a flat curved-like theater screen." };
        static const UiTip kTipNativeRes{ L"Нативное разрешение VR-шлема", L"Native Headset VR Resolution",
            L"Автоматически повышает разрешение окна игры под экран вашего шлема вместо растягивания 1080p.",
            L"Matches render resolution to your VR headset panels instead of stretching a 1080p monitor window." };
        static const UiTip kTipVsync{ L"Отключить VSync игры", L"Disable Game VSync",
            L"Предотвращает блокировку частоты кадров монитором (60 Гц), чтобы шлем работал в 72/90/120 Гц.",
            L"Bypasses 60Hz monitor VSync so the VR compositor drives full 72/90/120Hz frame pacing." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Режим VR" : L"VR Mode", 184, &kTipForceMode, RGB(234, 242, 250), false, 0);
            const bool isQuad = (cfg.forceMode == VR_FORCE_QUAD);
            addBtnStyled({ rL.right - 176, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_FORCE_MODE, 0,
                         isQuad ? (ru ? L"Киноэкран (Quad)" : L"Cinema Quad") : (ru ? L"Авто (6DoF VR)" : L"Auto (6DoF VR)"),
                         !isQuad, BTN_TOGGLE, &kTipForceMode);

            RECT rR = addRowBox(y, rowH, ru ? L"Метод стерео" : L"Stereo Method", 184, &kTipStereo, RGB(234, 242, 250), false, 1);
            const bool isDual = (cfg.stereoMethod == VR_STEREO_DUAL_EYE);
            const bool dualReady = GameHooks::IsDualEyeHookReady();
            addBtnStyled({ rR.right - 176, rR.top + 4, rR.right - 8, rR.bottom - 4 }, ACT_STEREO_METHOD, 0,
                         isDual ? (dualReady ? (ru ? L"Оба глаза (Sync)" : L"Dual-Eye (Sync)") : (ru ? L"Оба (AER)" : L"Dual (AER)"))
                                : (ru ? L"По очереди (AER)" : L"Alternate (AER)"),
                         isDual, BTN_TOGGLE, &kTipStereo);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Нативное VR разрешение" : L"Native Headset Res", 122, &kTipNativeRes, RGB(234, 242, 250), false, 0);
            addBtnStyled({ rL.right - 114, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_TOGGLE_NATIVE_RES, 0,
                         cfg.nativeVrResolution ? (ru ? L"ВКЛ (VR)" : L"ON (VR)") : (ru ? L"ВЫКЛ (2D)" : L"OFF (2D)"),
                         cfg.nativeVrResolution, BTN_TOGGLE, &kTipNativeRes);
            if (cfg.nativeVrResolution) {
                RECT rR = addRowBox(y, rowH, ru ? L"Масштаб рендера VR" : L"VR Res Scale", 186, &kTipResScale, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2fx", cfg.vrResolutionScale);
                addStepper(rR, 90, ACT_RES_SCALE, buf, &kTipResScale, -1, 1, false, 34);
            } else {
                addRowBox(y, rowH, ru ? L"Масштаб отключён (2D)" : L"Res Scale Inactive (2D)", 16, nullptr, RGB(125, 145, 170), false, 1);
            }
            y += dy;
        }
        {
            static const UiTip kTipSquareAspect{ L"Квадратный рендер 1:1 под линзы VR", L"Native 1:1 Eye-Aspect VR Render",
                L"Рендерит под нативное соотношение экрана шлема (например, 2112x2112 вместо 3840x2160 16:9): ~43% меньше пикселей и выше резкость по вертикали.",
                L"Matches headset per-eye aspect ratio (e.g. 2112x2112 instead of 3840x2160 16:9): ~43% fewer shaded pixels with sharper vertical clarity." };
            static const UiTip kTipReusePssm{ L"Общие тени PSSM для обоих глаз", L"Shared Dual-Eye PSSM Shadows",
                L"Использует нативную ветку движка Nadeo: каскады теней солнца рисуются 1 раз на оба глаза (огромный прирост FPS, без смещения теней).",
                L"Uses Nadeo's native stereo branch: renders sun PSSM shadow cascades once for both eyes (huge FPS gain, zero offset)." };
            uint32_t dw = 0, dh = 0;
            wchar_t aspectLbl[64] = {};
            if (cfg.vrSquareAspectRender) {
                if (isVr && OpenXRManager::Get().GetDesiredRenderSize(dw, dh)) {
                    swprintf_s(aspectLbl, ru ? L"1:1 (%ux%u)" : L"1:1 (%ux%u)", dw, dh);
                } else {
                    wcscpy_s(aspectLbl, ru ? L"1:1 (+FPS)" : L"1:1 (+FPS)");
                }
            } else {
                wcscpy_s(aspectLbl, ru ? L"16:9 Классика" : L"16:9 Classic");
            }
            RECT rL = addRowBox(y, rowH, ru ? L"Формат рендера VR" : L"VR Render Aspect", 174, &kTipSquareAspect, RGB(234, 242, 250), false, 0);
            addBtnStyled({ rL.right - 166, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_TOGGLE_SQUARE_ASPECT, 0,
                         aspectLbl, cfg.vrSquareAspectRender, BTN_TOGGLE, &kTipSquareAspect);
            RECT rR = addRowBox(y, rowH, ru ? L"Общие тени PSSM (2 гл.)" : L"Shared Dual-Eye PSSM", 110, &kTipReusePssm, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_REUSE_PSSM, 0, cfg.reuseDualEyePssm, &kTipReusePssm);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Отключить VSync игры" : L"Disable Game VSync", 110, &kTipVsync, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_VSYNC, 0, cfg.disableVsync, &kTipVsync);
            RECT rR = addRowBox(y, rowH, ru ? L"Монитор FPS / CPU / GPU" : L"Perf Monitor (FPS/ms)", 110, &kTipPerfStats, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_PERF_STATS, 0, cfg.showPerfStats, &kTipPerfStats);
            y += dy;
        }

        addSection(y, L"ЗЕРКАЛО НА МОНИТОРЕ ПК", L"PC DESKTOP MIRROR");
        {
            RECT rL = addRowBox(y, rowH, ru ? L"Зеркало монитора" : L"Desktop Mirror", 220, &kTipMirrorMode, RGB(234, 242, 250), false, 0);
            addStepper(rL, 124, ACT_MIRROR_MODE, GetMirrorModeLoc(cfg.desktopMirrorMode, ru), &kTipMirrorMode, -1, 1, true, 34);
            if (cfg.desktopMirrorMode != VR_MIRROR_RAW) {
                RECT rR = addRowBox(y, rowH, ru ? L"Кроп / Зум зеркала" : L"Mirror Crop / Zoom", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2fx", cfg.desktopMirrorZoom);
                addStepper(rR, 90, ACT_MIRROR_ZOOM, buf, nullptr, -1, 1, false, 34);
            } else {
                addRowBox(y, rowH, ru ? L"Зум доступен в 'Стабильный'/'1 глаз'/'Кино'" : L"Zoom active in Stabilized / 1-Eye / Cinema", 16, nullptr, RGB(125, 145, 170), false, 1);
            }
            y += dy;
        }
        {
            static const UiTip kTipMirrorCrop{ L"Кроп 16:9 на мониторе", L"16:9 Monitor Crop",
                L"Обрезает зеркало VR до пропорций 16:9 без растягивания (удобно для OBS и YouTube).",
                L"Crops the VR mirror to 16:9 without stretching (ideal for OBS & YouTube)." };
            static const UiTip kTipHideMenuMir{ L"Скрыть меню на мониторе", L"Hide Menu on Mirror",
                L"Не рисует панель настроек VR на мониторе ПК, оставляя её видимой только в шлеме.",
                L"Hides this VR settings panel from the PC desktop mirror while keeping it visible in VR." };
            RECT rL = addRowBox(y, rowH, ru ? L"Кроп 16:9 (без растяжения)" : L"16:9 Crop (No Stretch)", 110, &kTipMirrorCrop, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_MIRROR_CROP, 0, cfg.desktopMirrorCrop16x9, &kTipMirrorCrop);
            RECT rR = addRowBox(y, rowH, ru ? L"Скрыть меню на мониторе" : L"Hide Menu on Mirror", 110, &kTipHideMenuMir, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_HIDE_MENU_MIRROR, 0, cfg.hideMenuOnMirror, &kTipHideMenuMir);
            y += dy;
        }
        {
            static const UiTip kTipScreenCurve{ L"Изгиб экрана / HUD", L"Screen / HUD Curve",
                L"Изогнутый цилиндрический экран OpenXR для кинотеатра и 2D HUD (0° = плоский). Редактор остаётся плоским.",
                L"Curved OpenXR cylinder layer for cinema menu & 2D HUD (0° = flat). Editors remain flat." };
            static const UiTip kTipHud2dOp{ L"Прозрачность 2D HUD", L"2D HUD Opacity",
                L"Регулирует прозрачность стандартного 2D HUD игры во время гонки.",
                L"Adjusts opacity of the game's standard 2D HUD during racing." };
            RECT rL = addRowBox(y, rowH, ru ? L"Изгиб экрана / HUD" : L"Screen / HUD Curve", 186, &kTipScreenCurve, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%d°", static_cast<int>(std::lround(cfg.screenCurveDeg)));
            addStepper(rL, 90, ACT_SCREEN_CURVE_STEP, buf, &kTipScreenCurve, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Прозрачность 2D HUD" : L"2D HUD Opacity", 186, &kTipHud2dOp, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.hud2dOpacity * 100.0f)));
            addStepper(rR, 90, ACT_HUD_2D_OPACITY_STEP, buf, &kTipHud2dOp, -1, 1, false, 34);
            y += dy;
        }

        if (!simple) {
            addSection(y, L"ГЛОБАЛЬНЫЙ 2D HUD ИГРЫ", L"GLOBAL 2D QUAD HUD");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Якорь 2D HUD" : L"2D HUD Anchor", 166, nullptr, RGB(234, 242, 250), false, 0);
                addBtnStyled({ rL.right - 158, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_TOGGLE_HUD_LOCK, 0,
                             cfg.hudHeadLocked ? (ru ? L"За взглядом" : L"Head-Locked") : (ru ? L"В кабине" : L"Cockpit"),
                             !cfg.hudHeadLocked, BTN_TOGGLE);
                RECT rR = addRowBox(y, rowH, ru ? L"Высота 2D HUD" : L"2D HUD Height", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%+.2f m", cfg.hudHeightOffset);
                addStepper(rR, 90, ACT_HUD_HEIGHT, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Дистанция 2D HUD" : L"2D HUD Distance", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f m", cfg.hudDistance);
                addStepper(rL, 90, ACT_HUD_DIST, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Ширина 2D HUD" : L"2D HUD Width", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2f m", cfg.hudWidth);
                addStepper(rR, 90, ACT_HUD_WIDTH, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
        }

        const bool anyExpActive = (cfg.vrUpscalerMode != VR_UPSCALE_OFF_CAS) || (cfg.casSharpening > 0.01f) ||
                                  (cfg.fovCropScale < 0.99f) || cfg.enableXrDepthSubmit ||
                                  (std::fabs(cfg.worldScale - 1.0f) > 0.01f) || (std::fabs(cfg.ipdScale - 1.0f) > 0.01f);
        if (!simple || anyExpActive) {
            addSection(y, L"[EXP] АПСКЕЙЛЕР, ГЛУБИНА И МАСШТАБ", L"[EXP] UPSCALER, DEPTH & WORLD SCALE", true);
            static const UiTip kTipUpscaler{ L"[EXP] Пространственный апскейлер", L"[EXP] Spatial VR Upscaler",
                L"AMD FSR 1.0 или NVIDIA NIS повышают резкость и детализацию при масштабе рендера <1.00x.",
                L"AMD FSR 1.0 or NVIDIA NIS sharpens sub-native renders toward headset panel clarity." };
            static const UiTip kTipFovCrop{ L"[EXP] Обрезка невидимых краёв FOV", L"[EXP] Hidden FOV Edge Crop",
                L"Сужает рендер периферии (70%..95%) под прокладкой шлема, заметно поднимая FPS.",
                L"Trims peripheral unseen pixels (70%..95%) behind the facial gasket to boost GPU headroom." };
            static const UiTip kTipDepth{ L"[EXP] Буфер глубины OpenXR (SSW/ASW)", L"[EXP] OpenXR Depth Submission",
                L"Передаёт Z-буфер рантайму (Virtual Desktop SSW / Oculus ASW) для более плавной репроекции кадров.",
                L"Submits hardware depth maps to OpenXR runtime (VD SSW / Oculus ASW) for cleaner reprojection." };
            {
                RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Апскейлер" : L"[EXP] Upscaler", 216, &kTipUpscaler, RGB(255, 224, 152), false, 0);
                addStepper(rL, 120, ACT_UPSCALER_MODE, GetUpscalerModeLoc(cfg.vrUpscalerMode, ru), &kTipUpscaler, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Резкость" : L"[EXP] Sharpening", 186, &kTipUpscaler, RGB(255, 224, 152), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.casSharpening * 100.0f)));
                addStepper(rR, 90, ACT_CAS_SHARPEN, buf, &kTipUpscaler, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Обрезка краёв FOV" : L"[EXP] FOV Edge Crop", 186, &kTipFovCrop, RGB(255, 224, 152), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.fovCropScale * 100.0f)));
                addStepper(rL, 90, ACT_FOV_CROP, buf, &kTipFovCrop, -1, 1, false, 34);

                RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Глубина OpenXR" : L"[EXP] OpenXR Depth", 122, &kTipDepth, RGB(255, 224, 152), false, 1);
                const bool depthUnsup = isVr && !OpenXRManager::Get().IsDepthLayerSupported();
                const wchar_t* dLbl = cfg.enableXrDepthSubmit
                    ? (depthUnsup ? (ru ? L"ВКЛ (Нет)" : L"ON (N/A)") : (ru ? L"ВКЛ" : L"ON"))
                    : (ru ? L"ВЫКЛ" : L"OFF");
                addBtnStyled({ rR.right - 114, rR.top + 4, rR.right - 8, rR.bottom - 4 }, ACT_TOGGLE_XR_DEPTH, 0,
                             dLbl, cfg.enableXrDepthSubmit && !depthUnsup, BTN_TOGGLE, &kTipDepth);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Масштаб мира" : L"[EXP] World Scale", 186, nullptr, RGB(255, 224, 152), false, 0);
                swprintf_s(buf, L"%.2fx", cfg.worldScale);
                addStepper(rL, 90, ACT_WORLD_SCALE, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Масштаб IPD" : L"[EXP] IPD Scale", 186, nullptr, RGB(255, 224, 152), false, 1);
                swprintf_s(buf, L"%.2fx", cfg.ipdScale);
                addStepper(rR, 90, ACT_IPD_SCALE, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            addBtnStyled({ 268, y + 2, 1152, y + 40 }, ACT_RESET_EXP_DEFAULTS, 0,
                         ru ? L"Сбросить все [EXP] опции к безопасным по умолчанию" : L"Reset All [EXP] Settings to Safe Defaults",
                         false, BTN_AMBER);
            y += 48;

            addSection(y, L"[EXP] MIXED REALITY PASSTHROUGH (ОКНО ДЛЯ РУЛЯ/КЛАВИАТУРЫ)", L"[EXP] MIXED REALITY PASSTHROUGH WINDOW", true);
            {
                bool hasFb = false, hasAlpha = false, ptOk = true;
                OpenXRManager::Get().GetPassthroughCapabilities(hasFb, hasAlpha, ptOk);
                const wchar_t* capMsg = (hasFb && ptOk)
                    ? (ru ? L"Статус OpenXR: XR_FB_passthrough поддерживается (цветной/ч-б проброс)"
                          : L"OpenXR Status: XR_FB_passthrough supported (hardware passthrough)")
                    : (hasAlpha
                        ? (ru ? L"Статус OpenXR: Режим ALPHA_BLEND (прозрачное окно через рантайм)"
                              : L"OpenXR Status: ALPHA_BLEND fallback supported")
                        : (ru ? L"Статус OpenXR: Проброс не обнаружен (в Virtual Desktop включите Passthrough)"
                              : L"OpenXR Status: Not reported by runtime (enable Passthrough in VD / Link)"));
                DrawBox(m_dibDC, { 268, y, 1152, y + 28 },
                        ((hasFb && ptOk) || hasAlpha) ? RGB(17, 50, 44) : RGB(48, 38, 22),
                        ((hasFb && ptOk) || hasAlpha) ? RGB(54, 198, 152) : RGB(196, 148, 62), 6);
                DrawStr(m_dibDC, m_fontSmall, { 278, y, 1142, y + 28 }, capMsg,
                        ((hasFb && ptOk) || hasAlpha) ? RGB(150, 252, 210) : RGB(255, 224, 152),
                        DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += 34;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Окно MR Passthrough" : L"[EXP] Enable MR Window", 110, nullptr, RGB(255, 224, 152), false, 0);
                addToggleBtn(rL, ACT_TOGGLE_MR_PASSTHROUGH, 0, cfg.enableMrPassthrough);
                RECT rR = addRowBox(y, rowH, ru ? L"Только в салоне" : L"Cockpit-Only Window", 110, nullptr, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TOGGLE_MR_PT_COCKPIT, 0, cfg.mrPassthroughCockpitOnly);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Ширина окна" : L"Window Width", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f m", cfg.mrPassthroughPose.width);
                addStepper(rL, 90, ACT_MR_PT_WIDTH, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Высота окна" : L"Window Height", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2f m", cfg.mrPassthroughHeight);
                addStepper(rR, 90, ACT_MR_PT_HEIGHT, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Размытие краёв" : L"Edge Feather", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f m", cfg.mrPassthroughFeather);
                addStepper(rL, 90, ACT_MR_PT_FEATHER, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Прозрачность окна" : L"Cutout Opacity", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.mrPassthroughOpacity * 100.0f)));
                addStepper(rR, 90, ACT_MR_PT_OPACITY, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT r = addRowBox(y, rowH, ru ? L"Кнопка вкл/выкл окна MR" : L"Quick Toggle Button", 280, nullptr, RGB(234, 242, 250), true);
                addStepper(r, 180, ACT_CTRL_PASSTHROUGH_STEP, GetCtrlBtnLoc(cfg.ctrlBindPassthrough, ru), nullptr, -1, 1, true);
                y += dy;
            }
            {
                addBtnStyled({ 268, y, 703, y + rowH }, ACT_PLACE_MR_PASSTHROUGH, 0,
                             ru ? L"Поставить окно рукой (VR)" : L"Grab & Place MR Window (VR)", false, BTN_ACCENT);
                addBtnStyled({ 717, y, 1152, y + rowH }, ACT_RESET_MR_PT_POSE, 0,
                             ru ? L"Сбросить позу и размер окна MR" : L"Reset MR Window Pose & Size", false, BTN_DEFAULT);
                y += dy;
            }
        } else {
            addUnlockAllBanner(y,
                L"Настройки 2D-HUD и [EXP] (FSR 1.0, NIS, FOV-кроп, OpenXR Depth, Масштаб) скрыты в базовом режиме.",
                L"2D HUD anchor & [EXP] optics (FSR 1.0, NIS, FOV crop, OpenXR Depth, World Scale) are in 'All' mode.",
                &kTipSimpleMode);
        }
        trackBottom(y);
    } else if (curPage == PAGE_GEN_SHADERS) {
        TMVSUiSnapshot tm{};
        TMVSBridge::GetUiSnapshot(tm);
        VRRtxStatus rtxSt{};
        VRRtx::GetStatus(rtxSt);
        const int rowH = 38, dy = 43;
        const int subTab = std::clamp(m_shaderSubTab, 0, 3);
        const bool rtxModeOn = (cfg.rtxMode != VR_RTX_OFF);
        std::wstring presetW(tm.activePresetName, tm.activePresetName + strlen(tm.activePresetName));
        std::wstring moodW(tm.detectedMoodName, tm.detectedMoodName + strlen(tm.detectedMoodName));
        std::wstring gpuW(rtxSt.gpuName, rtxSt.gpuName + strlen(rtxSt.gpuName));
        std::wstring rtxStW(rtxSt.statusText, rtxSt.statusText + strlen(rtxSt.statusText));

        static const UiTip kTipTmvsEn{ L"Шейдеры TM-Vibrant-Shaders", L"Enable TM-Vibrant-Shaders",
            L"Включает или полностью отключает встроенный рендер TMVS (свет, тени, небеса, погода, вода, цвет и звук).",
            L"Enables or bypasses the embedded TMVS ManiaPlanet D3D11 core (lighting, skies, weather, water, grading & audio)." };
        static const UiTip kTipTmvsQual{ L"Качество TMVS в VR", L"TMVS VR Quality Profile",
            L"Баланс VR ограничивает тяжёлые выборки AO/теней для плавных 72–90 FPS; Быстрое VR снижает GI и объёмный свет.",
            L"Balanced VR caps AO/shadow sample counts for smooth 72–90 FPS; Fast VR further reduces GI & volumetric cost." };
        static const UiTip kTipTmvsShare{ L"Коды пресетов TMVS1", L"TMVS1 Share Codes",
            L"Полная совместимость с текстовыми кодами пресетов оригинального TM-Vibrant-Shaders (через буфер обмена).",
            L"Fully compatible with TM-Vibrant-Shaders single-line TMVS1:... preset share codes via clipboard." };
        static const UiTip kTipTmvsExpWarn{ L"[EXP] Рискованный эффект для VR", L"[EXP] VR-Risky Effect",
            L"Выключено по умолчанию. Может вызывать двоение, укачивание, артефакты стерео или падение FPS в VR.",
            L"OFF by default. May cause stereo mismatch, motion sickness, visual artifacts or heavy GPU load in VR." };
        static const UiTip kTipTmvsDrops{ L"[EXP] Капли дождя/снега на линзе", L"[EXP] Lens Rain/Snow Drops",
            L"2D-эффект прилипает прямо к экранам глаз в VR — включайте только на свой страх и риск.",
            L"2D screen-space drops stick directly to both eye lenses in VR — enable at your own risk." };
        static const UiTip kTipTmvsSsr{ L"[EXP] Экранные отражения (SSR)", L"[EXP] Screen-Space Reflections (SSR)",
            L"Экранные отражения считаются отдельно на каждый глаз — возможны отличия на краях. Авто-отключается при Voxel GI / RTX.",
            L"Per-eye screen-space reflections — edges can differ in stereo. Automatically disabled when Voxel GI / RTX is active." };
        static const UiTip kTipTmvsTweaks{ L"[EXP] Твики памяти движка", L"[EXP] Engine Memory Tweaks",
            L"Меняет дальность отсечения и дистанцию LOD блоков в памяти ManiaPlanet. По умолчанию выключено.",
            L"Patches ZClip view distance & block LOD scale in ManiaPlanet memory. Completely untouched when OFF." };
        static const UiTip kTipRtxMode{ L"Единый движок освещения", L"Unified Lighting Engine",
            L"Стандарт (TMVS) работает на любой GPU. 3D Voxel GI работает без RT-ядер. Hardware RTX использует RT-ядра DXR 1.1 с авто-откатом на Voxel GI.",
            L"Standard (TMVS) runs on any GPU. 3D Voxel GI runs without RT cores. Hardware RTX uses DXR 1.1 RT Cores with auto-fallback to Voxel GI." };
        static const UiTip kTipAutoCas{ L"Объединённая резкость с VR CAS", L"Unified Sharpen with VR CAS",
            L"Автоматически выключает дублирующую резкость TMVS, если включён AMD CAS / FSR / NIS в VR (убирает ореолы и экономит GPU).",
            L"Automatically mutes duplicate TMVS sharpening when VR AMD CAS / FSR / NIS sharpening is active (cleaner image & faster GPU)." };
        static const UiTip kTipRtxView{ L"Режим просмотра RTX (не сохраняется)", L"RTX Preview View (session-only)",
            L"Финал | Сплит A|B (слева Выкл, справа RTX) | RT Отраж. | RT Свет GI | RT Тени/AO | G-Buf Z+N (нормали/глубина).",
            L"Final | Split A|B (left Off, right RTX) | RT Refl | RT GI | RT Shadow/AO | G-Buf Z+N (normals/depth)." };
        static const UiTip kTipRtxReflQual{ L"Качество отражений (разрешение и чёткость)", L"Reflection Quality (Resolution & Sharpness)",
            L"Низкое: 640-960p (макс. FPS). Среднее: до 1280p. Высокое: до 1920p натив без размытия зеркального лака. Работает в DXR и Voxel GI.",
            L"Low: 640-960p (max FPS). Medium: up to 1280p. High: up to 1920p native with razor-sharp clearcoat. Works in both DXR & Voxel GI." };
        static const UiTip kTipRtxStyle{ L"Визуальный стиль RTX / Voxel GI", L"RTX / Voxel GI Visual Style",
            L"Классика: исходный вид. Фотореализм: лак кузова, микро-блеск дорог, подсветка листвы и AgX. Кино/Неон: мокрый асфальт с лужами, яркие блики ламп/неона и AgX.",
            L"Classic: baseline look. Photoreal: clearcoat paint, dry road sheen, foliage SSS & AgX. Cinematic/Neon: damp asphalt puddles, bold lamp/neon GGX streaks & AgX." };

        // Top 4 Sub-Tab Pill Bar (x=268..1150, 4 x 216px, gap 6px)
        {
            const wchar_t* tabLabels[4] = {
                ru ? L"Обзор и движок" : L"Overview & Engine",
                ru ? L"Свет и RTX" : L"Lighting & RTX",
                ru ? L"Небо, погода и вода" : L"Sky, Weather & Water",
                ru ? L"Цвет и [EXP]" : L"Color & [EXP]"
            };
            for (int i = 0; i < 4; ++i) {
                const int tx = 268 + i * 222;
                addBtnStyled({ tx, y, tx + 216, y + 34 }, ACT_SHADERS_SUBTAB, i,
                             tabLabels[i], subTab == i,
                             (i == 3 && subTab == i) ? BTN_AMBER : (subTab == i ? BTN_ACCENT : BTN_DEFAULT));
            }
            y += 42;
        }

        if (subTab == 0) {
            // SUB-TAB 0: OVERVIEW & ENGINE
            addSection(y, L"СТАТУС ШЕЙДЕРОВ (TMVS)", L"SHADERS STATUS (TMVS)");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Шейдеры TM-Vibrant-Shaders" : L"TM-Vibrant-Shaders", 122, &kTipTmvsEn, RGB(234, 242, 250), false, 0);
                addBtnStyled({ rL.right - 114, rL.top + 4, rL.right - 8, rL.bottom - 4 }, ACT_TMVS_TOGGLE_ENABLED, 0,
                             cfg.tmvsEnabled ? (ru ? L"ВКЛ" : L"ON") : (ru ? L"ВЫКЛ" : L"OFF"),
                             cfg.tmvsEnabled, BTN_TOGGLE, &kTipTmvsEn);

                wchar_t statBuf[128] = {};
                if (!cfg.tmvsEnabled) {
                    wcscpy_s(statBuf, ru ? L"Отключено" : L"Disabled");
                } else if (tm.effectsRan) {
                    if (tm.gpuMsEye1 > 0.01f) {
                        swprintf_s(statBuf, L"HDR+Cam+Z | GPU %.1f/%.1f ms", tm.gpuMsEye0, tm.gpuMsEye1);
                    } else {
                        swprintf_s(statBuf, L"HDR+Cam+Z | GPU %.1f ms", tm.gpuMsEye0);
                    }
                } else if (tm.hdrStageRan) {
                    wcscpy_s(statBuf, ru ? L"HDR активен (без сцены)" : L"HDR active (no scene)");
                } else {
                    wcscpy_s(statBuf, ru ? L"Ожидание 3D-сцены..." : L"Waiting for 3D scene...");
                }
                COLORREF sFill = tm.effectsRan ? RGB(17, 58, 48) : RGB(36, 40, 52);
                COLORREF sBdr  = tm.effectsRan ? RGB(54, 198, 152) : RGB(78, 96, 122);
                COLORREF sTxt  = tm.effectsRan ? RGB(150, 252, 210) : RGB(196, 210, 228);
                DrawBox(m_dibDC, { 717, y, 1152, y + rowH }, sFill, sBdr, 8);
                DrawStr(m_dibDC, m_fontSmall, { 725, y, 1144, y + rowH }, statBuf, sTxt, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += dy;
            }
            if (cfg.tmvsEnabled && (tm.topPassesSummary[0] != '\0' || tm.autoQualSummary[0] != '\0')) {
                std::wstring profLine = L"Top GPU: ";
                if (tm.topPassesSummary[0] != '\0') {
                    profLine += std::wstring(tm.topPassesSummary, tm.topPassesSummary + strlen(tm.topPassesSummary));
                } else {
                    profLine += ru ? L"измерение..." : L"measuring...";
                }
                if (tm.autoQualSummary[0] != '\0') {
                    profLine += L"  |  AQ: ";
                    profLine += std::wstring(tm.autoQualSummary, tm.autoQualSummary + strlen(tm.autoQualSummary));
                }
                DrawBox(m_dibDC, { 268, y, 1152, y + 28 }, RGB(18, 28, 42), RGB(56, 86, 122), 6);
                DrawStr(m_dibDC, m_fontSmall, { 278, y, 1142, y + 28 }, profLine.c_str(), RGB(164, 212, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += 34;
            }

            // Unified 3-Mode Mutually-Exclusive Lighting Engine Selector
            addSection(y, L"ДВИЖОК ОСВЕЩЕНИЯ И ТРАССИРОВКИ", L"LIGHTING ENGINE & RAY TRACING");
            {
                const bool noRt = (rtxSt.dxrProbed && !rtxSt.dxrSupported);
                const wchar_t* engLabels[3] = {
                    ru ? L"Стандарт (TMVS)" : L"Standard (TMVS)",
                    ru ? L"3D Voxel GI (без RT)" : L"3D Voxel GI (Any GPU)",
                    noRt ? (ru ? L"Hardware RTX (нет RT)" : L"Hardware RTX (No RT)")
                         : (ru ? L"Hardware RTX (DXR)" : L"Hardware RTX (DXR)")
                };
                for (int i = 0; i < 3; ++i) {
                    const int ex = 268 + i * 297;
                    const bool active = (cfg.rtxMode == i);
                    BtnStyle st = BTN_DEFAULT;
                    if (i == 2 && noRt) st = BTN_AMBER;
                    else if (active) st = (i == 0) ? BTN_TOGGLE : BTN_ACCENT;
                    addBtnStyled({ ex, y, ex + 290, y + 40 }, ACT_RTX_SET_MODE, i,
                                 engLabels[i], active, st, &kTipRtxMode);
                }
                y += 46;

                wchar_t line1[192] = {};
                wchar_t line2[192] = {};
                const wchar_t* gpuDisp = gpuW.empty() ? (ru ? L"определение..." : L"detecting...") : gpuW.c_str();
                if (!rtxSt.dxrProbed) {
                    swprintf_s(line1, ru ? L"GPU: %ls  |  Проверка DXR 1.1... (Стандарт TMVS и Voxel GI доступны на любой GPU)"
                                         : L"GPU: %ls  |  Probing DXR 1.1... (Standard TMVS & Voxel GI work on any GPU)", gpuDisp);
                } else if (rtxSt.dxrSupported) {
                    swprintf_s(line1, ru ? L"GPU: %ls  |  DXR 1.1 RT-ядра поддерживаются"
                                         : L"GPU: %ls  |  DXR 1.1 RT Cores supported", gpuDisp);
                } else {
                    swprintf_s(line1, ru ? L"GPU: %ls  |  RT-ядер нет — используйте Стандарт TMVS или 3D Voxel GI"
                                         : L"GPU: %ls  |  No RT cores — use Standard TMVS or 3D Voxel GI", gpuDisp);
                }

                if (cfg.rtxMode == VR_RTX_OFF) {
                    wcscpy_s(line2, ru ? L"Стандартный режим TMVS: экранные AO/GI/Неон включены, 0% нагрузки RTX."
                                       : L"Standard TMVS: screen-space AO/GI/Neon active, zero RTX overhead.");
                } else {
                    const wchar_t* stDisp = rtxStW.empty() ? (ru ? L"ожидание сцены..." : L"waiting for scene...") : rtxStW.c_str();
                    swprintf_s(line2, ru ? L"Статус: %ls  |  Дубли TMVS (AO/GI/Неон/SSR) авто-отключены (+FPS, без конфликтов)"
                                         : L"Status: %ls  |  Dup TMVS passes (AO/GI/Neon/SSR) auto-muted (+FPS, zero conflicts)", stDisp);
                }
                COLORREF bFill = (rtxModeOn && rtxSt.activeMode == VR_RTX_DXR) ? RGB(17, 50, 44)
                    : (rtxModeOn ? RGB(20, 40, 62) : RGB(18, 28, 42));
                COLORREF bBdr  = (rtxModeOn && rtxSt.activeMode == VR_RTX_DXR) ? RGB(54, 198, 152)
                    : (rtxModeOn ? RGB(82, 168, 255) : RGB(56, 86, 122));
                COLORREF bCol1 = (rtxSt.dxrProbed && !rtxSt.dxrSupported && cfg.rtxMode == VR_RTX_DXR)
                    ? RGB(255, 224, 152) : RGB(180, 232, 255);
                addInfoBanner(y, 48, bFill, bBdr, line1, bCol1, line2,
                              rtxModeOn ? RGB(150, 252, 210) : RGB(164, 212, 255));

                if (rtxModeOn && !tm.hdrStage) {
                    RECT rWarn = addRowBox(y, rowH,
                        ru ? L"Для работы Voxel GI / RTX требуется HDR-этап (сейчас ВЫКЛ)!"
                           : L"Voxel GI / RTX requires HDR Stage (currently OFF)!",
                        166, &kTipRtxMode, RGB(255, 224, 152), true);
                    addBtnStyled({ rWarn.right - 158, rWarn.top + 4, rWarn.right - 8, rWarn.bottom - 4 },
                                 ACT_TMVS_HDR_STAGE, 0,
                                 ru ? L"Включить HDR" : L"Enable HDR", true, BTN_AMBER, &kTipRtxMode);
                    y += dy;
                }
                if (rtxModeOn) {
                    addSection(y,
                        cfg.rtxStylePreset == VR_RTX_STYLE_CUSTOM ? L"ВИЗУАЛЬНЫЙ СТИЛЬ (СВОЙ)" : L"ВИЗУАЛЬНЫЙ СТИЛЬ",
                        cfg.rtxStylePreset == VR_RTX_STYLE_CUSTOM ? L"VISUAL STYLE (CUSTOM)" : L"VISUAL STYLE");
                    const wchar_t* stLabels[3] = {
                        ru ? L"Классика" : L"Classic",
                        ru ? L"Фотореализм (AgX)" : L"Photoreal (AgX)",
                        ru ? L"Кино / Неон (AgX)" : L"Cinematic / Neon"
                    };
                    for (int i = 0; i < 3; ++i) {
                        const int sx = 268 + i * 297;
                        const bool active = (cfg.rtxStylePreset == i);
                        BtnStyle st = active ? (i == 2 ? BTN_AMBER : BTN_ACCENT) : BTN_DEFAULT;
                        addBtnStyled({ sx, y, sx + 290, y + 36 }, ACT_RTX_SET_STYLE, i,
                                     stLabels[i], active, st, &kTipRtxStyle);
                    }
                    y += 44;
                }
            }

            addSection(y, L"ПРЕСЕТЫ И ПРОИЗВОДИТЕЛЬНОСТЬ", L"PRESETS & PERFORMANCE");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Пресет (15+)" : L"Preset (15+)", 260, &kTipTmvsEn, RGB(234, 242, 250), false, 0);
                addStepper(rL, 164, ACT_TMVS_PRESET_STEP, presetW.c_str(), &kTipTmvsEn, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Интенсивность" : L"Intensity", 210, nullptr, RGB(234, 242, 250), false, 1);
                addStepper(rR, 114, ACT_TMVS_INTENSITY_STEP, GetTmvsIntensityLoc(tm.intensity, ru), nullptr, -1, 1, true, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Качество VR" : L"VR Quality", 230, &kTipTmvsQual, RGB(234, 242, 250), false, 0);
                addStepper(rL, 134, ACT_TMVS_VR_QUALITY_STEP, GetTmvsVrQualityLoc(cfg.tmvsVrQuality, ru), &kTipTmvsQual, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Авто-качество" : L"AutoQuality", 110, &kTipTmvsQual, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TMVS_TOGGLE_AUTO_QUALITY, 0, tm.autoQuality, &kTipTmvsQual);
                y += dy;
            }
            {
                swprintf_s(buf, L"%.0f FPS", tm.targetFps);
                RECT rL = addRowBox(y, rowH, ru ? L"Целевой FPS" : L"Target FPS", 186, &kTipTmvsQual, RGB(234, 242, 250), false, 0);
                addStepper(rL, 90, ACT_TMVS_TARGET_FPS_STEP, buf, &kTipTmvsQual, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Сглаживание SMAA" : L"SMAA Anti-Aliasing", 206, nullptr, RGB(234, 242, 250), false, 1);
                addStepper(rR, 110, ACT_TMVS_AA, GetTmvsSmaaLoc(cfg.tmvsSmaaQuality, ru), nullptr, -1, 1, true, 34);
                y += dy;
            }
            if (!simple) {
                {
                    swprintf_s(buf, ru ? L"Авто по погоде/суткам (%ls)" : L"Auto Map Mood (%ls)", moodW.c_str());
                    RECT rL = addRowBox(y, rowH, buf, 110, nullptr, RGB(234, 242, 250), false, 0);
                    addToggleBtn(rL, ACT_TMVS_TOGGLE_AUTO_MOOD, 0, tm.autoMood, nullptr);
                    RECT rR = addRowBox(y, rowH, tm.mapLookActive
                        ? (ru ? L"Шейдеры карт [TMVS] (активны)" : L"Author Map Looks (active)")
                        : (ru ? L"Шейдеры авторов карт [TMVS]" : L"Author Map Looks [TMVS]"), 110, nullptr, RGB(234, 242, 250), false, 1);
                    addToggleBtn(rR, ACT_TMVS_TOGGLE_MAP_LOOKS, 0, tm.useMapLooks, nullptr);
                    y += dy;
                }
                {
                    addBtnStyled({ 268, y, 558, y + rowH }, ACT_TMVS_COPY_SHARE, 0,
                                 ru ? L"Копир. код TMVS1" : L"Copy TMVS1 Code", false, BTN_DEFAULT, &kTipTmvsShare);
                    addBtnStyled({ 565, y, 855, y + rowH }, ACT_TMVS_PASTE_SHARE, 0,
                                 ru ? L"Встав. код TMVS1" : L"Paste TMVS1 Code", false, BTN_DEFAULT, &kTipTmvsShare);
                    addBtnStyled({ 862, y, 1152, y + rowH }, ACT_TMVS_RESET_PRESET, 0,
                                 ru ? L"Сброс пресета" : L"Reset Preset", false, BTN_AMBER);
                    y += dy;
                }
                addSection(y, L"ИНДИВИДУАЛЬНЫЙ СВЕТ ПО РЕЖИМУ / СЛУЧАЙНЫЙ", L"PER-MODE LIGHTING / RANDOM");
                {
                    char envKey[64] = {};
                    if (!GameHooks::GetActiveEnvKey(envKey, sizeof(envKey)) || envKey[0] == '\0') strcpy_s(envKey, "Global");
                    std::wstring envW(envKey, envKey + strlen(envKey));
                    char lookName[96] = {};
                    TMVSBridge::GetLastAppliedLookName(lookName, sizeof(lookName));
                    std::wstring lookW(lookName, lookName + strlen(lookName));
                    auto itLook = cfg.modeLooks.find(envKey);
                    const bool hasSaved = (itLook != cfg.modeLooks.end() && itLook->second.hasSaved);
                    wchar_t modeLine[192] = {};
                    swprintf_s(modeLine, ru ? L"Режим: %ls   |   Выбор: %ls   |   Активно: %ls"
                                            : L"Mode: %ls   |   Source: %ls   |   Applied: %ls",
                               envW.c_str(),
                               cfg.randomLookMode ? (ru ? L"Случайный" : L"Random")
                                                  : (hasSaved ? (ru ? L"Сохранён" : L"Saved") : (ru ? L"Авто-рандом" : L"Auto-random")),
                               lookW.empty() ? L"..." : lookW.c_str());
                    DrawBox(m_dibDC, { 268, y, 1152, y + 28 }, RGB(18, 28, 42), RGB(56, 86, 122), 6);
                    DrawStr(m_dibDC, m_fontSmall, { 278, y, 1142, y + 28 }, modeLine, RGB(164, 212, 255), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                    y += 34;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Случайный свет/небо/погода" : L"Random Lighting / Sky / Weather", 110, nullptr, RGB(234, 242, 250), false, 0);
                    addToggleBtn(rL, ACT_TOGGLE_RANDOM_LOOK, 0, cfg.randomLookMode);
                    addBtnStyled({ 717, y, 932, y + rowH }, ACT_SHUFFLE_LOOK_NOW, 0,
                                 ru ? L"Перемешать сейчас" : L"Shuffle Now", false, BTN_ACCENT);
                    addBtnStyled({ 939, y, 1152, y + rowH }, ACT_CLEAR_MODE_LOOK, 0,
                                 ru ? L"Сбросить выбор режима" : L"Clear Mode Look", false, BTN_DEFAULT);
                    y += dy;
                }
            } else {
                addUnlockAllBanner(y,
                    L"Авто-настроение карт, коды TMVS1 и рискованные [EXP] опции скрыты в базовом режиме.",
                    L"Auto map mood, Author Map Looks, TMVS1 codes & [EXP] options are hidden in Simple mode.",
                    &kTipSimpleMode);
            }
        } else if (subTab == 1) {
            // SUB-TAB 1: LIGHTING & RTX
            if (rtxModeOn) {
                addSection(y, L"ТРАССИРОВКА ЛУЧЕЙ (VOXEL GI / HARDWARE RTX)", L"RAY TRACING (VOXEL GI / HARDWARE RTX)", true);
                {
                    const wchar_t* engName = (cfg.rtxMode == VR_RTX_DXR)
                        ? ((rtxSt.dxrProbed && !rtxSt.dxrSupported)
                            ? (ru ? L"3D Voxel GI (авто-откат с DXR)" : L"3D Voxel GI (DXR fallback)")
                            : L"Hardware RTX (DXR 1.1)")
                        : (ru ? L"3D Voxel GI (без RT-ядер)" : L"3D Voxel GI (Any GPU)");
                    swprintf_s(buf, ru ? L"Активен движок: %ls   |   Статус: %ls"
                                       : L"Active engine: %ls   |   Status: %ls",
                               engName, rtxStW.empty() ? L"..." : rtxStW.c_str());
                    addInfoBanner(y, 48, RGB(20, 44, 62), RGB(68, 168, 224),
                                  buf, RGB(180, 240, 255),
                                  ru ? L"Экранные AO, Контактные тени, GI, Неон-спилл и SSR TMVS авто-отключены (нет двойных теней и шлейфов, +FPS)."
                                     : L"Duplicate TMVS screen-space AO, Contact Shadows, GI, Neon Spill & SSR are auto-muted (no trails/double shadows, +FPS).",
                                  RGB(150, 252, 210));
                }
                {
                    const wchar_t* qLbl = (cfg.rtxQuality == 0) ? (ru ? L"Быстро (1 SPP)" : L"Perf (1 SPP)")
                        : ((cfg.rtxQuality == 1) ? (ru ? L"Баланс (2 SPP)" : L"Bal. (2 SPP)") : (ru ? L"Высок. (4 SPP)" : L"High (4 SPP)"));
                    RECT rL = addRowBox(y, rowH, ru ? L"Качество RT" : L"RT Quality", 218, &kTipRtxMode, RGB(255, 224, 152), false, 0);
                    addStepper(rL, 122, ACT_RTX_QUALITY, qLbl, &kTipRtxMode, -1, 1, true, 34);
                    const wchar_t* rqLbl = (cfg.rtxReflectQuality == 0) ? (ru ? L"Низкое" : L"Low")
                        : ((cfg.rtxReflectQuality == 1) ? (ru ? L"Среднее" : L"Medium") : (ru ? L"Высокое" : L"High"));
                    RECT rR = addRowBox(y, rowH, ru ? L"Качество отражений" : L"Reflection Quality", 218, &kTipRtxReflQual, RGB(180, 240, 255), false, 1);
                    addStepper(rR, 122, ACT_RTX_REFL_QUALITY, rqLbl, &kTipRtxReflQual, -1, 1, true, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"RT Отраж. свет (GI)" : L"RT Bounce GI", 186, &kTipRtxMode, RGB(255, 224, 152), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxGiStrength * 100.0f)));
                    addStepper(rL, 90, ACT_RTX_GI, buf, &kTipRtxMode, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"RT Отражения" : L"RT Reflections", 186, &kTipRtxMode, RGB(255, 224, 152), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxReflectStrength * 100.0f)));
                    addStepper(rR, 90, ACT_RTX_REFL, buf, &kTipRtxMode, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"RT Тени и AO" : L"RT Shadows & AO", 186, &kTipRtxMode, RGB(255, 224, 152), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxShadowStrength * 100.0f)));
                    addStepper(rL, 90, ACT_RTX_SHADOW, buf, &kTipRtxMode, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Дальность лучей" : L"RT Max Range", 186, &kTipRtxMode, RGB(255, 224, 152), false, 1);
                    swprintf_s(buf, L"%.0f m", cfg.rtxMaxRange);
                    addStepper(rR, 90, ACT_RTX_RANGE, buf, &kTipRtxMode, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Мягкие тени солнца" : L"Soft Sun Shadows", 186, nullptr, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%.2f", tm.softShadows);
                    addStepper(rL, 90, ACT_TMVS_SOFT_SHADOWS, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Лампы и прожекторы" : L"Floodlights", 186, nullptr, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%.1f", tm.floodlights);
                    addStepper(rR, 90, ACT_TMVS_FLOODLIGHTS, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
                {
                    const wchar_t* vLbl = ru
                        ? (cfg.rtxDebugView == 1 ? L"Сплит A|B" : cfg.rtxDebugView == 2 ? L"RT Отраж." : cfg.rtxDebugView == 3 ? L"RT Свет GI" : cfg.rtxDebugView == 4 ? L"RT Тени/AO" : cfg.rtxDebugView == 5 ? L"G-Buf Z+N" : L"Финал")
                        : (cfg.rtxDebugView == 1 ? L"Split A|B" : cfg.rtxDebugView == 2 ? L"RT Refl" : cfg.rtxDebugView == 3 ? L"RT GI" : cfg.rtxDebugView == 4 ? L"RT Shadow" : cfg.rtxDebugView == 5 ? L"G-Buf Z+N" : L"Final");
                    RECT rL = addRowBox(y, rowH, ru ? L"RTX Просмотр (сессия)" : L"RTX Preview (session)", 238, &kTipRtxView, RGB(180, 240, 255), false, 0);
                    addStepper(rL, 142, ACT_RTX_DEBUG_VIEW, vLbl, &kTipRtxView, -1, 1, true, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"RT-отражения на воде (360°)" : L"360° RT Water Reflections", 110, nullptr, RGB(180, 240, 255), false, 1);
                    addToggleBtn(rR, ACT_RTX_WATER_REFL, 0, cfg.rtxWaterReflections);
                    y += dy;
                }
                addSection(y,
                    cfg.rtxStylePreset == VR_RTX_STYLE_CUSTOM ? L"МАТЕРИАЛЫ И ВИЗУАЛЬНЫЙ СТИЛЬ (СВОЙ)" : L"МАТЕРИАЛЫ И ВИЗУАЛЬНЫЙ СТИЛЬ",
                    cfg.rtxStylePreset == VR_RTX_STYLE_CUSTOM ? L"MATERIALS & VISUAL STYLE (CUSTOM)" : L"MATERIALS & VISUAL STYLE");
                {
                    const wchar_t* stLabels[3] = {
                        ru ? L"Классика" : L"Classic",
                        ru ? L"Фотореализм (AgX)" : L"Photoreal (AgX)",
                        ru ? L"Кино / Неон (AgX)" : L"Cinematic / Neon"
                    };
                    for (int i = 0; i < 3; ++i) {
                        const int sx = 268 + i * 297;
                        const bool active = (cfg.rtxStylePreset == i);
                        BtnStyle st = active ? (i == 2 ? BTN_AMBER : BTN_ACCENT) : BTN_DEFAULT;
                        addBtnStyled({ sx, y, sx + 290, y + 36 }, ACT_RTX_SET_STYLE, i,
                                     stLabels[i], active, st, &kTipRtxStyle);
                    }
                    y += 44;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Лак авто (Clearcoat)" : L"Car Clearcoat", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxClearcoat * 100.0f)));
                    addStepper(rL, 90, ACT_RTX_CLEARCOAT, buf, &kTipRtxStyle, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Микро-блеск дорог" : L"Road Micro-Sheen", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxRoadSheen * 100.0f)));
                    addStepper(rR, 90, ACT_RTX_ROAD_SHEEN, buf, &kTipRtxStyle, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Мокрый асфальт / лужи" : L"Wet Asphalt / Puddles", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxWetAsphalt * 100.0f)));
                    addStepper(rL, 90, ACT_RTX_WET_ASPHALT, buf, &kTipRtxStyle, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Блики неона и ламп" : L"Neon / Lamp Specular", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxLocalSpec * 100.0f)));
                    addStepper(rR, 90, ACT_RTX_LOCAL_SPEC, buf, &kTipRtxStyle, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Подсветка листвы" : L"Foliage Backlight", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxFoliageGlow * 100.0f)));
                    addStepper(rL, 90, ACT_RTX_FOLIAGE_GLOW, buf, &kTipRtxStyle, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Свечение атмосферы" : L"Atmosphere Glow", 186, &kTipRtxStyle, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.rtxAtmoGlow * 100.0f)));
                    addStepper(rR, 90, ACT_RTX_ATMO_GLOW, buf, &kTipRtxStyle, -1, 1, false, 34);
                    y += dy;
                }
            } else {
                addSection(y, L"ОСВЕЩЕНИЕ TMVS (ЭКРАННЫЙ РЕЖИМ — ДЛЯ ЛЮБЫХ GPU)", L"TMVS LIGHTING (SCREEN-SPACE — ANY GPU)");
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Затенение (AO)" : L"Ambient Occlusion", 186, nullptr, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%.1f", tm.aoStrength);
                    addStepper(rL, 90, ACT_TMVS_AO, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Контактные тени" : L"Contact Shadows", 186, nullptr, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.shadowStrength * 100.0f)));
                    addStepper(rR, 90, ACT_TMVS_SHADOWS, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Мягкие тени солнца" : L"Soft Sun Shadows", 186, nullptr, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%.2f", tm.softShadows);
                    addStepper(rL, 90, ACT_TMVS_SOFT_SHADOWS, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Отражённый свет (GI)" : L"Bounce Light (GI)", 186, nullptr, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%.1f", tm.globalIllumination);
                    addStepper(rR, 90, ACT_TMVS_GI, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"Свет неона" : L"Neon Spill Light", 186, nullptr, RGB(234, 242, 250), false, 0);
                    swprintf_s(buf, L"%.1f", tm.neonLight);
                    addStepper(rL, 90, ACT_TMVS_NEON_LIGHT, buf, nullptr, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"Лампы и прожекторы" : L"Floodlights", 186, nullptr, RGB(234, 242, 250), false, 1);
                    swprintf_s(buf, L"%.1f", tm.floodlights);
                    addStepper(rR, 90, ACT_TMVS_FLOODLIGHTS, buf, nullptr, -1, 1, false, 34);
                    y += dy;
                }
            }

            addSection(y, L"ФАРЫ, АТМОСФЕРА И ЭФФЕКТЫ АВТО", L"HEADLIGHTS, ATMOSPHERE & CAR EFFECTS");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Фары машины" : L"Car Headlights", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.carHeadlights * 100.0f)));
                addStepper(rL, 90, ACT_TMVS_HEADLIGHTS, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Неоновый след авто" : L"Car Neon Trail", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.1f", tm.neonTrail);
                addStepper(rR, 90, ACT_TMVS_NEON_TRAIL, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Свечение (Bloom)" : L"Bloom", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f", tm.bloom);
                addStepper(rL, 90, ACT_TMVS_BLOOM, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Объёмный свет" : L"Volumetric Light", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.1f", tm.volumetricLight);
                addStepper(rR, 90, ACT_TMVS_VOLUMETRIC, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Лучи света (God Rays)" : L"God Rays", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.1f", tm.godRays);
                addStepper(rL, 90, ACT_TMVS_GOD_RAYS, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Туман / Дымка" : L"Haze / Fog", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.1f", tm.fogDensity);
                addStepper(rR, 90, ACT_TMVS_FOG, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
        } else if (subTab == 2) {
            // SUB-TAB 2: SKY, WEATHER & WATER
            addSection(y, L"НЕБО И НОЧЬ", L"SKY & NIGHT");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Режим неба" : L"Sky Mode", 232, nullptr, RGB(234, 242, 250), false, 0);
                addStepper(rL, 136, ACT_TMVS_SKY_MODE, GetTmvsSkyModeLoc(tm.skyMode, ru), nullptr, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Яркость неба" : L"Sky Brightness", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.1fx", tm.skyBrightness);
                addStepper(rR, 90, ACT_TMVS_SKY_BRIGHT, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Поворот неба" : L"Sky Rotation", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.0f°", tm.skyRotation);
                addStepper(rL, 90, ACT_TMVS_SKY_ROT, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Реальная ночь" : L"Real Night", 110, nullptr, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TMVS_GAME_NIGHT, 0, tm.gameNight, nullptr);
                y += dy;
            }
            {
                RECT rN = addRowBox(y, rowH, ru ? L"Глубина ночи" : L"Night Depth", 186, nullptr, RGB(234, 242, 250), true);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.nightDepth * 100.0f)));
                addStepper(rN, 90, ACT_TMVS_NIGHT_DEPTH, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            if (tm.skyMode == 3 || tm.skyMode == 5) {
                RECT rL = addRowBox(y, rowH, ru ? L"Свет Чёрной дыры" : L"Black Hole Moon", 216, nullptr, RGB(234, 242, 250), false, 0);
                addStepper(rL, 120, ACT_TMVS_ENGINE_MOON, GetTmvsMoonModeLoc(tm.engineMoon, ru), nullptr, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Яркость луны ЧД" : L"BH Moon Power", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2f", tm.blackHoleMoon);
                addStepper(rR, 90, ACT_TMVS_BH_MOON, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }

            addSection(y, L"ПОГОДА И ПОВЕРХНОСТЬ ДОРОГИ", L"WEATHER & ROAD SURFACE");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Дождь (3D)" : L"Rain (3D)", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.1f", tm.rain);
                addStepper(rL, 90, ACT_TMVS_RAIN, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Снег (3D)" : L"Snow (3D)", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.1f", tm.snow);
                addStepper(rR, 90, ACT_TMVS_SNOW, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Мокрый асфальт" : L"Wet Roads", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.wetness * 100.0f)));
                addStepper(rL, 90, ACT_TMVS_WETNESS, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Лужи (Puddles)" : L"Puddles", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.puddles * 100.0f)));
                addStepper(rR, 90, ACT_TMVS_EXP_PUDDLES, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Сухие отражения" : L"Dry Reflections", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.1f", tm.reflections);
                addStepper(rL, 90, ACT_TMVS_EXP_REFL_STR, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Снежный покров" : L"Snow Cover", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.snowCover * 100.0f)));
                addStepper(rR, 90, ACT_TMVS_SNOW_COVER, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Молнии" : L"Lightning", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.lightning * 100.0f)));
                addStepper(rL, 90, ACT_TMVS_LIGHTNING, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Брызги за авто" : L"Car Spray", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.spray * 100.0f)));
                addStepper(rR, 90, ACT_TMVS_SPRAY, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Звук погоды (дождь/гром)" : L"Weather Sound", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.weatherSound * 100.0f)));
                addStepper(rL, 90, ACT_TMVS_WEATHER_SOUND, buf, nullptr, -1, 1, false, 34);
                const wchar_t* reflNote = rtxModeOn
                    ? (ru ? L"Отражения дорог: 3D RT/Voxel активны" : L"Road refl.: 3D RT/Voxel active")
                    : (cfg.tmvsExpRoadReflections
                        ? (ru ? L"Отражения дорог: [EXP] SSR включён" : L"Road refl.: [EXP] SSR enabled")
                        : (ru ? L"Отражения дорог: небо (SSR в [EXP])" : L"Road refl.: sky (SSR in [EXP])"));
                DrawBox(m_dibDC, { 717, y, 1152, y + rowH },
                        rtxModeOn ? RGB(17, 50, 44) : RGB(24, 34, 48),
                        rtxModeOn ? RGB(54, 198, 152) : RGB(56, 86, 122), 8);
                DrawStr(m_dibDC, m_fontSmall, { 725, y, 1144, y + rowH }, reflNote,
                        rtxModeOn ? RGB(150, 252, 210) : RGB(164, 212, 255),
                        DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += dy;
            }

            addSection(y, L"ВОДА", L"WATER");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Вид воды" : L"Water Look", 216, nullptr, RGB(234, 242, 250), false, 0);
                addStepper(rL, 120, ACT_TMVS_WATER_LOOK, GetTmvsWaterLookLoc(tm.waterLook, ru), nullptr, -1, 1, true, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Прозрачность воды" : L"Water Clarity", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.waterClarity * 100.0f)));
                addStepper(rR, 90, ACT_TMVS_WATER_CLARITY, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT r = addRowBox(y, rowH, ru ? L"RT-отражения на воде (360°, DXR / Voxel GI)" : L"360° RT Water Reflections (DXR / Voxel GI)", 110, nullptr, RGB(180, 240, 255), true);
                addToggleBtn(r, ACT_RTX_WATER_REFL, 0, cfg.rtxWaterReflections);
                y += dy;
            }
        } else {
            // SUB-TAB 3: COLOR & [EXP]
            addSection(y, L"ЦВЕТОКОРРЕКЦИЯ И КОНВЕЙЕР", L"COLOR GRADING & PIPELINE");
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Экспозиция (EV)" : L"Exposure (EV)", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%+.1f", tm.exposure);
                addStepper(rL, 90, ACT_TMVS_EXPOSURE, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Контраст" : L"Contrast", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%.2f", tm.contrast);
                addStepper(rR, 90, ACT_TMVS_CONTRAST, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Насыщенность" : L"Saturation", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%.2f", tm.saturation);
                addStepper(rL, 90, ACT_TMVS_SATURATION, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Сочность (Vibrance)" : L"Vibrance", 186, nullptr, RGB(234, 242, 250), false, 1);
                swprintf_s(buf, L"%+.2f", tm.vibrance);
                addStepper(rR, 90, ACT_TMVS_VIBRANCE, buf, nullptr, -1, 1, false, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Температура" : L"Temperature", 186, nullptr, RGB(234, 242, 250), false, 0);
                swprintf_s(buf, L"%+.2f", tm.temperature);
                addStepper(rL, 90, ACT_TMVS_TEMPERATURE, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Тонмаппинг" : L"Tone Curve", 190, nullptr, RGB(234, 242, 250), false, 1);
                addStepper(rR, 94, ACT_TMVS_TONE_CURVE, GetTmvsToneCurveLoc(tm.toneCurve, ru), nullptr, -1, 1, true, 34);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"Резкость TMVS" : L"TMVS Sharpen", 196, nullptr, RGB(234, 242, 250), false, 0);
                if (tm.sharpenSuppressedByCas) {
                    wcscpy_s(buf, L"0% (CAS)");
                } else {
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.sharpen * 100.0f)));
                }
                addStepper(rL, 100, ACT_TMVS_SHARPEN, buf, nullptr, -1, 1, false, 34);
                RECT rR = addRowBox(y, rowH, ru ? L"Авто-откл. резкости при CAS" : L"Auto-Mute Sharpen w/ CAS", 110, &kTipAutoCas, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TMVS_AUTO_SUPPRESS_SHARPEN, 0, cfg.tmvsAutoSuppressSharpenWithCas, &kTipAutoCas);
                y += dy;
            }
            {
                RECT rL = addRowBox(y, rowH, ru ? L"HDR-этап (до тонмапа)" : L"HDR Stage (pre-tonemap)", 110, nullptr, RGB(234, 242, 250), false, 0);
                addToggleBtn(rL, ACT_TMVS_HDR_STAGE, 0, tm.hdrStage, nullptr);
                RECT rR = addRowBox(y, rowH, ru ? L"Источники света движка" : L"Engine Light Draws", 110, nullptr, RGB(234, 242, 250), false, 1);
                addToggleBtn(rR, ACT_TMVS_ENGINE_LIGHTS, 0, tm.engineLightDraws, nullptr);
                y += dy;
            }

            const bool anyTmvsExpOn = cfg.tmvsExpLensDrops || cfg.tmvsExpRoadReflections || cfg.tmvsExpVolumetricClouds ||
                                      cfg.tmvsExpMotionBlur || cfg.tmvsExpDof || cfg.tmvsExpLensFlare ||
                                      cfg.tmvsExpChromaticAberration || cfg.tmvsExpVignetteGrain ||
                                      cfg.tmvsExpEngineTweaks || cfg.tmvsExpDebugView;
            if (!simple || anyTmvsExpOn) {
                addSection(y, L"[EXP] РИСКОВАННЫЕ ЭФФЕКТЫ ДЛЯ VR (НА СВОЙ СТРАХ И РИСК)", L"[EXP] RISKY VR EFFECTS (AT YOUR OWN RISK)", true);
                DrawBox(m_dibDC, { 268, y, 1152, y + 32 }, RGB(54, 34, 14), RGB(190, 128, 42), 7);
                DrawStr(m_dibDC, m_fontSmall, { 278, y, 1142, y + 32 },
                        ru ? L"Внимание: могут вызывать двоение, укачивание, артефакты стерео или просадку FPS. По умолчанию ВСЁ выключено."
                           : L"Warning: may cause stereo mismatch, motion sickness or heavy FPS loss in VR. Everything here is OFF by default.",
                        RGB(255, 220, 148), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
                y += 38;

                {
                    RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Капли на линзе" : L"[EXP] Lens Drops (2D)", 110, &kTipTmvsDrops, RGB(255, 224, 152), false, 0);
                    addToggleBtn(rL, ACT_TMVS_EXP_LENS_DROPS, 0, cfg.tmvsExpLensDrops, &kTipTmvsDrops);
                    RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Экранные отраж. SSR" : L"[EXP] Screen-Space SSR", rtxModeOn ? 168 : 110, &kTipTmvsSsr, RGB(255, 224, 152), false, 1);
                    if (rtxModeOn) {
                        addBtnStyled({ rR.right - 160, rR.top + 4, rR.right - 8, rR.bottom - 4 }, ACT_TMVS_EXP_ROAD_REFL, 0,
                                     ru ? L"Авто-ВЫКЛ (RTX)" : L"Auto-OFF (RTX)", false, BTN_DEFAULT, &kTipTmvsSsr);
                    } else {
                        addToggleBtn(rR, ACT_TMVS_EXP_ROAD_REFL, 0, cfg.tmvsExpRoadReflections, &kTipTmvsSsr);
                    }
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Объёмные облака" : L"[EXP] Volumetric Clouds", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    addToggleBtn(rL, ACT_TMVS_EXP_VOL_CLOUDS, 0, cfg.tmvsExpVolumetricClouds, &kTipTmvsExpWarn);
                    RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Motion Blur" : L"[EXP] Motion Blur", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    addToggleBtn(rR, ACT_TMVS_EXP_MOTION_BLUR, 0, cfg.tmvsExpMotionBlur, &kTipTmvsExpWarn);
                    y += dy;
                }
                if (cfg.tmvsExpVolumetricClouds || cfg.tmvsExpMotionBlur) {
                    RECT rL = addRowBox(y, rowH, ru ? L"  Сила облаков" : L"  Clouds Strength", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.volumetricClouds * 100.0f)));
                    addStepper(rL, 90, ACT_TMVS_EXP_CLOUD_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"  Сила Motion Blur" : L"  Motion Blur Amount", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    swprintf_s(buf, L"%.1f", tm.motionBlur);
                    addStepper(rR, 90, ACT_TMVS_EXP_MB_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Глубина резк. (DoF)" : L"[EXP] Depth of Field", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    addToggleBtn(rL, ACT_TMVS_EXP_DOF, 0, cfg.tmvsExpDof, &kTipTmvsExpWarn);
                    RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Блики линз (Flare)" : L"[EXP] Lens Flare", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    addToggleBtn(rR, ACT_TMVS_EXP_LENS_FLARE, 0, cfg.tmvsExpLensFlare, &kTipTmvsExpWarn);
                    y += dy;
                }
                if (cfg.tmvsExpDof || cfg.tmvsExpLensFlare) {
                    RECT rL = addRowBox(y, rowH, ru ? L"  Сила DoF" : L"  DoF Strength", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.depthOfField * 100.0f)));
                    addStepper(rL, 90, ACT_TMVS_EXP_DOF_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"  Сила Lens Flare" : L"  Lens Flare Amount", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    swprintf_s(buf, L"%.2f", tm.lensFlare);
                    addStepper(rR, 90, ACT_TMVS_EXP_FLARE_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    y += dy;
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Хром. аберрация" : L"[EXP] Chromatic Aberr.", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    addToggleBtn(rL, ACT_TMVS_EXP_CA, 0, cfg.tmvsExpChromaticAberration, &kTipTmvsExpWarn);
                    RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Виньетка и зерно" : L"[EXP] Vignette & Grain", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    addToggleBtn(rR, ACT_TMVS_EXP_VIG_GRAIN, 0, cfg.tmvsExpVignetteGrain, &kTipTmvsExpWarn);
                    y += dy;
                }
                if (cfg.tmvsExpChromaticAberration || cfg.tmvsExpVignetteGrain) {
                    RECT rL = addRowBox(y, rowH, ru ? L"  Хром. аберрация" : L"  CA Amount", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 0);
                    swprintf_s(buf, L"%.2f", tm.chromaticAberration);
                    addStepper(rL, 90, ACT_TMVS_EXP_CA_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"  Виньетка / Зерно" : L"  Vignette", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(tm.vignette * 100.0f)));
                    addStepper(rR, 90, ACT_TMVS_EXP_VIG_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                    y += dy;
                    if (cfg.tmvsExpVignetteGrain) {
                        RECT rG = addRowBox(y, rowH, ru ? L"  Плёночное зерно (Film Grain)" : L"  Film Grain Strength", 186, &kTipTmvsExpWarn, RGB(255, 224, 152), true);
                        swprintf_s(buf, L"%.2f", tm.filmGrain);
                        addStepper(rG, 90, ACT_TMVS_EXP_GRAIN_STR, buf, &kTipTmvsExpWarn, -1, 1, false, 34);
                        y += dy;
                    }
                }
                {
                    RECT rL = addRowBox(y, rowH, ru ? L"[EXP] Твики движка (память)" : L"[EXP] Engine Tweaks", 110, &kTipTmvsTweaks, RGB(255, 224, 152), false, 0);
                    addToggleBtn(rL, ACT_TMVS_EXP_TWEAKS, 0, cfg.tmvsExpEngineTweaks, &kTipTmvsTweaks);
                    RECT rR = addRowBox(y, rowH, ru ? L"[EXP] Отладка буферов" : L"[EXP] Buffer Debug View", 110, &kTipTmvsExpWarn, RGB(255, 224, 152), false, 1);
                    addToggleBtn(rR, ACT_TMVS_EXP_DEBUG_TOGGLE, 0, cfg.tmvsExpDebugView, &kTipTmvsExpWarn);
                    y += dy;
                }
                if (cfg.tmvsExpEngineTweaks) {
                    RECT rL = addRowBox(y, rowH, ru ? L"  Дальность отсечения" : L"  View Distance", 190, &kTipTmvsTweaks, RGB(255, 224, 152), false, 0);
                    addStepper(rL, 94, ACT_TMVS_EXP_VIEW_DIST, GetTmvsViewDistLoc(tm.viewDistance, ru), &kTipTmvsTweaks, -1, 1, true, 34);
                    RECT rR = addRowBox(y, rowH, ru ? L"  Детальность блоков" : L"  Block Detail", 190, &kTipTmvsTweaks, RGB(255, 224, 152), false, 1);
                    addStepper(rR, 94, ACT_TMVS_EXP_BLOCK_DETAIL, GetTmvsBlockDetailLoc(tm.blockDetail, ru), &kTipTmvsTweaks, -1, 1, true, 34);
                    y += dy;
                }
                if (cfg.tmvsExpDebugView) {
                    RECT rD = addRowBox(y, rowH, ru ? L"  Режим отладки (Debug Buffer)" : L"  Debug Buffer Mode", 260, &kTipTmvsExpWarn, RGB(255, 224, 152), true);
                    addStepper(rD, 164, ACT_TMVS_EXP_DEBUG_VIEW, GetTmvsDebugViewLoc(tm.debugView, ru), &kTipTmvsExpWarn, -1, 1, true, 34);
                    y += dy;
                }
                addBtnStyled({ 268, y + 2, 1152, y + 40 }, ACT_TMVS_RESET_EXP, 0,
                             ru ? L"Сбросить все [EXP] эффекты TMVS и RTX к безопасным (ВЫКЛ)" : L"Reset All [EXP] TMVS & RTX Effects to Safe Defaults (OFF)",
                             false, BTN_AMBER);
                y += 48;
            } else {
                addUnlockAllBanner(y,
                    L"Рискованные [EXP] эффекты (капли, SSR, облака, DoF, Motion Blur) скрыты в базовом режиме.",
                    L"Risky [EXP] effects (drops, SSR, clouds, DoF, Motion Blur) are hidden in Simple mode.",
                    &kTipSimpleMode);
            }
        }
        trackBottom(y);
    } else if (curPage == PAGE_GEN_EDITORS) {
        addSection(y, L"VR-РЕЖИМ В РЕДАКТОРАХ", L"EDITOR VR INTEGRATION");
        const int rowH = 40, dy = 46;
        static const UiTip kTipEdVr{ L"Включить VR в редакторах карт и авто", L"Enable VR in Map & Car Editors",
            L"Включает свободный полёт, 3D-лазер строительства, масштаб двумя руками и VR-панель в покраске авто.",
            L"Enables free 3D building/picking laser, two-hand Grip track scaling and VR painter orbit." };
        static const UiTip kTipEdUi{ L"Интерфейс редактора (На руке / Пульт / Экран)", L"Editor Panel Layout Mode",
            L"Выберите, где находится панель палитры в редакторах: на левой руке, наклонным пультом или во весь обзор.",
            L"Choose where the editor palette attaches: Left Wrist, tilted Desk Console or Full Overlay." };
        {
            RECT rL = addRowBox(y, rowH, ru ? L"VR-режим в редакторах" : L"Enable VR in Editors", 110, &kTipEdVr, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_EDITOR_VR, 0, cfg.enableEditorVR, &kTipEdVr);
            RECT rR = addRowBox(y, rowH, ru ? L"Подсказки кнопок VR" : L"Controller Cheat-Sheet", 110, nullptr, RGB(234, 242, 250), false, 1);
            addToggleBtn(rR, ACT_TOGGLE_EDITOR_HINTS, 0, cfg.showEditorHints);
            y += dy;
        }
        if (cfg.enableEditorVR) {
            {
                RECT r = addRowBox(y, rowH, ru ? L"Интерфейс редактора карт (Map Editor)" : L"Map Editor UI Mode", 308, &kTipEdUi, RGB(234, 242, 250), true);
                addStepper(r, 208, ACT_EDITOR_UI_MODE, GetEditorUiModeLoc(cfg.editorUiMode, ru), &kTipEdUi, -1, 1, true);
                y += dy;
            }
            {
                RECT r = addRowBox(y, rowH, ru ? L"Интерфейс покраски авто (Car Painter)" : L"Car Painter UI Mode", 308, &kTipEdUi, RGB(234, 242, 250), true);
                addStepper(r, 208, ACT_PAINTER_UI_MODE, GetEditorUiModeLoc(cfg.painterUiMode, ru), &kTipEdUi, -1, 1, true);
                y += dy;
            }
            {
                RECT r = addRowBox(y, rowH, ru ? L"Масштаб мира карты (Map Editor)" : L"Map Editor World Scale", 210, nullptr, RGB(234, 242, 250), true);
                swprintf_s(buf, L"%.2fx", cfg.editorMapWorldScale);
                addStepper(r, 110, ACT_MAP_SCALE_STEP, buf);
                y += dy;
            }
        } else {
            addInfoBanner(y, 44, RGB(18, 28, 42), RGB(44, 68, 98),
                          ru ? L"VR-режим в редакторах отключён. Включите его выше, чтобы настроить палитры и масштаб карты."
                             : L"Editor VR is disabled. Turn it ON above to configure VR palettes and map scale.",
                          RGB(165, 202, 232));
        }

        addSection(y, L"ПАМЯТКА УПРАВЛЕНИЯ В РЕДАКТОРАХ VR", L"VR EDITOR CONTROLS REFERENCE");
        addInfoBanner(y, 96, RGB(16, 28, 44), RGB(46, 98, 146),
                      ru ? L"Редактор карт: Правый курок — поставить блок, Левый — удалить, B — тест-драйв и выход, 2 Grip — масштаб/поворот карты."
                         : L"Map Editor: Right Trigger places block, Left deletes, B toggles Test Drive cleanly, two Grips pinch-scale & rotate track.",
                      RGB(162, 224, 255),
                      ru ? L"Покраска авто: режим 'Палитра на руке' или 'Пульт' отвязывает интерфейс и даёт крутить машину стиками в 3D."
                         : L"Car Painter: 'Wrist Palette' / 'Desk Console' keeps the palette compact while thumbsticks orbit your car freely.",
                      RGB(152, 226, 198));
        trackBottom(y);
    } else if (curPage == PAGE_GEN_CONTROLLERS) {
        {
            int detProf = VR_CTRL_PROF_OCULUS_TOUCH;
            char sysName[256] = {};
            char xrPath[128] = {};
            const int effProf = OpenXRManager::Get().GetEffectiveControllerProfile(
                detProf, sysName, sizeof(sysName), xrPath, sizeof(xrPath));
            const wchar_t* effW = GetCtrlProfileLoc(effProf, ru);
            const wchar_t* detW = GetCtrlProfileLoc(detProf, ru);
            const char* rawHint = (xrPath[0] != '\0') ? xrPath : (sysName[0] != '\0' ? sysName : "N/A");
            std::wstring rawW(rawHint, rawHint + strlen(rawHint));
            swprintf_s(buf,
                       ru ? L"Активный профиль: %ls   |   Авто OpenXR: %ls (%ls)"
                          : L"Active Profile: %ls   |   Auto OpenXR: %ls (%ls)",
                       effW, detW, rawW.c_str());
            DrawBox(m_dibDC, { 268, y, 1152, y + 34 }, RGB(20, 42, 64), RGB(54, 130, 184), 7);
            DrawStr(m_dibDC, m_fontSmall, { 280, y, 1140, y + 34 }, buf, RGB(155, 224, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
            y += 42;
        }

        addSection(y, L"КОНТРОЛЛЕРЫ И МОДЕЛИ OPENXR", L"CONTROLLERS & OPENXR PROFILE");
        const int rowH = 38, dy = 43;
        {
            RECT r = addRowBox(y, rowH, ru ? L"Профиль контроллеров (OpenXR)" : L"Controller Profile (OpenXR)", 320, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 224, ACT_CTRL_PROFILE_STEP, GetCtrlProfileLoc(cfg.controllerProfile, ru), nullptr, -1, 1, true);
            y += dy;
        }
        {
            RECT rL = addRowBox(y, rowH, ru ? L"VR-контроллеры (UI и ввод)" : L"Enable VR Controllers", 110, nullptr, RGB(234, 242, 250), false, 0);
            addToggleBtn(rL, ACT_TOGGLE_CONTROLLERS, 0, cfg.enableControllers);
            RECT rR = addRowBox(y, rowH, ru ? L"Мёртвая зона стика" : L"Stick Deadzone", 186, nullptr, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%.2f", cfg.stickDeadzone);
            addStepper(rR, 90, ACT_DEADZONE_STEP, buf, nullptr, -1, 1, false, 34);
            y += dy;
        }
        {
            static const UiTip kTipSteerCurve{ L"Нелинейность руля", L"Steer Curve",
                L"Степень кривой отклика левого стика (1.00 = линейно, выше = точнее в центре).",
                L"Left thumbstick steering response exponent (1.00 = linear, higher = finer center control)." };
            static const UiTip kTipSteerCap{ L"Лимит руля (Action Key)", L"Steer Limit (Action Key)",
                L"Ограничивает максимальный угол поворота стика (как Action Keys в Trackmania).",
                L"Caps maximum thumbstick steering angle (Action Key style)." };
            RECT rL = addRowBox(y, rowH, ru ? L"Нелинейность руля" : L"Steer Curve", 186, &kTipSteerCurve, RGB(234, 242, 250), false, 0);
            swprintf_s(buf, L"%.2f", cfg.steerNonLinearity);
            addStepper(rL, 90, ACT_STEER_NONLIN_STEP, buf, &kTipSteerCurve, -1, 1, false, 34);
            RECT rR = addRowBox(y, rowH, ru ? L"Лимит руля (Action Key)" : L"Steer Limit (Action Key)", 186, &kTipSteerCap, RGB(234, 242, 250), false, 1);
            swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(cfg.steerCap * 100.0f)));
            addStepper(rR, 90, ACT_STEER_CAP_STEP, buf, &kTipSteerCap, -1, 1, false, 34);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Отображать 3D-модели контроллеров в меню и интерфейсе" : L"Show 3D Controller Models in Menu & UI", 110, nullptr, RGB(234, 242, 250), true);
            addToggleBtn(r, ACT_TOGGLE_CTRL_MENU_SHOW, 0, cfg.showControllersInMenu);
            y += dy + 2;
        }

        addSection(y, L"БЫСТРЫЕ КНОПКИ МОДА НА КОНТРОЛЛЕРАХ", L"GLOBAL VR CONTROLLER SHORTCUTS");
        static const UiTip kTipMenuCombo{ L"Как открывать меню VR с контроллеров", L"VR Controller Menu Toggle",
            L"По умолчанию: короткий тап [A] нажимает [A] в игре, а удержание [A] (0.35с) открывает/закрывает меню.",
            L"By default, tapping [A] presses in-game [A], while holding [A] opens/closes this VR Settings menu." };
        {
            RECT r = addRowBox(y, rowH, ru ? L"Открытие / закрытие меню VR" : L"Toggle VR Menu", 356, &kTipMenuCombo, RGB(234, 242, 250), true);
            addStepper(r, 260, ACT_MENU_COMBO_STEP, GetMenuComboLoc(cfg.menuCtrlCombo, ru), &kTipMenuCombo, -1, 1, true);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Шорткат: Рецентрировать VR" : L"Shortcut: Recenter VR", 300, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 200, ACT_CTRL_RECENTER_STEP, GetCtrlBtnLoc(cfg.ctrlBindRecenter, ru), nullptr, -1, 1, true);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Шорткат: Следующий пресет камеры" : L"Shortcut: Next Camera Preset", 300, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 200, ACT_CTRL_PRESET_STEP, GetCtrlBtnLoc(cfg.ctrlBindPreset, ru), nullptr, -1, 1, true);
            y += dy;
        }
        {
            RECT r = addRowBox(y, rowH, ru ? L"Шорткат: Салон <-> Стандарт. камера" : L"Shortcut: Cockpit <-> Default Cam", 300, nullptr, RGB(234, 242, 250), true);
            addStepper(r, 200, ACT_CTRL_HAND_STEP, GetCtrlBtnLoc(cfg.ctrlBindHandedness, ru), nullptr, -1, 1, true);
            y += dy + 4;
        }
        addBtnStyled({ 268, y, 1152, y + 40 }, ACT_RESET_CONTROLLER_BINDS, 0,
                     ru ? L"Сбросить настройки контроллеров по умолчанию" : L"Reset Controller Settings to Defaults",
                     false, BTN_DEFAULT);
        y += 48;
        trackBottom(y);
    } else {
        // PAGE_GEN_KEYBINDS
        static const UiTip kTipBindKey{ L"Переназначение клавиши", L"Rebind Keyboard Shortcut",
            L"Нажмите на кнопку и выберите любую клавишу/комбинацию. Esc отменяет, Del или Backspace очищает бинд.",
            L"Click and press any key or Ctrl/Alt/Shift combo. Esc cancels; Del/Bksp clears." };
        for (int i = 0; i < HK_COUNT; ++i) {
            const int col = (i < 9) ? 0 : 1;
            const int row = (i < 9) ? i : (i - 9);
            const int x0 = (col == 0) ? 268 : 717;
            const int x1 = (col == 0) ? 703 : 1152;
            const int y0 = y + row * 46;
            const int y1 = y0 + 38;

            DrawBox(m_dibDC, { x0, y0, x1, y1 }, RGB(21, 31, 45), RGB(35, 51, 73), 7);
            pushWidget({ x0, y0, x1, y1 }, ACT_NONE, 0, false, &kTipBindKey);
            DrawStr(m_dibDC, m_fontRow, { x0 + 12, y0, x1 - 166, y1 },
                    GetHotkeyLabelLoc(i, ru), RGB(234, 242, 250), DT_SINGLELINE | DT_LEFT | DT_VCENTER);

            RECT btnRc{ x1 - 160, y0 + 4, x1 - 8, y1 - 4 };
            const bool isCap = (capAct == i);
            wchar_t keyLbl[64] = {};
            if (isCap) {
                wcscpy_s(keyLbl, ru ? L"Нажмите..." : L"Press key...");
            } else {
                FormatKeyBindW(cfg.keybinds[i], keyLbl, sizeof(keyLbl) / sizeof(keyLbl[0]));
            }
            const int id = pushWidget(btnRc, ACT_START_BIND, i, true, &kTipBindKey);
            const bool hov = (id != -1 && id == m_hoverWidgetId);
            COLORREF bFill = isCap ? RGB(175, 108, 22) : (hov ? RGB(44, 72, 108) : RGB(28, 44, 66));
            COLORREF bEdge = isCap ? RGB(255, 210, 90) : (hov ? RGB(120, 220, 255) : RGB(62, 92, 128));
            DrawBox(m_dibDC, btnRc, bFill, bEdge, 6);
            DrawStr(m_dibDC, m_fontSmall, btnRc, keyLbl,
                    isCap ? RGB(255, 250, 220) : RGB(220, 242, 255),
                    DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
        const int btnY = y + 9 * 46 + 4;
        addBtnStyled({ 268, btnY, 703, btnY + 42 }, ACT_PRESET_COMPACT_KEYS, 0,
                     ru ? L"Предустановка 60%/80% (Alt + Стрелки / W,S,R)" : L"60%/80% Compact Preset (Alt + Arrows / W,S,R)",
                     false, BTN_ACCENT);
        addBtnStyled({ 717, btnY, 1152, btnY + 42 }, ACT_RESET_DEFAULT_KEYS, 0,
                     ru ? L"Сбросить все бинды (F5–F12 + Numpad)" : L"Reset Default Keys (F5–F12 + Numpad)",
                     false, BTN_DEFAULT);
        trackBottom(btnY + 50);
    }

    RestoreDC(m_dibDC, savedDc);
    clipToView = false;

    // Compute scroll limits & snap cleanly if collapse reduced page height
    const int contentH = maxAbsBottom - kViewTop;
    const int newMaxScroll = (std::max)(0, contentH - kViewH + 8);
    m_maxScrollY = newMaxScroll;
    bool needReflow = false;
    if (m_scrollY > m_maxScrollY) {
        m_scrollY = m_maxScrollY;
        needReflow = true;
    }

    // =========================================================================
    // 5. VERTICAL SCROLLBAR (when page taller than viewport)
    // =========================================================================
    if (m_maxScrollY > 0) {
        static const UiTip kTipScroll{ L"Прокрутка списка настроек", L"Scroll Settings Page",
            L"Используйте стрелки, колесо мыши или правый стик в VR, чтобы прокрутить страницу.",
            L"Use arrows, mouse wheel or Right Thumbstick up/down in VR to scroll the list." };
        RECT rUp{ kScrollX0, kViewTop + 2, kScrollX1, kViewTop + 26 };
        RECT rDn{ kScrollX0, kViewBot - 26, kScrollX1, kViewBot - 2 };
        addBtnStyled(rUp, ACT_SCROLL_STEP, -140, L"\x25B2", false, BTN_DEFAULT, &kTipScroll);
        addBtnStyled(rDn, ACT_SCROLL_STEP,  140, L"\x25BC", false, BTN_DEFAULT, &kTipScroll);

        const int trTop = rUp.bottom + 4;
        const int trBot = rDn.top - 4;
        const int trH   = (std::max)(24, trBot - trTop);
        DrawBox(m_dibDC, { kScrollX0 + 3, trTop, kScrollX1 - 3, trBot }, RGB(16, 23, 34), RGB(34, 52, 76), 5);

        const float fracVis = std::clamp(static_cast<float>(kViewH) / static_cast<float>(contentH + 8), 0.16f, 0.90f);
        const int thumbH = (std::max)(28, static_cast<int>(std::lround(fracVis * static_cast<float>(trH))));
        const int maxThumbTravel = (std::max)(1, trH - thumbH);
        const float scrollFrac = static_cast<float>(m_scrollY) / static_cast<float>((std::max)(1, m_maxScrollY));
        const int thumbY0 = trTop + static_cast<int>(std::lround(scrollFrac * static_cast<float>(maxThumbTravel)));
        const int thumbY1 = (std::min)(trBot, thumbY0 + thumbH);

        if (thumbY0 > trTop + 2) {
            pushWidget({ kScrollX0, trTop, kScrollX1, thumbY0 }, ACT_SCROLL_STEP, -280, true, &kTipScroll);
        }
        if (thumbY1 < trBot - 2) {
            pushWidget({ kScrollX0, thumbY1, kScrollX1, trBot }, ACT_SCROLL_STEP, +280, true, &kTipScroll);
        }
        DrawBox(m_dibDC, { kScrollX0 + 3, thumbY0, kScrollX1 - 3, thumbY1 }, RGB(58, 152, 212), RGB(114, 218, 255), 6);
    }

    // =========================================================================
    // 6. 2-LINE INTERACTIVE HELP & STATUS FOOTER (x=16..1184, y=690..750)
    // =========================================================================
    const ULONGLONG now = GetTickCount64();
    const bool showToast = (!m_statusMsg.empty() && (now - m_statusMsgMs) < 2400);

    const Widget* tipWidget = nullptr;
    if (m_hoverTipWidgetId != -1) {
        for (const auto& w : m_widgets) {
            if (w.id == m_hoverTipWidgetId && (w.tipRu || w.tipEn)) {
                tipWidget = &w;
                break;
            }
        }
    }

    RECT rFoot{ 16, 690, static_cast<LONG>(kWidth - 16), 750 };
    if (capAct >= 0) {
        DrawBox(m_dibDC, rFoot, RGB(44, 32, 16), RGB(236, 178, 66), 9);
        DrawStr(m_dibDC, m_fontTab, { 30, 694, 1170, 720 },
                m_statusMsg.c_str(), RGB(255, 224, 128), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawStr(m_dibDC, m_fontSmall, { 30, 720, 1170, 746 },
                ru ? L"Ожидание нажатия клавиши... Esc — отменить назначение, Del / Backspace — очистить бинд."
                   : L"Waiting for key press... Press Esc to cancel, Del or Backspace to unbind.",
                RGB(224, 200, 148), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    } else if (showToast) {
        DrawBox(m_dibDC, rFoot, RGB(14, 42, 34), RGB(52, 198, 144), 9);
        DrawStr(m_dibDC, m_fontTab, { 30, 694, 1170, 720 },
                m_statusMsg.c_str(), RGB(135, 252, 198), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        const wchar_t* secLine = (tipWidget && (ru ? tipWidget->tipRu : tipWidget->tipEn))
            ? (ru ? tipWidget->tipRu : tipWidget->tipEn)
            : (ru ? L"Сохранено в Documents\\Maniaplanet\\tm2_vr.ini  •  Наведите на любую настройку для справки."
                  : L"Saved to Documents\\Maniaplanet\\tm2_vr.ini  •  Hover any option for live description.");
        DrawStr(m_dibDC, m_fontSmall, { 30, 720, 1170, 746 },
                secLine, RGB(178, 228, 208), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    } else if (tipWidget) {
        DrawBox(m_dibDC, rFoot, RGB(16, 30, 48), RGB(62, 148, 206), 9);
        const wchar_t* tTitle = ru ? (tipWidget->tipTitleRu ? tipWidget->tipTitleRu : L"Справка по параметру")
                                   : (tipWidget->tipTitleEn ? tipWidget->tipTitleEn : L"Setting Description");
        const wchar_t* tBody  = ru ? (tipWidget->tipRu ? tipWidget->tipRu : L"")
                                   : (tipWidget->tipEn ? tipWidget->tipEn : L"");
        DrawStr(m_dibDC, m_fontTab, { 30, 694, 1170, 720 },
                tTitle, RGB(130, 228, 255), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawStr(m_dibDC, m_fontSmall, { 30, 720, 1170, 746 },
                tBody, RGB(212, 232, 250), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    } else {
        DrawBox(m_dibDC, rFoot, RGB(14, 21, 32), RGB(34, 50, 74), 9);
        wchar_t toggleKeyW[64] = {};
        FormatKeyBindW(cfg.keybinds[HK_TOGGLE_MENU], toggleKeyW, _countof(toggleKeyW));
        wchar_t line1[192] = {};
        swprintf_s(line1,
                   ru ? L"Меню: [%ls] / %ls   •   Скролл: Колесо мыши или правый стик в VR   •   Наведите на любой пункт для подсказки"
                      : L"Menu: [%ls] / %ls   •   Scroll: Mouse Wheel or Right Thumbstick in VR   •   Hover any setting for details",
                   toggleKeyW, GetMenuComboLoc(cfg.menuCtrlCombo, ru));
        DrawStr(m_dibDC, m_fontSmall, { 30, 694, 1170, 720 },
                line1, RGB(166, 204, 236), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
        DrawStr(m_dibDC, m_fontSmall, { 30, 720, 1170, 746 },
                ru ? L"Esc — закрыть меню   •   Все изменения сохраняются автоматически в Documents\\Maniaplanet\\tm2_vr.ini"
                   : L"Esc: close menu   •   All changes auto-save immediately to Documents\\Maniaplanet\\tm2_vr.ini",
                RGB(134, 168, 202), DT_SINGLELINE | DT_LEFT | DT_VCENTER);
    }

    GdiFlush();

    // Fix up alpha + rounded card AA + premultiplied RGB
    uint32_t* px = static_cast<uint32_t*>(m_dibPixels);
    constexpr float kRad = 18.0f;
    constexpr float kHalfW = 0.5f * static_cast<float>(kWidth) - kRad;
    constexpr float kHalfH = 0.5f * static_cast<float>(kHeight) - kRad;
    constexpr float kCenterX = 0.5f * static_cast<float>(kWidth);
    constexpr float kCenterY = 0.5f * static_cast<float>(kHeight);

    for (uint32_t yy = 0; yy < kHeight; ++yy) {
        const float dy = std::fabs((static_cast<float>(yy) + 0.5f) - kCenterY) - kHalfH;
        const bool midY = (dy <= 0.0f);
        uint32_t* row = px + static_cast<size_t>(yy) * kWidth;
        for (uint32_t xx = 0; xx < kWidth; ++xx) {
            uint32_t cov = 255u;
            const float dx = std::fabs((static_cast<float>(xx) + 0.5f) - kCenterX) - kHalfW;
            if (!midY || dx > 0.0f) {
                const float ox = (dx > 0.0f) ? dx : 0.0f;
                const float oy = (dy > 0.0f) ? dy : 0.0f;
                const float dist = std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(dx, dy), 0.0f) - kRad;
                const float fCov = std::clamp(0.5f - dist, 0.0f, 1.0f);
                cov = static_cast<uint32_t>(fCov * 255.0f + 0.5f);
            }
            if (cov == 0u) {
                row[xx] = 0u;
                continue;
            }
            const uint32_t c = row[xx];
            const uint32_t r = (c >> 16) & 0xFFu;
            const uint32_t g = (c >> 8) & 0xFFu;
            const uint32_t b = c & 0xFFu;
            const uint32_t a = (cov * 244u + 127u) / 255u;
            const uint32_t pr = (r * a + 127u) / 255u;
            const uint32_t pg = (g * a + 127u) / 255u;
            const uint32_t pb = (b * a + 127u) / 255u;
            row[xx] = (a << 24) | (pr << 16) | (pg << 8) | pb;
        }
    }

    m_context->UpdateSubresource(m_tex, 0, nullptr, m_dibPixels, kWidth * 4u, 0);
    m_dirty.store(needReflow, std::memory_order_release);
}

void VRSettingsUI::BlitToRTV(ID3D11RenderTargetView* rtv, uint32_t vpX, uint32_t vpY, uint32_t vpW, uint32_t vpH,
                             bool targetIsSrgb, bool clearTargetBeforeDraw, float ptrU, float ptrV, bool ptrVisible) {
    if (!m_context || !rtv || !m_vs || !m_ps || !m_tex || vpW == 0 || vpH == 0) return;

    const ULONGLONG now = GetTickCount64();
    if (!m_statusMsg.empty() && m_capturingAction.load(std::memory_order_acquire) < 0 &&
        (now - m_statusMsgMs) >= 2400) {
        m_statusMsg.clear();
        m_dirty.store(true, std::memory_order_release);
    }
    if (m_dirty.load(std::memory_order_acquire)) {
        RebuildCanvasAndUploadLocked();
    }

    SettingsStateBackup guard(m_context);

    if (clearTargetBeforeDraw) {
        const float clr[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        m_context->ClearRenderTargetView(rtv, clr);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(m_context->Map(m_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        auto* p = static_cast<SettingsCBData*>(mapped.pData);
        p->cursorU = ptrU;
        p->cursorV = ptrV;
        p->cursorVisible = ptrVisible ? 1.0f : 0.0f;
        p->pad0 = 0.0f;
        p->texW = static_cast<float>(kWidth);
        p->texH = static_cast<float>(kHeight);
        p->isSrgbTarget = targetIsSrgb ? 1.0f : 0.0f;
        p->pad1 = 0.0f;
        m_context->Unmap(m_cb, 0);
    }

    m_context->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(vpX);
    vp.TopLeftY = static_cast<float>(vpY);
    vp.Width = static_cast<float>(vpW);
    vp.Height = static_cast<float>(vpH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_rs);

    const float bf[4] = { 0, 0, 0, 0 };
    D3D11Hook::CallOriginalOMSetBlendState(
        m_context, clearTargetBeforeDraw ? m_blendReplace : m_blendAlpha, bf, 0xFFFFFFFFu);
    m_context->OMSetDepthStencilState(m_dss, 0);

    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_context->VSSetShader(m_vs, nullptr, 0);
    m_context->PSSetShader(m_ps, nullptr, 0);
    m_context->GSSetShader(nullptr, nullptr, 0);
    m_context->HSSetShader(nullptr, nullptr, 0);
    m_context->DSSetShader(nullptr, nullptr, 0);

    ID3D11ShaderResourceView* srv = targetIsSrgb ? m_srvSrgb : m_srvUnorm;
    m_context->PSSetShaderResources(0, 1, &srv);
    m_context->PSSetSamplers(0, 1, &m_sampler);
    m_context->PSSetConstantBuffers(0, 1, &m_cb);

    m_context->Draw(3, 0);
}

bool VRSettingsUI::RenderToRTV(ID3D11RenderTargetView* targetRTV, uint32_t targetW, uint32_t targetH, bool targetIsSrgb) {
    if (!m_open.load(std::memory_order_acquire) || !targetRTV || targetW == 0 || targetH == 0) return false;
    std::lock_guard<std::mutex> lock(m_uiMutex);
    if (!m_open.load(std::memory_order_acquire) || !m_device || !m_context) return false;

    const bool ptrVis = m_vrPtrValid || m_mousePtrValid;
    const float ptrU = m_vrPtrValid ? m_vrPtrU : m_mousePtrU;
    const float ptrV = m_vrPtrValid ? m_vrPtrV : m_mousePtrV;
    BlitToRTV(targetRTV, 0, 0, targetW, targetH, targetIsSrgb, true, ptrU, ptrV, ptrVis);
    return true;
}

void VRSettingsUI::UpdateDesktopOverlayRect(uint32_t bbW, uint32_t bbH) {
    if (bbW == 0 || bbH == 0) return;
    const float panelAspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    const float bbAspect = static_cast<float>(bbW) / static_cast<float>(bbH);
    float normH = 0.80f;
    float normW = normH * panelAspect / bbAspect;
    if (normW > 0.92f) {
        normW = 0.92f;
        normH = normW * bbAspect / panelAspect;
    }
    m_deskRectW = normW;
    m_deskRectH = normH;
    m_deskRectL = 0.5f * (1.0f - normW);
    m_deskRectT = 0.5f * (1.0f - normH);
}

void VRSettingsUI::RenderToBackBuffer(ID3D11Texture2D* backBuffer) {
    if (!m_open.load(std::memory_order_acquire) || !backBuffer) return;
    std::lock_guard<std::mutex> lock(m_uiMutex);
    if (!m_open.load(std::memory_order_acquire) || !m_device || !m_context) return;

    D3D11_TEXTURE2D_DESC bbDesc{};
    backBuffer->GetDesc(&bbDesc);
    if (bbDesc.Width < 64 || bbDesc.Height < 64) return;

    UpdateDesktopOverlayRect(bbDesc.Width, bbDesc.Height);

    ID3D11RenderTargetView* bbRTV = nullptr;
    HRESULT hr = S_OK;
    if (IsTypelessFormat(bbDesc.Format)) {
        D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
        rtvd.Format = ResolveTypedRtvFormat(bbDesc.Format);
        rtvd.ViewDimension = (bbDesc.SampleDesc.Count > 1)
            ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        hr = m_device->CreateRenderTargetView(backBuffer, &rtvd, &bbRTV);
    } else {
        hr = m_device->CreateRenderTargetView(backBuffer, nullptr, &bbRTV);
    }
    if (FAILED(hr) || !bbRTV) return;

    D3D11_RENDER_TARGET_VIEW_DESC effRtvDesc{};
    bbRTV->GetDesc(&effRtvDesc);
    const bool isSrgb = IsSrgbFormat(effRtvDesc.Format);

    const uint32_t vpX = static_cast<uint32_t>(std::lround(m_deskRectL * static_cast<float>(bbDesc.Width)));
    const uint32_t vpY = static_cast<uint32_t>(std::lround(m_deskRectT * static_cast<float>(bbDesc.Height)));
    const uint32_t vpW = (std::max)(64u, static_cast<uint32_t>(std::lround(m_deskRectW * static_cast<float>(bbDesc.Width))));
    const uint32_t vpH = (std::max)(64u, static_cast<uint32_t>(std::lround(m_deskRectH * static_cast<float>(bbDesc.Height))));

    // Track physical desktop mouse cursor movement without fighting VR laser hover
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::mutex> hlock(m_hwndMutex);
        hwnd = m_attachedHwnd;
    }
    if (hwnd && IsWindow(hwnd) && !m_vrPtrValid) {
        POINT screenPt{};
        if (GetCursorPos(&screenPt)) {
            if (!m_hasDeskCursorPt) {
                m_lastDeskCursorPt = screenPt;
                m_hasDeskCursorPt = true;
            } else if (screenPt.x != m_lastDeskCursorPt.x || screenPt.y != m_lastDeskCursorPt.y || !OpenXRManager::Get().IsInitialized()) {
                m_lastDeskCursorPt = screenPt;
                POINT pt = screenPt;
                if (ScreenToClient(hwnd, &pt)) {
                    float u = 0.5f, v = 0.5f;
                    bool inside = false;
                    if (ClientPointToPanelUV(hwnd, pt.x, pt.y, u, v, inside) && inside) {
                        m_mousePtrValid = true;
                        m_mousePtrU = u;
                        m_mousePtrV = v;
                        const int px = std::clamp(static_cast<int>(u * kWidth), 0, static_cast<int>(kWidth - 1));
                        const int py = std::clamp(static_cast<int>(v * kHeight), 0, static_cast<int>(kHeight - 1));
                        const int hid = HitTestLocked(px, py);
                        const int tid = HitTestTipLocked(px, py);
                        if (hid != m_hoverWidgetId || tid != m_hoverTipWidgetId) {
                            m_hoverWidgetId = hid;
                            m_hoverTipWidgetId = tid;
                            m_dirty.store(true, std::memory_order_release);
                        }
                    } else {
                        m_mousePtrValid = false;
                        if (m_hoverWidgetId != -1 || m_hoverTipWidgetId != -1) {
                            m_hoverWidgetId = -1;
                            m_hoverTipWidgetId = -1;
                            m_dirty.store(true, std::memory_order_release);
                        }
                    }
                }
            }
        }
    }

    const bool ptrVis = m_mousePtrValid || m_vrPtrValid;
    const float ptrU = m_vrPtrValid ? m_vrPtrU : m_mousePtrU;
    const float ptrV = m_vrPtrValid ? m_vrPtrV : m_mousePtrV;
    BlitToRTV(bbRTV, vpX, vpY, vpW, vpH, isSrgb, false, ptrU, ptrV, ptrVis);

    bbRTV->Release();
}

void VRSettingsUI::TickFlatMode(IDXGISwapChain* swapChain, ID3D11Texture2D* backBuffer) {
    if (!swapChain || !backBuffer) return;

    DXGI_SWAP_CHAIN_DESC sd{};
    if (SUCCEEDED(swapChain->GetDesc(&sd)) && sd.OutputWindow) {
        AttachWindow(sd.OutputWindow);
    }

    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId()) {
        if (IsCapturingKey() || WasKeyCaptureJustFinished()) {
            KeyBind kb{};
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                kb = GetVRConfig().keybinds[HK_TOGGLE_MENU];
            }
            const bool down = (kb.vk > 0) && ((GetAsyncKeyState(kb.vk) & 0x8000) != 0) &&
                              (ReadCurrentMods() == kb.mods);
            m_prevFlatMenuKeyDown = down;
        } else {
            KeyBind kb{};
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                kb = GetVRConfig().keybinds[HK_TOGGLE_MENU];
            }
            const bool down = (kb.vk > 0) && ((GetAsyncKeyState(kb.vk) & 0x8000) != 0) &&
                              (ReadCurrentMods() == kb.mods);
            if (down && !m_prevFlatMenuKeyDown) {
                ToggleOpen();
            }
            m_prevFlatMenuKeyDown = down;
        }
    } else {
        m_prevFlatMenuKeyDown = false;
    }

    if (!IsOpen()) return;
    if (IsCapturingKey()) {
        PollKeyCaptureFallback();
    }

    ID3D11Device* dev = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) {
            Initialize(dev, ctx);
            ctx->Release();
        }
        dev->Release();
    }

    RenderToBackBuffer(backBuffer);
}

bool VRSettingsUI::UpdateVRPointer(bool hitValid, float u, float v, bool triggerDown,
                                   bool& outHapticClick, bool& outHapticHover,
                                   float scrollStickY) {
    outHapticClick = false;
    outHapticHover = false;

    bool needRecenter = false;
    int startReposMode = 0;
    bool openAfter = true;
    {
        std::lock_guard<std::mutex> lock(m_uiMutex);
        if (!m_open.load(std::memory_order_acquire)) {
            m_prevVrTrig = false;
            m_vrPtrValid = false;
            m_vrRepeatWidgetId = -1;
            m_lastScrollQpcMs = 0;
            return false;
        }

        const ULONGLONG now = GetTickCount64();
        float scrollDt = 0.011f;
        if (m_lastScrollQpcMs != 0 && now >= m_lastScrollQpcMs) {
            scrollDt = std::clamp(static_cast<float>(now - m_lastScrollQpcMs) / 1000.0f, 0.001f, 0.05f);
        }
        m_lastScrollQpcMs = now;

        if (m_maxScrollY > 0 && std::fabs(scrollStickY) > 0.12f) {
            const int deltaPx = static_cast<int>(std::lround(-scrollStickY * 520.0f * scrollDt));
            if (deltaPx != 0) {
                const int nextS = std::clamp(m_scrollY + deltaPx, 0, m_maxScrollY);
                if (nextS != m_scrollY) {
                    m_scrollY = nextS;
                    m_dirty.store(true, std::memory_order_release);
                }
            }
        }

        m_vrPtrValid = hitValid;
        if (hitValid) {
            m_vrPtrU = std::clamp(u, 0.0f, 1.0f);
            m_vrPtrV = std::clamp(v, 0.0f, 1.0f);
            const int px = std::clamp(static_cast<int>(m_vrPtrU * kWidth), 0, static_cast<int>(kWidth - 1));
            const int py = std::clamp(static_cast<int>(m_vrPtrV * kHeight), 0, static_cast<int>(kHeight - 1));
            const int hid = HitTestLocked(px, py);
            const int tid = HitTestTipLocked(px, py);
            if (hid != m_hoverWidgetId || tid != m_hoverTipWidgetId) {
                if (hid != m_hoverWidgetId && hid != -1) outHapticHover = true;
                m_hoverWidgetId = hid;
                m_hoverTipWidgetId = tid;
                m_dirty.store(true, std::memory_order_release);
            }

            if (triggerDown && !m_prevVrTrig) {
                if (hid != -1) {
                    for (const auto& w : m_widgets) {
                        if (w.id == hid) {
                            ExecuteWidgetActionLocked(w.action, w.param, needRecenter, startReposMode);
                            outHapticClick = true;
                            if (IsRepeatableAction(w.action)) {
                                m_vrRepeatWidgetId = hid;
                                m_vrRepeatNextMs = now + 380;
                            } else {
                                m_vrRepeatWidgetId = -1;
                            }
                            break;
                        }
                    }
                }
            } else if (triggerDown && m_vrRepeatWidgetId != -1 && m_vrRepeatWidgetId == hid && now >= m_vrRepeatNextMs) {
                for (const auto& w : m_widgets) {
                    if (w.id == hid && IsRepeatableAction(w.action)) {
                        ExecuteWidgetActionLocked(w.action, w.param, needRecenter, startReposMode);
                        outHapticHover = true;
                        m_vrRepeatNextMs = now + 95;
                        break;
                    }
                }
            } else if (!triggerDown) {
                m_vrRepeatWidgetId = -1;
            }
        } else {
            if (m_hoverWidgetId != -1 || m_hoverTipWidgetId != -1) {
                m_hoverWidgetId = -1;
                m_hoverTipWidgetId = -1;
                m_dirty.store(true, std::memory_order_release);
            }
            m_vrRepeatWidgetId = -1;
        }

        m_prevVrTrig = triggerDown;
        openAfter = m_open.load(std::memory_order_acquire);
    }

    if (needRecenter) {
        OpenXRManager::Get().RecenterAll();
    }
    if (startReposMode != 0) {
        OpenXRManager::Get().StartRepositionMode(startReposMode);
    }
    return openAfter;
}

void VRSettingsUI::ClearVRPointer() {
    std::lock_guard<std::mutex> lock(m_uiMutex);
    m_vrPtrValid = false;
    m_prevVrTrig = false;
    m_vrRepeatWidgetId = -1;
    m_lastScrollQpcMs = 0;
}

void VRSettingsUI::PollKeyCaptureFallback() {
    if (!IsCapturingKey()) return;
    if ((GetTickCount64() - m_captureStartMs.load(std::memory_order_acquire)) < 140) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;

    std::lock_guard<std::mutex> lock(m_uiMutex);
    if (!IsCapturingKey()) return;

    const uint8_t mods = ReadCurrentMods();
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
        CompleteKeyCaptureLocked(VK_ESCAPE, 0);
        return;
    }
    for (int vk = 8; vk <= 254; ++vk) {
        if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
            vk == VK_XBUTTON1 || vk == VK_XBUTTON2 || vk == VK_ESCAPE) {
            continue;
        }
        if (IsModifierVK(vk)) continue;
        if (GetAsyncKeyState(vk) & 0x8000) {
            CompleteKeyCaptureLocked(vk, mods);
            return;
        }
    }
}

bool VRSettingsUI::ClientPointToPanelUV(HWND hwnd, int clientX, int clientY,
                                        float& outU, float& outV, bool& outInside) const {
    outU = 0.5f;
    outV = 0.5f;
    outInside = false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0 || m_deskRectW <= 1e-4f || m_deskRectH <= 1e-4f) return false;

    const float nx = static_cast<float>(clientX) / static_cast<float>(cw);
    const float ny = static_cast<float>(clientY) / static_cast<float>(ch);
    const float u = (nx - m_deskRectL) / m_deskRectW;
    const float v = (ny - m_deskRectT) / m_deskRectH;
    outU = u;
    outV = v;
    outInside = (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f);
    return true;
}

LRESULT CALLBACK VRSettingsUI::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return VRSettingsUI::Get().HandleWndProc(hwnd, msg, wp, lp);
}

LRESULT VRSettingsUI::HandleWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (VRAutotest::IsActive()) {
        if (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) return 0;
        if (msg == WM_ACTIVATEAPP && wp == FALSE) return 0;
        if (msg == WM_NCACTIVATE && wp == FALSE) return TRUE;
        if (msg == WM_KILLFOCUS) return 0;
    }

    WNDPROC orig = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_hwndMutex);
        orig = m_origWndProc;
    }

    if (m_open.load(std::memory_order_acquire)) {
        if (msg == WM_MOUSEMOVE) {
            const int cx = static_cast<int>(static_cast<short>(LOWORD(lp)));
            const int cy = static_cast<int>(static_cast<short>(HIWORD(lp)));
            std::lock_guard<std::mutex> lock(m_uiMutex);
            float u = 0.5f, v = 0.5f;
            bool inside = false;
            if (ClientPointToPanelUV(hwnd, cx, cy, u, v, inside) && inside) {
                m_mousePtrValid = true;
                m_mousePtrU = u;
                m_mousePtrV = v;
                const int px = std::clamp(static_cast<int>(u * kWidth), 0, static_cast<int>(kWidth - 1));
                const int py = std::clamp(static_cast<int>(v * kHeight), 0, static_cast<int>(kHeight - 1));
                const int hid = HitTestLocked(px, py);
                const int tid = HitTestTipLocked(px, py);
                if (hid != m_hoverWidgetId || tid != m_hoverTipWidgetId) {
                    m_hoverWidgetId = hid;
                    m_hoverTipWidgetId = tid;
                    m_dirty.store(true, std::memory_order_release);
                }
                return 0;
            }
            m_mousePtrValid = false;
            if (m_hoverWidgetId != -1 || m_hoverTipWidgetId != -1) {
                m_hoverWidgetId = -1;
                m_hoverTipWidgetId = -1;
                m_dirty.store(true, std::memory_order_release);
            }
        } else if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            const int cx = static_cast<int>(static_cast<short>(LOWORD(lp)));
            const int cy = static_cast<int>(static_cast<short>(HIWORD(lp)));
            bool needRecenter = false;
            int startReposMode = 0;
            bool consumed = false;
            {
                std::lock_guard<std::mutex> lock(m_uiMutex);
                float u = 0.5f, v = 0.5f;
                bool inside = false;
                if (ClientPointToPanelUV(hwnd, cx, cy, u, v, inside) && inside) {
                    consumed = true;
                    m_mousePtrValid = true;
                    m_mousePtrU = u;
                    m_mousePtrV = v;
                    const int px = std::clamp(static_cast<int>(u * kWidth), 0, static_cast<int>(kWidth - 1));
                    const int py = std::clamp(static_cast<int>(v * kHeight), 0, static_cast<int>(kHeight - 1));
                    const int hid = HitTestLocked(px, py);
                    const int tid = HitTestTipLocked(px, py);
                    m_hoverWidgetId = hid;
                    m_hoverTipWidgetId = tid;
                    m_pressedWidgetId = hid;
                    if (hid != -1) {
                        for (const auto& w : m_widgets) {
                            if (w.id == hid) {
                                ExecuteWidgetActionLocked(w.action, w.param, needRecenter, startReposMode);
                                break;
                            }
                        }
                    } else if (m_capturingAction.load(std::memory_order_acquire) >= 0) {
                        m_capturingAction.store(-1, std::memory_order_release);
                        m_captureFinishMs.store(GetTickCount64(), std::memory_order_release);
                        m_dirty.store(true, std::memory_order_release);
                    }
                }
            }
            if (needRecenter) {
                OpenXRManager::Get().RecenterAll();
            }
            if (startReposMode != 0) {
                OpenXRManager::Get().StartRepositionMode(startReposMode);
            }
            if (consumed) return 0;
        } else if (msg == WM_LBUTTONUP) {
            const int cx = static_cast<int>(static_cast<short>(LOWORD(lp)));
            const int cy = static_cast<int>(static_cast<short>(HIWORD(lp)));
            std::lock_guard<std::mutex> lock(m_uiMutex);
            m_pressedWidgetId = -1;
            float u = 0.5f, v = 0.5f;
            bool inside = false;
            if (ClientPointToPanelUV(hwnd, cx, cy, u, v, inside) && inside) {
                return 0;
            }
        } else if (msg == WM_MOUSEWHEEL) {
            POINT pt{ static_cast<int>(static_cast<short>(LOWORD(lp))),
                      static_cast<int>(static_cast<short>(HIWORD(lp))) };
            if (ScreenToClient(hwnd, &pt)) {
                std::lock_guard<std::mutex> lock(m_uiMutex);
                float u = 0.5f, v = 0.5f;
                bool inside = false;
                if (ClientPointToPanelUV(hwnd, pt.x, pt.y, u, v, inside) && inside) {
                    if (m_maxScrollY > 0) {
                        const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wp);
                        const int stepPx = -(wheelDelta * 64) / WHEEL_DELTA;
                        const int nextS = std::clamp(m_scrollY + stepPx, 0, m_maxScrollY);
                        if (nextS != m_scrollY) {
                            m_scrollY = nextS;
                            m_dirty.store(true, std::memory_order_release);
                        }
                    }
                    return 0;
                }
            }
        } else if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) {
            const int cx = static_cast<int>(static_cast<short>(LOWORD(lp)));
            const int cy = static_cast<int>(static_cast<short>(HIWORD(lp)));
            std::lock_guard<std::mutex> lock(m_uiMutex);
            float u = 0.5f, v = 0.5f;
            bool inside = false;
            if (ClientPointToPanelUV(hwnd, cx, cy, u, v, inside) && inside) {
                return 0;
            }
        } else if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
            const int vk = static_cast<int>(wp);
            const bool isRepeat = (lp & (1LL << 30)) != 0;
            if (IsCapturingKey()) {
                if (!isRepeat && !IsModifierVK(vk)) {
                    std::lock_guard<std::mutex> lock(m_uiMutex);
                    CompleteKeyCaptureLocked(vk, ReadCurrentMods());
                }
                return 0;
            }
            if (vk == VK_ESCAPE) {
                SetOpen(false);
                return 0;
            }
        } else if (msg == WM_CHAR || msg == WM_SYSCHAR) {
            if (IsCapturingKey() || WasKeyCaptureJustFinished()) {
                return 0;
            }
        } else if (msg == WM_SYSCOMMAND && (wp & 0xFFF0u) == SC_KEYMENU) {
            if (IsCapturingKey() || WasKeyCaptureJustFinished()) {
                return 0;
            }
        }
    }

    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp)
                : DefWindowProcW(hwnd, msg, wp, lp);
}
