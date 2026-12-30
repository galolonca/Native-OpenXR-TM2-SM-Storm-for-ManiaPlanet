#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "log.h"

enum VRForceMode : int {
    VR_FORCE_AUTO = 0,
    VR_FORCE_AER = 1,
    VR_FORCE_QUAD = 2
};

enum VRStereoMethod : int {
    VR_STEREO_AER = 0,       // Alternate Eye Rendering (1 eye per Present, higher FPS)
    VR_STEREO_DUAL_EYE = 1,  // Simultaneous Dual-Eye (both L+R in same frame, zero eye lag)
    VR_STEREO_COUNT = 2
};

enum VRRtxMode : int {
    VR_RTX_OFF = 0,
    VR_RTX_VOXEL = 1, // 3D Voxel Radiance Clipmap GI & Reflections ("Lumen-lite", D3D11 Compute)
    VR_RTX_DXR = 2,   // Hardware DXR Tier 1.1 RayQuery (RTX RT Cores via D3D11<->D3D12 Interop)
    VR_RTX_COUNT = 3
};

enum VRRtxStylePreset : int {
    VR_RTX_STYLE_CLASSIC = 0,   // Clean baseline look (zero stylization)
    VR_RTX_STYLE_PHOTOREAL = 1, // Forza / GT7 clearcoat + dry micro-sheen + foliage SSS + AgX
    VR_RTX_STYLE_CINEMATIC = 2, // Cyberpunk / NFS damp asphalt puddles + vivid neon GGX + AgX
    VR_RTX_STYLE_CUSTOM = 3,    // User-tuned individual style sliders
    VR_RTX_STYLE_COUNT = 4
};

enum EditorUiMode : int {
    EDITOR_UI_WRIST = 0,
    EDITOR_UI_DESK = 1,
    EDITOR_UI_FULL = 2,
    EDITOR_UI_HIDDEN = 3
};

enum VRUiLanguage : int {
    VR_LANG_AUTO = 0,
    VR_LANG_EN = 1,
    VR_LANG_RU = 2
};

enum VRDriveSteerMode : int {
    VR_STEER_THUMBSTICK = 0,
    VR_STEER_AIR_WHEEL = 1
};

enum VRComfortVignette : int {
    VR_VIGNETTE_OFF = 0,
    VR_VIGNETTE_LOW = 1,
    VR_VIGNETTE_MED = 2,
    VR_VIGNETTE_HIGH = 3
};

enum VRMenuCtrlCombo : int {
    VR_MENU_CTRL_OFF = 0,
    VR_MENU_CTRL_BOTH_TRIGS = 1,
    VR_MENU_CTRL_Y_PLUS_B = 2,
    VR_MENU_CTRL_X_PLUS_A = 3,
    VR_MENU_CTRL_MENU_HOLD = 4,
    VR_MENU_CTRL_BOTH_GRIPS = 5,
    VR_MENU_CTRL_BTN_A = 6,
    VR_MENU_CTRL_HOLD_A = 7,
    VR_MENU_CTRL_COUNT = 8
};

enum RaceHudPanelId : int {
    HUD_PANEL_SPEED = 0,
    HUD_PANEL_TIMER = 1,
    HUD_PANEL_CHECKPOINTS = 2,
    HUD_PANEL_RANK = 3,
    HUD_PANEL_WHEELS = 4,
    HUD_PANEL_COMPASS = 5,
    HUD_PANEL_SPLIT_BAR = 6,
    HUD_PANEL_COUNT = 7
};

constexpr int REPOS_MODE_WHEEL = HUD_PANEL_COUNT + 1;
constexpr int REPOS_MODE_MIRROR = REPOS_MODE_WHEEL + 1;

enum SmHudPanelId : int {
    SM_HUD_PANEL_ARMOR_STAMINA = 0, // Armor shield blocks, Shield badge, Stamina/Jetpack bar
    SM_HUD_PANEL_WEAPON_AMMO   = 1, // Active weapon name/color, Ammo pips & recharge bar
    SM_HUD_PANEL_MATCH_TIMER   = 2, // Round/match countdown timer, Clan badge, Spawn status
    SM_HUD_PANEL_SCORE_COMBAT  = 3, // Points, Round pts, Eliminations/Deaths, Damage
    SM_HUD_PANEL_COUNT         = 4
};

enum SmHudAnchorMode : int {
    SM_HUD_ANCHOR_HEAD       = 0, // Helmet Visor (m_viewSpace)
    SM_HUD_ANCHOR_LEFT_WRIST = 1, // Left Wrist (m_ctrlVisuals[0])
    SM_HUD_ANCHOR_RIGHT_HAND = 2, // Right Weapon / Hand (m_ctrlVisuals[1])
    SM_HUD_ANCHOR_COUNT      = 3
};

constexpr int REPOS_MODE_SM_HUD_BASE = REPOS_MODE_MIRROR + 1;                           // 10
constexpr int REPOS_MODE_SM_HUD_END  = REPOS_MODE_SM_HUD_BASE + SM_HUD_PANEL_COUNT - 1; // 13
constexpr int REPOS_MODE_CHAT        = REPOS_MODE_SM_HUD_END + 1;                       // 14
constexpr int REPOS_MODE_PASSTHROUGH = REPOS_MODE_CHAT + 1;                             // 15

enum VRDesktopMirrorMode : int {
    VR_MIRROR_RAW = 0,
    VR_MIRROR_STABILIZED = 1,
    VR_MIRROR_SINGLE_EYE = 2,
    VR_MIRROR_OFF = 3,
    VR_MIRROR_CINEMA = 4,
    VR_MIRROR_COUNT = 5
};

enum VRUpscalerMode : int {
    VR_UPSCALE_OFF_CAS = 0, // Direct blit + optional AMD CAS sharpening
    VR_UPSCALE_FSR1    = 1, // [EXP] AMD FSR 1.0 (12-tap EASU + 5-tap RCAS)
    VR_UPSCALE_NIS     = 2, // [EXP] NVIDIA NIS (Directional Lanczos/Cubic + Adaptive Sharpen)
    VR_UPSCALE_COUNT   = 3
};

enum VRControllerProfile : int {
    VR_CTRL_PROF_AUTO = 0,
    VR_CTRL_PROF_OCULUS_TOUCH = 1,
    VR_CTRL_PROF_PICO = 2,
    VR_CTRL_PROF_VALVE_INDEX = 3,
    VR_CTRL_PROF_HTC_VIVE = 4,
    VR_CTRL_PROF_WMR_REVERB = 5,
    VR_CTRL_PROF_COUNT = 6
};

enum ShootManiaAimMode : int {
    SM_AIM_HAND = 0,
    SM_AIM_HEAD = 1,
    SM_AIM_CLASSIC = 2
};

enum ShootManiaTurnMode : int {
    SM_TURN_SNAP_30 = 0,
    SM_TURN_SNAP_45 = 1,
    SM_TURN_SMOOTH = 2,
    SM_TURN_OFF = 3
};

enum ShootManiaMoveBasis : int {
    SM_MOVE_HEAD = 0,
    SM_MOVE_LEFT_HAND = 1,
    SM_MOVE_AIM = 2
};

enum SmCtrlBind : int {
    SM_BTN_OFF   = 0,
    SM_BTN_RT    = 1,
    SM_BTN_LT    = 2,
    SM_BTN_RGRIP = 3,
    SM_BTN_LGRIP = 4,
    SM_BTN_A     = 5,
    SM_BTN_B     = 6,
    SM_BTN_X     = 7,
    SM_BTN_Y     = 8,
    SM_BTN_L3    = 9,
    SM_BTN_R3    = 10,
    SM_BTN_COUNT = 11
};

struct HudPanelPose {
    float offX = 0.0f;
    float offY = -0.18f;
    float offZ = -0.78f;
    float pitchDeg = -14.0f;
    float yawDeg = 0.0f;
    float width = 0.34f;
};

inline HudPanelPose GetDefaultHudPanelPose(int idx) {
    switch (idx) {
        case HUD_PANEL_SPEED:
            return { 0.00f, -0.18f, -0.78f, -14.0f, 0.0f, 0.34f };
        case HUD_PANEL_TIMER:
            return { 0.00f,  0.20f, -0.82f,  10.0f, 0.0f, 0.30f };
        case HUD_PANEL_CHECKPOINTS:
            return { 0.34f,  0.12f, -0.82f,   4.0f, -18.0f, 0.28f };
        case HUD_PANEL_RANK:
            return { -0.34f, 0.12f, -0.82f,   4.0f,  18.0f, 0.28f };
        case HUD_PANEL_WHEELS:
            return {  0.34f, -0.14f, -0.80f, -10.0f, -18.0f, 0.24f };
        case HUD_PANEL_COMPASS:
            return { -0.34f, -0.14f, -0.80f, -10.0f,  18.0f, 0.24f };
        case HUD_PANEL_SPLIT_BAR:
            return {  0.00f,  0.26f, -0.85f,  14.0f,   0.0f, 0.42f };
        default:
            return { 0.00f, -0.18f, -0.78f, -14.0f, 0.0f, 0.34f };
    }
}

inline HudPanelPose GetDefaultMirrorPose() {
    return { 0.00f, 0.24f, -0.68f, 12.0f, 0.0f, 0.34f };
}

inline HudPanelPose GetDefaultChatPose() {
    return { -0.44f, 0.02f, -0.84f, 0.0f, 22.0f, 0.42f };
}

inline HudPanelPose GetDefaultPassthroughPose() {
    return { 0.00f, -0.34f, -0.52f, -38.0f, 0.0f, 0.58f };
}

struct ModeLookProfile {
    bool hasSaved = false;
    std::string tmvsCode;
    int rtxStylePreset = VR_RTX_STYLE_PHOTOREAL;
};

inline HudPanelPose GetDefaultSmHudPanelPose(int idx, int anchorMode) {
    if (anchorMode == SM_HUD_ANCHOR_LEFT_WRIST) {
        return { 0.00f, 0.075f + 0.02f * static_cast<float>(idx & 1), 0.04f, -35.0f, 0.0f, 0.14f };
    }
    if (anchorMode == SM_HUD_ANCHOR_RIGHT_HAND) {
        return { 0.00f, 0.090f + 0.02f * static_cast<float>(idx & 1), -0.04f, -12.0f, 0.0f, 0.13f };
    }
    switch (idx) {
        case SM_HUD_PANEL_ARMOR_STAMINA:
            return { -0.28f, -0.22f, -0.92f, -8.0f,  14.0f, 0.28f };
        case SM_HUD_PANEL_WEAPON_AMMO:
            return {  0.28f, -0.22f, -0.92f, -8.0f, -14.0f, 0.28f };
        case SM_HUD_PANEL_MATCH_TIMER:
            return {  0.00f,  0.24f, -0.95f, 10.0f,   0.0f, 0.26f };
        case SM_HUD_PANEL_SCORE_COMBAT:
            return { -0.30f,  0.18f, -0.95f,  6.0f,  15.0f, 0.28f };
        default:
            return { -0.28f, -0.22f, -0.92f, -8.0f,  14.0f, 0.28f };
    }
}

inline HudPanelPose ClampSmHudPanelPose(const HudPanelPose& src, int anchorMode) {
    HudPanelPose dst = src;
    if (anchorMode == SM_HUD_ANCHOR_LEFT_WRIST || anchorMode == SM_HUD_ANCHOR_RIGHT_HAND) {
        dst.offX     = std::clamp(dst.offX, -0.35f, 0.35f);
        dst.offY     = std::clamp(dst.offY, -0.35f, 0.35f);
        dst.offZ     = std::clamp(dst.offZ, -0.35f, 0.35f);
        dst.pitchDeg = std::clamp(dst.pitchDeg, -85.0f, 85.0f);
        dst.yawDeg   = std::clamp(dst.yawDeg, -175.0f, 175.0f);
        dst.width    = std::clamp(dst.width, 0.08f, 0.45f);
    } else {
        dst.offX     = std::clamp(dst.offX, -1.2f, 1.2f);
        dst.offY     = std::clamp(dst.offY, -0.8f, 0.8f);
        dst.offZ     = std::clamp(dst.offZ, -2.2f, -0.35f);
        dst.pitchDeg = std::clamp(dst.pitchDeg, -55.0f, 55.0f);
        dst.yawDeg   = std::clamp(dst.yawDeg, -60.0f, 60.0f);
        dst.width    = std::clamp(dst.width, 0.14f, 0.85f);
    }
    return dst;
}

enum VRCtrlButton : int {
    VR_CTRL_BTN_OFF = 0,
    VR_CTRL_BTN_L3 = 1,
    VR_CTRL_BTN_R3 = 2,
    VR_CTRL_BTN_Y = 3,
    VR_CTRL_BTN_X = 4,
    VR_CTRL_BTN_A = 5,
    VR_CTRL_BTN_B = 6,
    VR_CTRL_BTN_LGRIP = 7,
    VR_CTRL_BTN_RGRIP = 8,
    VR_CTRL_BTN_COUNT = 9
};

enum KeyModFlags : uint8_t {
    KEYMOD_NONE = 0,
    KEYMOD_CTRL = 1,
    KEYMOD_ALT = 2,
    KEYMOD_SHIFT = 4
};

struct KeyBind {
    int vk = 0;
    uint8_t mods = 0;
    bool operator==(const KeyBind& o) const { return vk == o.vk && mods == o.mods; }
};

enum VRHotkeyAction : int {
    HK_TOGGLE_MENU = 0,
    HK_CYCLE_RES,
    HK_TOGGLE_HANDEDNESS,
    HK_RECENTER,
    HK_TOGGLE_QUAD,
    HK_CYCLE_PRESET,
    HK_CYCLE_HORIZON,
    HK_TOGGLE_HUD_LOCK,
    HK_SEAT_LEFT,
    HK_SEAT_RIGHT,
    HK_SEAT_UP,
    HK_SEAT_DOWN,
    HK_SEAT_FWD,
    HK_SEAT_BACK,
    HK_SEAT_RESET,
    HK_PEEK_HUD,
    HK_TAKE_PHOTO,
    HK_COUNT
};

inline bool IsCockpitCameraPreset(int presetIndex) {
    return (presetIndex >= 0 && presetIndex <= 2); // 0=LHD, 1=RHD, 2=Center
}

inline bool IsRussianUiEffective(int uiLanguage) {
    if (uiLanguage == VR_LANG_RU) return true;
    if (uiLanguage == VR_LANG_EN) return false;
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN;
}

inline void InitDefaultKeybinds(KeyBind out[HK_COUNT]) {
    if (!out) return;
    out[HK_TOGGLE_MENU]       = { VK_F5,       KEYMOD_NONE };
    out[HK_CYCLE_RES]         = { VK_F6,       KEYMOD_NONE };
    out[HK_TOGGLE_HANDEDNESS] = { VK_F7,       KEYMOD_NONE };
    out[HK_RECENTER]          = { VK_F8,       KEYMOD_NONE };
    out[HK_TOGGLE_QUAD]       = { VK_F9,       KEYMOD_NONE };
    out[HK_CYCLE_PRESET]      = { VK_F10,      KEYMOD_NONE };
    out[HK_CYCLE_HORIZON]     = { VK_F11,      KEYMOD_NONE };
    out[HK_TOGGLE_HUD_LOCK]   = { VK_F12,      KEYMOD_NONE };
    out[HK_SEAT_LEFT]         = { VK_NUMPAD4,  KEYMOD_NONE };
    out[HK_SEAT_RIGHT]        = { VK_NUMPAD6,  KEYMOD_NONE };
    out[HK_SEAT_UP]           = { VK_NUMPAD8,  KEYMOD_NONE };
    out[HK_SEAT_DOWN]         = { VK_NUMPAD2,  KEYMOD_NONE };
    out[HK_SEAT_FWD]          = { VK_ADD,      KEYMOD_NONE };
    out[HK_SEAT_BACK]         = { VK_SUBTRACT, KEYMOD_NONE };
    out[HK_SEAT_RESET]        = { VK_NUMPAD5,  KEYMOD_NONE };
    out[HK_PEEK_HUD]          = { 0,           KEYMOD_NONE };
    out[HK_TAKE_PHOTO]        = { VK_F4,       KEYMOD_NONE };
}

inline void ApplyCompactKeybinds(KeyBind out[HK_COUNT]) {
    if (!out) return;
    out[HK_SEAT_LEFT]  = { VK_LEFT,  KEYMOD_ALT };
    out[HK_SEAT_RIGHT] = { VK_RIGHT, KEYMOD_ALT };
    out[HK_SEAT_UP]    = { VK_UP,    KEYMOD_ALT };
    out[HK_SEAT_DOWN]  = { VK_DOWN,  KEYMOD_ALT };
    out[HK_SEAT_FWD]   = { 'W',      KEYMOD_ALT };
    out[HK_SEAT_BACK]  = { 'S',      KEYMOD_ALT };
    out[HK_SEAT_RESET] = { 'R',      KEYMOD_ALT };
}

inline const char* GetHotkeyIniName(int action) {
    switch (action) {
        case HK_TOGGLE_MENU:       return "toggleMenu";
        case HK_CYCLE_RES:         return "cycleRes";
        case HK_TOGGLE_HANDEDNESS: return "toggleHandedness";
        case HK_RECENTER:          return "recenter";
        case HK_TOGGLE_QUAD:       return "toggleQuad";
        case HK_CYCLE_PRESET:      return "cyclePreset";
        case HK_CYCLE_HORIZON:     return "cycleHorizon";
        case HK_TOGGLE_HUD_LOCK:   return "toggleHudLock";
        case HK_SEAT_LEFT:         return "seatLeft";
        case HK_SEAT_RIGHT:        return "seatRight";
        case HK_SEAT_UP:           return "seatUp";
        case HK_SEAT_DOWN:         return "seatDown";
        case HK_SEAT_FWD:          return "seatFwd";
        case HK_SEAT_BACK:         return "seatBack";
        case HK_SEAT_RESET:        return "seatReset";
        case HK_PEEK_HUD:          return "peekHud";
        case HK_TAKE_PHOTO:        return "takePhoto";
        default:                   return "unknown";
    }
}

inline void FormatKeyBindW(const KeyBind& kb, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = L'\0';
    if (kb.vk <= 0) {
        swprintf_s(out, cap, L"---");
        return;
    }

    wchar_t buf[64] = {};
    if (kb.mods & KEYMOD_CTRL)  wcscat_s(buf, L"Ctrl+");
    if (kb.mods & KEYMOD_ALT)   wcscat_s(buf, L"Alt+");
    if (kb.mods & KEYMOD_SHIFT) wcscat_s(buf, L"Shift+");

    wchar_t kname[32] = {};
    const int vk = kb.vk;
    if (vk >= VK_F1 && vk <= VK_F24) {
        swprintf_s(kname, L"F%d", (vk - VK_F1) + 1);
    } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        swprintf_s(kname, L"Num %d", vk - VK_NUMPAD0);
    } else if (vk >= 'A' && vk <= 'Z') {
        swprintf_s(kname, L"%c", static_cast<wchar_t>(vk));
    } else if (vk >= '0' && vk <= '9') {
        swprintf_s(kname, L"%c", static_cast<wchar_t>(vk));
    } else {
        switch (vk) {
            case VK_ADD:        wcscpy_s(kname, L"Num +"); break;
            case VK_SUBTRACT:   wcscpy_s(kname, L"Num -"); break;
            case VK_MULTIPLY:   wcscpy_s(kname, L"Num *"); break;
            case VK_DIVIDE:     wcscpy_s(kname, L"Num /"); break;
            case VK_DECIMAL:    wcscpy_s(kname, L"Num ."); break;
            case VK_LEFT:       wcscpy_s(kname, L"Left"); break;
            case VK_RIGHT:      wcscpy_s(kname, L"Right"); break;
            case VK_UP:         wcscpy_s(kname, L"Up"); break;
            case VK_DOWN:       wcscpy_s(kname, L"Down"); break;
            case VK_INSERT:     wcscpy_s(kname, L"Ins"); break;
            case VK_DELETE:     wcscpy_s(kname, L"Del"); break;
            case VK_HOME:       wcscpy_s(kname, L"Home"); break;
            case VK_END:        wcscpy_s(kname, L"End"); break;
            case VK_PRIOR:      wcscpy_s(kname, L"PgUp"); break;
            case VK_NEXT:       wcscpy_s(kname, L"PgDn"); break;
            case VK_SPACE:      wcscpy_s(kname, L"Space"); break;
            case VK_TAB:        wcscpy_s(kname, L"Tab"); break;
            case VK_RETURN:     wcscpy_s(kname, L"Enter"); break;
            case VK_BACK:       wcscpy_s(kname, L"Bksp"); break;
            case VK_PAUSE:      wcscpy_s(kname, L"Pause"); break;
            case VK_OEM_PLUS:   wcscpy_s(kname, L"+"); break;
            case VK_OEM_MINUS:  wcscpy_s(kname, L"-"); break;
            case VK_OEM_COMMA:  wcscpy_s(kname, L","); break;
            case VK_OEM_PERIOD: wcscpy_s(kname, L"."); break;
            case VK_OEM_1:      wcscpy_s(kname, L";"); break;
            case VK_OEM_2:      wcscpy_s(kname, L"/"); break;
            case VK_OEM_3:      wcscpy_s(kname, L"~"); break;
            case VK_OEM_4:      wcscpy_s(kname, L"["); break;
            case VK_OEM_5:      wcscpy_s(kname, L"\\"); break;
            case VK_OEM_6:      wcscpy_s(kname, L"]"); break;
            case VK_OEM_7:      wcscpy_s(kname, L"'"); break;
            default: {
                UINT sc = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
                if (sc != 0) {
                    LPARAM lp = static_cast<LPARAM>(sc) << 16;
                    if (vk == VK_RCONTROL || vk == VK_RMENU || vk == VK_PRIOR || vk == VK_NEXT ||
                        vk == VK_END || vk == VK_HOME || vk == VK_LEFT || vk == VK_UP ||
                        vk == VK_RIGHT || vk == VK_DOWN || vk == VK_INSERT || vk == VK_DELETE ||
                        vk == VK_DIVIDE) {
                        lp |= (1LL << 24);
                    }
                    if (GetKeyNameTextW(static_cast<LONG>(lp), kname, static_cast<int>(sizeof(kname) / sizeof(kname[0]))) <= 0) {
                        swprintf_s(kname, L"VK%d", vk);
                    }
                } else {
                    swprintf_s(kname, L"VK%d", vk);
                }
                break;
            }
        }
    }

    wcscat_s(buf, kname);
    wcsncpy_s(out, cap, buf, _TRUNCATE);
}

struct ModeCameraProfile {
    int presetIndex = 0; // 0=Cockpit LHD, 1=Cockpit RHD, 2=Cockpit Center, 3=Hood, 4=Game Cam Default
    int lastCockpitPreset = 0; // Remembered cockpit preset (0=LHD, 1=RHD, 2=Center) for Cockpit <-> Default toggle
    float horizonLock = 0.00f;
    float offsetX[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    float offsetY[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    float offsetZ[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };

    // Per-car Modular Race HUD panel poses
    HudPanelPose hudPanels[HUD_PANEL_COUNT];

    // Per-car Air Steering Wheel pose (local to recentered head frame)
    float wheelOffX = 0.00f;
    float wheelOffY = -0.26f;
    float wheelOffZ = -0.42f;
    float wheelPitchDeg = 22.0f;
    float wheelRadius = 0.165f;

    // Per-car Virtual 3D Rearview Mirror pose (local to recentered head frame)
    HudPanelPose mirrorPose = GetDefaultMirrorPose();
    float mirrorCamOffX = 0.0f;      // Right (+) / Left (-) rear cam offset in meters [-1.5..+1.5]
    float mirrorCamOffY = 0.0f;      // Up (+) / Down (-) rear cam offset in meters [-1.2..+2.5]
    float mirrorCamOffZ = 0.0f;      // Forward (+) / Backward (-) rear cam offset in meters [-3.5..+2.5]
    float mirrorCamPitchDeg = -3.0f; // Up (+) / Down (-) rear cam tilt in degrees [-30..+30]

    ModeCameraProfile() {
        for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
            hudPanels[i] = GetDefaultHudPanelPose(i);
        }
    }
};

struct VRConfig {
    int configVersion = 5;
    int forceMode = VR_FORCE_AUTO;
    int stereoMethod = VR_STEREO_DUAL_EYE;
    int presetIndex = 0; // 0=Cockpit LHD, 1=Cockpit RHD, 2=Cockpit Center, 3=Hood, 4=Game Cam Default
    int lastCockpitPreset = 0; // Remembered cockpit preset (0..2)
    float cockpitLateral = 0.34f;
    float cockpitHeight = 1.02f;
    float cockpitForward = -0.18f;
    float hoodHeight = 1.18f;
    float hoodForward = 0.55f;
    float offsetX = 0.0f;
    float offsetY = 0.0f;
    float offsetZ = 0.0f;
    float worldScale = 1.0f;
    float ipdScale = 1.0f;
    float horizonLock = 0.00f;
    bool adaptiveHorizon = false;
    float nearZ = 0.03f;
    float quadDistance = 2.2f;
    float quadWidth = 2.6f;
    float quadHeightOffset = 0.0f;
    float screenCurveDeg = 30.0f;
    float hudDistance = 1.85f;
    float hudWidth = 1.85f;
    float hudHeightOffset = -0.04f;
    float hud2dOpacity = 1.00f;
    bool hudHeadLocked = false;
    bool showCursor = true;
    bool disableVsync = true;
    bool nativeVrResolution = true;
    float vrResolutionScale = 1.00f;
    bool vrSquareAspectRender = false;       // Native 1:1 eye-aspect rendering instead of 16:9
    bool reuseDualEyePssm = true;            // Native Dual-Eye PSSM shadow cascade reuse
    int desktopMirrorMode = VR_MIRROR_STABILIZED;
    float desktopMirrorZoom = 1.15f;
    bool desktopMirrorCrop16x9 = false;
    bool hideMenuOnMirror = false;
    float casSharpening = 0.0f; // [EXP] AMD CAS Sharpening [0..1]
    int vrUpscalerMode = VR_UPSCALE_OFF_CAS; // [EXP] 0=Off/CAS, 1=AMD FSR 1.0, 2=NVIDIA NIS
    float fovCropScale = 1.00f;              // [EXP] FOV Edge Crop tangent scale [0.70..1.00] (1.00 = Off)
    bool enableXrDepthSubmit = false;        // [EXP] Submit depth via XR_KHR_composition_layer_depth (SSW/ASW)
    bool enableControllers = true;
    int controllerProfile = VR_CTRL_PROF_AUTO;
    float stickDeadzone = 0.06f;
    float steerNonLinearity = 1.00f;
    float steerCap = 1.00f;
    bool disableCarGlassReflections = true;
    bool fixCockpitAutoExposure = true;
    float cockpitExposureBias = 0.0f;
    bool fixDistantCarShadows = true;
    float carShadowDistScale = 2.5f;
    bool showControllersInMenu = true;
    bool enableEditorVR = true;
    int editorUiMode = EDITOR_UI_WRIST;
    int painterUiMode = EDITOR_UI_WRIST;
    int meshUiMode = EDITOR_UI_FULL;
    float editorUiDistance = 1.70f;
    float editorUiWidth = 2.20f;
    float editorMapWorldScale = 1.0f;

    // Air Steering Wheel, Modular Race HUD Panels, Smart Haptics, Comfort & Hints
    int driveSteerMode = VR_STEER_THUMBSTICK;
    float airWheelRangeDeg = 180.0f;
    float airWheelLinearity = 1.15f;
    bool airWheelFfb = true;
    bool airWheelStickyGrip = false;
    bool airWheelLedStrip = true;
    bool airWheelShowHands = true;
    float airWheelHandPitchDeg = 0.0f; // Open 3D hand pitch [-90..+90] deg (+ = fingers up)
    float airWheelHandYawDeg = 0.0f;   // Open 3D hand mirrored yaw [-90..+90] deg (+ = inward)
    float airWheelHandRollDeg = 0.0f;  // Open 3D hand mirrored roll [-180..+180] deg
    float wheelOffX = 0.00f;
    float wheelOffY = -0.26f;
    float wheelOffZ = -0.42f;
    float wheelPitchDeg = 22.0f;
    float wheelRadius = 0.165f;

    bool hideStandardRaceHud = false;
    bool cockpitOnlyWheelAndHud = false;
    bool autoRestoreHudOutsideCockpit = true;
    bool hudPanelEnabled[HUD_PANEL_COUNT] = { true, false, false, false, false, false, false };
    float hudPanelOpacity = 0.90f;
    bool hudMinimalStyle = false;
    bool showPerfStats = false;
    HudPanelPose hudPanels[HUD_PANEL_COUNT];

    bool enableDrivingHaptics = true;
    float drivingHapticsStrength = 0.75f;
    float ffbSurfaceGain = 1.0f;
    float ffbDriftGain = 1.0f;
    float ffbImpactGain = 1.0f;
    float ffbShiftTurboGain = 1.0f;
    int comfortVignette = VR_VIGNETTE_OFF;
    bool comfortFadeTransitions = false;
    float gForceHeadStrength = 0.0f;   // [EXP]
    float lookToApexStrength = 0.0f;   // [EXP]
    bool enableHapticRaceCues = false; // [EXP]
    bool enableRearviewMirror = false; // [EXP] Virtual 3D Rearview Mirror
    int rearMirrorRefreshDiv = 2;      // [EXP] Mirror update divisor (1=Full, 2=1/2 FPS, 3=1/3 FPS)
    HudPanelPose mirrorPose = GetDefaultMirrorPose();
    float mirrorCamOffX = 0.0f;
    float mirrorCamOffY = 0.0f;
    float mirrorCamOffZ = 0.0f;
    float mirrorCamPitchDeg = -3.0f;
    bool enableTabletopReplay = false; // [EXP] Tabletop Diorama Mode for Replays / Spectator
    float tabletopReplayScale = 8.0f;  // Diorama scale multiplier (2x..40x)
    bool showEditorHints = true;

    // ShootMania Storm VR settings
    int smAimMode = SM_AIM_HAND;
    int smTurnMode = SM_TURN_SMOOTH;
    float smSmoothTurnSpeed = 120.0f;
    int smMoveBasis = SM_MOVE_HEAD;
    bool smShowAimLaser = true;
    bool smShowOriginalBody = true;
    bool smHideTorsoInFp = false;
    int smBindShoot  = SM_BTN_RT;
    int smBindAction = SM_BTN_LT;
    int smBindJump   = SM_BTN_A;
    int smBindSlot1  = SM_BTN_RGRIP;
    int smBindSlot2  = SM_BTN_LGRIP;
    int smBindSlot3  = SM_BTN_B;
    int smBindSlot4  = SM_BTN_X;
    bool  smEnableWeaponRecoil = true;
    float smRecoilStrength = 1.00f;
    bool  smEnableCombatHaptics = true;
    float smCombatHapticsStrength = 0.85f;
    bool  smEnableJetpackHitHaptics = true;
    bool  smHideStandardHud = false;
    bool  smHudMinimalStyle = false;
    float smHudOpacity = 0.88f;
    bool  smHudPanelEnabled[SM_HUD_PANEL_COUNT] = { true, true, false, false };
    int   smHudPanelAnchor[SM_HUD_PANEL_COUNT]  = { SM_HUD_ANCHOR_HEAD, SM_HUD_ANCHOR_HEAD, SM_HUD_ANCHOR_HEAD, SM_HUD_ANCHOR_HEAD };
    HudPanelPose smHudPanels[SM_HUD_PANEL_COUNT];

    // TM-Vibrant-Shaders (TMVS) integrated ManiaPlanet D3D11 core
    bool tmvsEnabled = true;
    int  tmvsVrQuality = 1; // 0=Full, 1=Balanced VR, 2=Fast VR
    int  tmvsSmaaQuality = 2; // 0=Off, 1=Medium, 2=High, 3=Ultra
    bool tmvsAutoSuppressSharpenWithCas = true;
    // [EXP] VR-risky TMVS effects (all OFF by default; users opt in at their own risk)
    bool tmvsExpLensDrops = false;
    bool tmvsExpRoadReflections = false;
    bool tmvsExpVolumetricClouds = false;
    bool tmvsExpMotionBlur = false;
    bool tmvsExpDof = false;
    bool tmvsExpLensFlare = false;
    bool tmvsExpChromaticAberration = false;
    bool tmvsExpVignetteGrain = false;
    bool tmvsExpEngineTweaks = false;
    bool tmvsExpDebugView = false;

    // [EXP] Experimental Ray Tracing (OFF by default)
    int   rtxMode = VR_RTX_OFF;
    int   rtxQuality = 1;           // 0=Perf (1 SPP), 1=Balanced (2 SPP), 2=High (4 SPP)
    int   rtxReflectQuality = 1;    // 0=Low (RTX res), 1=Medium (1280p), 2=High (up to 1920p native)
    float rtxGiStrength = 1.00f;    // [0.0..2.0]
    float rtxReflectStrength = 1.00f; // [0.0..2.0]
    float rtxShadowStrength = 0.85f;  // [0.0..1.5]
    float rtxMaxRange = 64.0f;        // [24.0..128.0] m
    int   rtxDebugView = 0;           // Session-only preview: 0=Final, 1=Split A|B, 2=RT Refl, 3=RT GI, 4=RT Shadow/AO
    int   rtxStylePreset = VR_RTX_STYLE_PHOTOREAL; // 0=Classic, 1=Photoreal, 2=Cinematic Neon, 3=Custom
    float rtxClearcoat = 0.85f;       // [0.0..1.5]
    float rtxRoadSheen = 0.55f;       // [0.0..1.5]
    float rtxWetAsphalt = 0.00f;      // [0.0..1.5]
    float rtxLocalSpec = 0.70f;       // [0.0..2.0]
    float rtxFoliageGlow = 0.55f;     // [0.0..1.5]
    float rtxAtmoGlow = 0.25f;        // [0.0..1.5]
    bool  rtxWaterReflections = true; // 360-degree RT water reflections (DXR & Voxel GI)

    // Per-mode saved lighting look + random mode
    bool randomLookMode = false;
    std::map<std::string, ModeLookProfile> modeLooks;

    // Custom 3D VR Chat HUD + Peek HUD
    bool enableChatHud = true;
    bool chatAutoFade = true;
    float chatFadeSec = 10.0f;
    float chatOpacity = 0.88f;
    HudPanelPose chatPose = GetDefaultChatPose();
    int ctrlBindPeekHud = VR_CTRL_BTN_OFF;

    // ShootMania 3D Hit Direction Indicator & Hitmarker
    bool smEnableHitIndicator = true;

    // [EXP] Mixed Reality Passthrough Window (wheel / keyboard)
    bool enableMrPassthrough = false;
    bool mrPassthroughCockpitOnly = true;
    HudPanelPose mrPassthroughPose = GetDefaultPassthroughPose();
    float mrPassthroughHeight = 0.34f;
    float mrPassthroughFeather = 0.06f;
    float mrPassthroughOpacity = 1.00f;
    int ctrlBindPassthrough = VR_CTRL_BTN_OFF;

    // Quick Setup onboarding banner state
    bool quickSetupCompleted = false;

    int uiLanguage = VR_LANG_AUTO;
    bool uiSimpleMode = true; // true = clean Simple mode, false = All/Expert settings
    int menuCtrlCombo = VR_MENU_CTRL_BTN_A;
    int ctrlBindRecenter = VR_CTRL_BTN_L3;
    int ctrlBindPreset = VR_CTRL_BTN_R3;
    int ctrlBindHandedness = VR_CTRL_BTN_Y;
    KeyBind keybinds[HK_COUNT];

    std::string activeProfileKey = "Default";
    std::map<std::string, ModeCameraProfile> modeProfiles;
    bool hadSavedProfilesOnLoad = false;

    VRConfig() {
        InitDefaultKeybinds(keybinds);
        for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
            hudPanels[i] = GetDefaultHudPanelPose(i);
        }
        for (int i = 0; i < SM_HUD_PANEL_COUNT; ++i) {
            smHudPanels[i] = GetDefaultSmHudPanelPose(i, smHudPanelAnchor[i]);
        }
    }
};

inline std::atomic<bool>& GetDisableCarGlassReflectionsAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<bool>& GetFixCockpitAutoExposureAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<float>& GetCockpitExposureBiasAtomic() {
    static std::atomic<float> val{ 0.0f };
    return val;
}

inline std::atomic<bool>& GetFixDistantCarShadowsAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<float>& GetCarShadowDistScaleAtomic() {
    static std::atomic<float> val{ 2.5f };
    return val;
}

inline std::atomic<int>& GetActivePresetAtomic() {
    static std::atomic<int> val{ 0 };
    return val;
}

inline std::atomic<int>& GetStereoMethodAtomic() {
    static std::atomic<int> val{ VR_STEREO_DUAL_EYE };
    return val;
}

inline std::atomic<bool>& GetTmvsEnabledAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<bool>& GetEnableControllersAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<bool>& GetReuseDualEyePssmAtomic() {
    static std::atomic<bool> val{ true };
    return val;
}

inline std::atomic<int>& GetRtxModeAtomic() {
    static std::atomic<int> val{ VR_RTX_OFF };
    return val;
}

inline std::mutex& GetVRConfigMutex() {
    static std::mutex mtx;
    return mtx;
}

inline VRConfig& GetVRConfig() {
    static VRConfig cfg;
    return cfg;
}

inline const char* GetVRConfigPath() {
    static char s_path[MAX_PATH] = {};
    static bool s_init = false;
    if (!s_init) {
        char userProfile[MAX_PATH] = {};
        DWORD len = GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
        if (len > 0 && len < MAX_PATH - 40) {
            snprintf(s_path, sizeof(s_path), "%s\\Documents\\Maniaplanet\\tm2_vr.ini", userProfile);
        } else {
            snprintf(s_path, sizeof(s_path), "tm2_vr.ini");
        }
        s_init = true;
    }
    return s_path;
}

inline const char* GetCarProfilesExportPath() {
    static char s_path[MAX_PATH] = {};
    static bool s_init = false;
    if (!s_init) {
        char userProfile[MAX_PATH] = {};
        DWORD len = GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
        if (len > 0 && len < MAX_PATH - 48) {
            snprintf(s_path, sizeof(s_path), "%s\\Documents\\Maniaplanet\\cars_profiles.ini", userProfile);
        } else {
            snprintf(s_path, sizeof(s_path), "cars_profiles.ini");
        }
        s_init = true;
    }
    return s_path;
}

inline std::string SanitizeProfileKey(const char* raw) {
    if (!raw) return {};
    std::string res;
    res.reserve(64);
    bool prevUnderscore = true;
    for (const char* p = raw; *p != '\0' && res.size() < 64; ++p) {
        unsigned char uc = static_cast<unsigned char>(*p);
        bool allowed = (std::isalnum(uc) != 0) || uc == '.' || uc == '_' || uc == '@' || uc == '-';
        if (allowed) {
            if (uc == '_') {
                if (!prevUnderscore) {
                    res.push_back('_');
                    prevUnderscore = true;
                }
            } else {
                res.push_back(static_cast<char>(uc));
                prevUnderscore = false;
            }
        } else if (!prevUnderscore) {
            res.push_back('_');
            prevUnderscore = true;
        }
    }
    while (!res.empty() && res.back() == '_') {
        res.pop_back();
    }
    return res;
}

inline const char* GetPresetDisplayName(int idx) {
    switch (((idx % 5) + 5) % 5) {
        case 0:  return "Cockpit LHD (Left-Hand Drive)";
        case 1:  return "Cockpit RHD (Right-Hand Drive)";
        case 2:  return "Cockpit Center (Formula)";
        case 3:  return "Hood / Bonnet";
        default: return "Game Cam Default";
    }
}

inline HudPanelPose ClampHudPanelPose(const HudPanelPose& src) {
    HudPanelPose dst = src;
    dst.offX     = std::clamp(dst.offX, -1.5f, 1.5f);
    dst.offY     = std::clamp(dst.offY, -1.2f, 1.2f);
    dst.offZ     = std::clamp(dst.offZ, -2.5f, -0.25f);
    dst.pitchDeg = std::clamp(dst.pitchDeg, -75.0f, 75.0f);
    dst.yawDeg   = std::clamp(dst.yawDeg, -75.0f, 75.0f);
    dst.width    = std::clamp(dst.width, 0.16f, 1.00f);
    return dst;
}

inline void ResetHudPanelPlacementUnlocked(VRConfig& cfg, int panelIdx) {
    if (panelIdx < 0 || panelIdx >= HUD_PANEL_COUNT) return;
    cfg.hudPanels[panelIdx] = GetDefaultHudPanelPose(panelIdx);
}

inline void ResetAllHudPanelsPlacementUnlocked(VRConfig& cfg) {
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        cfg.hudPanels[i] = GetDefaultHudPanelPose(i);
    }
}

inline void ResetTelemetryPlacementUnlocked(VRConfig& cfg) {
    ResetHudPanelPlacementUnlocked(cfg, HUD_PANEL_SPEED);
}

inline void ResetWheelPlacementUnlocked(VRConfig& cfg) {
    cfg.wheelOffX = 0.00f;
    cfg.wheelOffY = -0.26f;
    cfg.wheelOffZ = -0.42f;
    cfg.wheelPitchDeg = 22.0f;
    cfg.wheelRadius = 0.165f;
}

inline HudPanelPose ClampMirrorPose(const HudPanelPose& src) {
    HudPanelPose dst = ClampHudPanelPose(src);
    dst.width = std::clamp(dst.width, 0.18f, 0.60f);
    return dst;
}

inline void ResetMirrorPlacementUnlocked(VRConfig& cfg) {
    cfg.mirrorPose = GetDefaultMirrorPose();
    cfg.mirrorCamOffX = 0.0f;
    cfg.mirrorCamOffY = 0.0f;
    cfg.mirrorCamOffZ = 0.0f;
    cfg.mirrorCamPitchDeg = -3.0f;
}

inline void ResetAllSmHudPanelsPlacementUnlocked(VRConfig& cfg) {
    for (int i = 0; i < SM_HUD_PANEL_COUNT; ++i) {
        const int anchor = std::clamp(cfg.smHudPanelAnchor[i], 0, SM_HUD_ANCHOR_COUNT - 1);
        cfg.smHudPanelAnchor[i] = anchor;
        cfg.smHudPanels[i] = GetDefaultSmHudPanelPose(i, anchor);
    }
}

inline void ApplyProfileToConfigUnlocked(VRConfig& cfg, const ModeCameraProfile& prof) {
    int p = std::clamp(prof.presetIndex, 0, 4);
    cfg.presetIndex = p;
    cfg.lastCockpitPreset = IsCockpitCameraPreset(p) ? p : std::clamp(prof.lastCockpitPreset, 0, 2);
    cfg.horizonLock = std::clamp(prof.horizonLock, 0.0f, 1.0f);
    cfg.offsetX = prof.offsetX[p];
    cfg.offsetY = prof.offsetY[p];
    cfg.offsetZ = prof.offsetZ[p];

    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        cfg.hudPanels[i] = ClampHudPanelPose(prof.hudPanels[i]);
    }

    cfg.wheelOffX = std::clamp(prof.wheelOffX, -0.8f, 0.8f);
    cfg.wheelOffY = std::clamp(prof.wheelOffY, -0.8f, 0.4f);
    cfg.wheelOffZ = std::clamp(prof.wheelOffZ, -0.95f, -0.18f);
    cfg.wheelPitchDeg = std::clamp(prof.wheelPitchDeg, -20.0f, 70.0f);
    cfg.wheelRadius = std::clamp(prof.wheelRadius, 0.10f, 0.28f);
    cfg.mirrorPose = ClampMirrorPose(prof.mirrorPose);
    cfg.mirrorCamOffX = std::clamp(prof.mirrorCamOffX, -1.5f, 1.5f);
    cfg.mirrorCamOffY = std::clamp(prof.mirrorCamOffY, -1.2f, 2.5f);
    cfg.mirrorCamOffZ = std::clamp(prof.mirrorCamOffZ, -3.5f, 2.5f);
    cfg.mirrorCamPitchDeg = std::clamp(prof.mirrorCamPitchDeg, -30.0f, 30.0f);
}

inline void SyncActiveProfileFromConfigUnlocked(VRConfig& cfg) {
    if (cfg.activeProfileKey.empty()) {
        cfg.activeProfileKey = "Default";
    }
    int p = std::clamp(cfg.presetIndex, 0, 4);
    cfg.presetIndex = p;
    if (IsCockpitCameraPreset(p)) {
        cfg.lastCockpitPreset = p;
    } else {
        cfg.lastCockpitPreset = std::clamp(cfg.lastCockpitPreset, 0, 2);
    }
    ModeCameraProfile& prof = cfg.modeProfiles[cfg.activeProfileKey];
    prof.presetIndex = p;
    prof.lastCockpitPreset = cfg.lastCockpitPreset;
    prof.horizonLock = std::clamp(cfg.horizonLock, 0.0f, 1.0f);
    prof.offsetX[p] = cfg.offsetX;
    prof.offsetY[p] = cfg.offsetY;
    prof.offsetZ[p] = cfg.offsetZ;

    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        prof.hudPanels[i] = ClampHudPanelPose(cfg.hudPanels[i]);
    }

    prof.wheelOffX = std::clamp(cfg.wheelOffX, -0.8f, 0.8f);
    prof.wheelOffY = std::clamp(prof.wheelOffY, -0.8f, 0.4f);
    prof.wheelOffZ = std::clamp(cfg.wheelOffZ, -0.95f, -0.18f);
    prof.wheelPitchDeg = std::clamp(cfg.wheelPitchDeg, -20.0f, 70.0f);
    prof.wheelRadius = std::clamp(cfg.wheelRadius, 0.10f, 0.28f);
    prof.mirrorPose = ClampMirrorPose(cfg.mirrorPose);
    prof.mirrorCamOffX = std::clamp(cfg.mirrorCamOffX, -1.5f, 1.5f);
    prof.mirrorCamOffY = std::clamp(cfg.mirrorCamOffY, -1.2f, 2.5f);
    prof.mirrorCamOffZ = std::clamp(cfg.mirrorCamOffZ, -3.5f, 2.5f);
    prof.mirrorCamPitchDeg = std::clamp(cfg.mirrorCamPitchDeg, -30.0f, 30.0f);
}

inline void WriteHudPanelIni(FILE* f, int idx, const HudPanelPose& p) {
    if (idx == HUD_PANEL_SPEED) {
        fprintf(f, "telemetryOffX=%.3f\n", p.offX);
        fprintf(f, "telemetryOffY=%.3f\n", p.offY);
        fprintf(f, "telemetryOffZ=%.3f\n", p.offZ);
        fprintf(f, "telemetryPitchDeg=%.2f\n", p.pitchDeg);
        fprintf(f, "telemetryYawDeg=%.2f\n", p.yawDeg);
        fprintf(f, "telemetryWidth=%.3f\n", p.width);
    } else {
        fprintf(f, "hudPanel%d_offX=%.3f\n", idx, p.offX);
        fprintf(f, "hudPanel%d_offY=%.3f\n", idx, p.offY);
        fprintf(f, "hudPanel%d_offZ=%.3f\n", idx, p.offZ);
        fprintf(f, "hudPanel%d_pitch=%.2f\n", idx, p.pitchDeg);
        fprintf(f, "hudPanel%d_yaw=%.2f\n", idx, p.yawDeg);
        fprintf(f, "hudPanel%d_width=%.3f\n", idx, p.width);
    }
}

inline float ReadIniFloat(const char* section, const char* key, float defVal, const char* path) {
    char defStr[32] = {};
    char outStr[64] = {};
    snprintf(defStr, sizeof(defStr), "%.6f", defVal);
    GetPrivateProfileStringA(section, key, defStr, outStr, sizeof(outStr), path);
    char* endPtr = nullptr;
    float v = strtof(outStr, &endPtr);
    if (endPtr == outStr) return defVal;
    return v;
}

inline HudPanelPose ReadHudPanelIni(const char* section, int idx, const HudPanelPose& defVal, const char* path) {
    HudPanelPose out = defVal;
    if (idx == HUD_PANEL_SPEED) {
        out.offX     = ReadIniFloat(section, "telemetryOffX", defVal.offX, path);
        out.offY     = ReadIniFloat(section, "telemetryOffY", defVal.offY, path);
        out.offZ     = ReadIniFloat(section, "telemetryOffZ", defVal.offZ, path);
        out.pitchDeg = ReadIniFloat(section, "telemetryPitchDeg", defVal.pitchDeg, path);
        out.yawDeg   = ReadIniFloat(section, "telemetryYawDeg", defVal.yawDeg, path);
        out.width    = ReadIniFloat(section, "telemetryWidth", defVal.width, path);
    } else {
        char kX[32], kY[32], kZ[32], kP[32], kYaw[32], kW[32];
        snprintf(kX, sizeof(kX), "hudPanel%d_offX", idx);
        snprintf(kY, sizeof(kY), "hudPanel%d_offY", idx);
        snprintf(kZ, sizeof(kZ), "hudPanel%d_offZ", idx);
        snprintf(kP, sizeof(kP), "hudPanel%d_pitch", idx);
        snprintf(kYaw, sizeof(kYaw), "hudPanel%d_yaw", idx);
        snprintf(kW, sizeof(kW), "hudPanel%d_width", idx);
        out.offX     = ReadIniFloat(section, kX, defVal.offX, path);
        out.offY     = ReadIniFloat(section, kY, defVal.offY, path);
        out.offZ     = ReadIniFloat(section, kZ, defVal.offZ, path);
        out.pitchDeg = ReadIniFloat(section, kP, defVal.pitchDeg, path);
        out.yawDeg   = ReadIniFloat(section, kYaw, defVal.yawDeg, path);
        out.width    = ReadIniFloat(section, kW, defVal.width, path);
    }
    return ClampHudPanelPose(out);
}

inline void WriteModeProfileSectionIni(FILE* f, const char* key, const ModeCameraProfile& prof) {
    if (!f || !key || key[0] == '\0') return;
    fprintf(f, "\n[Profile.%s]\n", key);
    fprintf(f, "presetIndex=%d\n", std::clamp(prof.presetIndex, 0, 4));
    const int safeLastCockpit = IsCockpitCameraPreset(prof.presetIndex)
        ? prof.presetIndex
        : std::clamp(prof.lastCockpitPreset, 0, 2);
    fprintf(f, "lastCockpitPreset=%d\n", safeLastCockpit);
    fprintf(f, "horizonLock=%.3f\n", std::clamp(prof.horizonLock, 0.0f, 1.0f));
    for (int i = 0; i < 5; ++i) {
        fprintf(f, "p%d_offsetX=%.3f\n", i, prof.offsetX[i]);
        fprintf(f, "p%d_offsetY=%.3f\n", i, prof.offsetY[i]);
        fprintf(f, "p%d_offsetZ=%.3f\n", i, prof.offsetZ[i]);
    }
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        WriteHudPanelIni(f, i, ClampHudPanelPose(prof.hudPanels[i]));
    }
    fprintf(f, "wheelOffX=%.3f\n", prof.wheelOffX);
    fprintf(f, "wheelOffY=%.3f\n", prof.wheelOffY);
    fprintf(f, "wheelOffZ=%.3f\n", prof.wheelOffZ);
    fprintf(f, "wheelPitchDeg=%.2f\n", prof.wheelPitchDeg);
    fprintf(f, "wheelRadius=%.3f\n", prof.wheelRadius);
    const HudPanelPose mp = ClampMirrorPose(prof.mirrorPose);
    fprintf(f, "mirrorOffX=%.3f\n", mp.offX);
    fprintf(f, "mirrorOffY=%.3f\n", mp.offY);
    fprintf(f, "mirrorOffZ=%.3f\n", mp.offZ);
    fprintf(f, "mirrorPitchDeg=%.2f\n", mp.pitchDeg);
    fprintf(f, "mirrorYawDeg=%.2f\n", mp.yawDeg);
    fprintf(f, "mirrorWidth=%.3f\n", mp.width);
    fprintf(f, "mirrorCamOffX=%.3f\n", std::clamp(prof.mirrorCamOffX, -1.5f, 1.5f));
    fprintf(f, "mirrorCamOffY=%.3f\n", std::clamp(prof.mirrorCamOffY, -1.2f, 2.5f));
    fprintf(f, "mirrorCamOffZ=%.3f\n", std::clamp(prof.mirrorCamOffZ, -3.5f, 2.5f));
    fprintf(f, "mirrorCamPitchDeg=%.2f\n", std::clamp(prof.mirrorCamPitchDeg, -30.0f, 30.0f));
}

inline ModeCameraProfile ReadModeProfileSectionIni(const char* section, const VRConfig& defCfg, const char* path) {
    ModeCameraProfile prof{};
    prof.presetIndex = std::clamp(
        static_cast<int>(GetPrivateProfileIntA(section, "presetIndex", defCfg.presetIndex, path)), 0, 4);
    const int defLastCockpit = IsCockpitCameraPreset(prof.presetIndex)
        ? prof.presetIndex
        : std::clamp(defCfg.lastCockpitPreset, 0, 2);
    prof.lastCockpitPreset = std::clamp(
        static_cast<int>(GetPrivateProfileIntA(section, "lastCockpitPreset", defLastCockpit, path)), 0, 2);
    prof.horizonLock = std::clamp(ReadIniFloat(section, "horizonLock", defCfg.horizonLock, path), 0.0f, 1.0f);
    for (int i = 0; i < 5; ++i) {
        char kx[24], ky[24], kz[24];
        snprintf(kx, sizeof(kx), "p%d_offsetX", i);
        snprintf(ky, sizeof(ky), "p%d_offsetY", i);
        snprintf(kz, sizeof(kz), "p%d_offsetZ", i);
        prof.offsetX[i] = std::clamp(ReadIniFloat(section, kx, 0.0f, path), -2.5f, 2.5f);
        prof.offsetY[i] = std::clamp(ReadIniFloat(section, ky, 0.0f, path), -2.0f, 5.0f);
        prof.offsetZ[i] = std::clamp(ReadIniFloat(section, kz, 0.0f, path), -10.0f, 5.0f);
    }
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        prof.hudPanels[i] = ReadHudPanelIni(section, i, defCfg.hudPanels[i], path);
    }
    prof.wheelOffX = std::clamp(ReadIniFloat(section, "wheelOffX", defCfg.wheelOffX, path), -0.8f, 0.8f);
    prof.wheelOffY = std::clamp(ReadIniFloat(section, "wheelOffY", defCfg.wheelOffY, path), -0.8f, 0.4f);
    prof.wheelOffZ = std::clamp(ReadIniFloat(section, "wheelOffZ", defCfg.wheelOffZ, path), -0.95f, -0.18f);
    prof.wheelPitchDeg = std::clamp(ReadIniFloat(section, "wheelPitchDeg", defCfg.wheelPitchDeg, path), -20.0f, 70.0f);
    prof.wheelRadius = std::clamp(ReadIniFloat(section, "wheelRadius", defCfg.wheelRadius, path), 0.10f, 0.28f);
    HudPanelPose mp = defCfg.mirrorPose;
    mp.offX     = ReadIniFloat(section, "mirrorOffX", defCfg.mirrorPose.offX, path);
    mp.offY     = ReadIniFloat(section, "mirrorOffY", defCfg.mirrorPose.offY, path);
    mp.offZ     = ReadIniFloat(section, "mirrorOffZ", defCfg.mirrorPose.offZ, path);
    mp.pitchDeg = ReadIniFloat(section, "mirrorPitchDeg", defCfg.mirrorPose.pitchDeg, path);
    mp.yawDeg   = ReadIniFloat(section, "mirrorYawDeg", defCfg.mirrorPose.yawDeg, path);
    mp.width    = ReadIniFloat(section, "mirrorWidth", defCfg.mirrorPose.width, path);
    prof.mirrorPose = ClampMirrorPose(mp);
    prof.mirrorCamOffX = std::clamp(ReadIniFloat(section, "mirrorCamOffX", defCfg.mirrorCamOffX, path), -1.5f, 1.5f);
    prof.mirrorCamOffY = std::clamp(ReadIniFloat(section, "mirrorCamOffY", defCfg.mirrorCamOffY, path), -1.2f, 2.5f);
    prof.mirrorCamOffZ = std::clamp(ReadIniFloat(section, "mirrorCamOffZ", defCfg.mirrorCamOffZ, path), -3.5f, 2.5f);
    prof.mirrorCamPitchDeg = std::clamp(ReadIniFloat(section, "mirrorCamPitchDeg", defCfg.mirrorCamPitchDeg, path), -30.0f, 30.0f);
    return prof;
}

inline void SaveVRConfigUnlocked(const VRConfig& cfg) {
    const char* path = GetVRConfigPath();
    FILE* f = nullptr;
    if (fopen_s(&f, path, "w") != 0 || !f) {
        LOG("WARNING: Could not write config file %s", path);
        return;
    }
    fprintf(f, "[VR]\n");
    fprintf(f, "configVersion=%d\n", cfg.configVersion);
    fprintf(f, "forceMode=%d\n", cfg.forceMode);
    fprintf(f, "stereoMethod=%d\n", std::clamp(cfg.stereoMethod, 0, VR_STEREO_COUNT - 1));
    fprintf(f, "presetIndex=%d\n", cfg.presetIndex);
    fprintf(f, "cockpitLateral=%.3f\n", cfg.cockpitLateral);
    fprintf(f, "cockpitHeight=%.3f\n", cfg.cockpitHeight);
    fprintf(f, "cockpitForward=%.3f\n", cfg.cockpitForward);
    fprintf(f, "hoodHeight=%.3f\n", cfg.hoodHeight);
    fprintf(f, "hoodForward=%.3f\n", cfg.hoodForward);
    fprintf(f, "offsetX=%.3f\n", cfg.offsetX);
    fprintf(f, "offsetY=%.3f\n", cfg.offsetY);
    fprintf(f, "offsetZ=%.3f\n", cfg.offsetZ);
    fprintf(f, "worldScale=%.3f\n", cfg.worldScale);
    fprintf(f, "ipdScale=%.3f\n", cfg.ipdScale);
    fprintf(f, "horizonLock=%.3f\n", cfg.horizonLock);
    fprintf(f, "adaptiveHorizon=%d\n", cfg.adaptiveHorizon ? 1 : 0);
    fprintf(f, "nearZ=%.3f\n", cfg.nearZ);
    fprintf(f, "quadDistance=%.3f\n", cfg.quadDistance);
    fprintf(f, "quadWidth=%.3f\n", cfg.quadWidth);
    fprintf(f, "quadHeightOffset=%.3f\n", cfg.quadHeightOffset);
    fprintf(f, "screenCurveDeg=%.1f\n", std::clamp(cfg.screenCurveDeg, 0.0f, 70.0f));
    fprintf(f, "hudDistance=%.3f\n", cfg.hudDistance);
    fprintf(f, "hudWidth=%.3f\n", cfg.hudWidth);
    fprintf(f, "hudHeightOffset=%.3f\n", cfg.hudHeightOffset);
    fprintf(f, "hud2dOpacity=%.2f\n", std::clamp(cfg.hud2dOpacity, 0.20f, 1.00f));
    fprintf(f, "hudHeadLocked=%d\n", cfg.hudHeadLocked ? 1 : 0);
    fprintf(f, "showCursor=%d\n", cfg.showCursor ? 1 : 0);
    fprintf(f, "disableVsync=%d\n", cfg.disableVsync ? 1 : 0);
    fprintf(f, "nativeVrResolution=%d\n", cfg.nativeVrResolution ? 1 : 0);
    fprintf(f, "vrResolutionScale=%.3f\n", cfg.vrResolutionScale);
    fprintf(f, "vrSquareAspectRender=%d\n", cfg.vrSquareAspectRender ? 1 : 0);
    fprintf(f, "reuseDualEyePssm=%d\n", cfg.reuseDualEyePssm ? 1 : 0);
    fprintf(f, "desktopMirrorMode=%d\n", std::clamp(cfg.desktopMirrorMode, 0, VR_MIRROR_COUNT - 1));
    fprintf(f, "desktopMirrorZoom=%.3f\n", std::clamp(cfg.desktopMirrorZoom, 1.00f, 1.40f));
    fprintf(f, "desktopMirrorCrop16x9=%d\n", cfg.desktopMirrorCrop16x9 ? 1 : 0);
    fprintf(f, "hideMenuOnMirror=%d\n", cfg.hideMenuOnMirror ? 1 : 0);
    fprintf(f, "casSharpening=%.3f\n", std::clamp(cfg.casSharpening, 0.0f, 1.0f));
    fprintf(f, "vrUpscalerMode=%d\n", std::clamp(cfg.vrUpscalerMode, 0, VR_UPSCALE_COUNT - 1));
    fprintf(f, "fovCropScale=%.3f\n", std::clamp(cfg.fovCropScale, 0.70f, 1.00f));
    fprintf(f, "enableXrDepthSubmit=%d\n", cfg.enableXrDepthSubmit ? 1 : 0);
    fprintf(f, "enableControllers=%d\n", cfg.enableControllers ? 1 : 0);
    fprintf(f, "controllerProfile=%d\n", std::clamp(cfg.controllerProfile, 0, VR_CTRL_PROF_COUNT - 1));
    fprintf(f, "stickDeadzone=%.3f\n", cfg.stickDeadzone);
    fprintf(f, "steerNonLinearity=%.2f\n", std::clamp(cfg.steerNonLinearity, 1.00f, 2.50f));
    fprintf(f, "steerCap=%.2f\n", std::clamp(cfg.steerCap, 0.20f, 1.00f));
    fprintf(f, "disableCarGlassReflections=%d\n", cfg.disableCarGlassReflections ? 1 : 0);
    fprintf(f, "fixCockpitAutoExposure=%d\n", cfg.fixCockpitAutoExposure ? 1 : 0);
    fprintf(f, "cockpitExposureBias=%.2f\n", std::clamp(cfg.cockpitExposureBias, -1.5f, 1.5f));
    fprintf(f, "fixDistantCarShadows=%d\n", cfg.fixDistantCarShadows ? 1 : 0);
    fprintf(f, "carShadowDistScale=%.2f\n", std::clamp(cfg.carShadowDistScale, 1.0f, 4.0f));
    fprintf(f, "showControllersInMenu=%d\n", cfg.showControllersInMenu ? 1 : 0);
    fprintf(f, "smAimMode=%d\n", cfg.smAimMode);
    fprintf(f, "smTurnMode=%d\n", cfg.smTurnMode);
    fprintf(f, "smSmoothTurnSpeed=%.1f\n", cfg.smSmoothTurnSpeed);
    fprintf(f, "smMoveBasis=%d\n", cfg.smMoveBasis);
    fprintf(f, "smShowAimLaser=%d\n", cfg.smShowAimLaser ? 1 : 0);
    fprintf(f, "smShowOriginalBody=%d\n", cfg.smShowOriginalBody ? 1 : 0);
    fprintf(f, "smHideTorsoInFp=%d\n", cfg.smHideTorsoInFp ? 1 : 0);
    fprintf(f, "smBindShoot=%d\n", std::clamp(cfg.smBindShoot, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindAction=%d\n", std::clamp(cfg.smBindAction, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindJump=%d\n", std::clamp(cfg.smBindJump, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindSlot1=%d\n", std::clamp(cfg.smBindSlot1, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindSlot2=%d\n", std::clamp(cfg.smBindSlot2, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindSlot3=%d\n", std::clamp(cfg.smBindSlot3, 0, SM_BTN_COUNT - 1));
    fprintf(f, "smBindSlot4=%d\n", std::clamp(cfg.smBindSlot4, 0, SM_BTN_COUNT - 1));
    fprintf(f, "SmEnableWeaponRecoil=%d\n", cfg.smEnableWeaponRecoil ? 1 : 0);
    fprintf(f, "SmRecoilStrength=%.3f\n", std::clamp(cfg.smRecoilStrength, 0.0f, 1.50f));
    fprintf(f, "SmEnableCombatHaptics=%d\n", cfg.smEnableCombatHaptics ? 1 : 0);
    fprintf(f, "SmCombatHapticsStrength=%.3f\n", std::clamp(cfg.smCombatHapticsStrength, 0.0f, 1.50f));
    fprintf(f, "SmEnableJetpackHitHaptics=%d\n", cfg.smEnableJetpackHitHaptics ? 1 : 0);
    fprintf(f, "SmHideStandardHud=%d\n", cfg.smHideStandardHud ? 1 : 0);
    fprintf(f, "SmHudMinimalStyle=%d\n", cfg.smHudMinimalStyle ? 1 : 0);
    fprintf(f, "SmHudOpacity=%.3f\n", std::clamp(cfg.smHudOpacity, 0.0f, 1.0f));
    for (int i = 0; i < SM_HUD_PANEL_COUNT; ++i) {
        const int anchor = std::clamp(cfg.smHudPanelAnchor[i], 0, SM_HUD_ANCHOR_COUNT - 1);
        const HudPanelPose hp = ClampSmHudPanelPose(cfg.smHudPanels[i], anchor);
        fprintf(f, "SmHudPanel%dEnabled=%d\n", i, cfg.smHudPanelEnabled[i] ? 1 : 0);
        fprintf(f, "SmHudPanel%dAnchor=%d\n", i, anchor);
        fprintf(f, "SmHudPanel%dOffX=%.3f\n", i, hp.offX);
        fprintf(f, "SmHudPanel%dOffY=%.3f\n", i, hp.offY);
        fprintf(f, "SmHudPanel%dOffZ=%.3f\n", i, hp.offZ);
        fprintf(f, "SmHudPanel%dPitchDeg=%.2f\n", i, hp.pitchDeg);
        fprintf(f, "SmHudPanel%dYawDeg=%.2f\n", i, hp.yawDeg);
        fprintf(f, "SmHudPanel%dWidth=%.3f\n", i, hp.width);
    }
    fprintf(f, "enableEditorVR=%d\n", cfg.enableEditorVR ? 1 : 0);
    fprintf(f, "editorUiMode=%d\n", std::clamp(cfg.editorUiMode, 0, 3));
    fprintf(f, "painterUiMode=%d\n", std::clamp(cfg.painterUiMode, 0, 3));
    fprintf(f, "meshUiMode=%d\n", std::clamp(cfg.meshUiMode, 0, 3));
    fprintf(f, "editorUiDistance=%.3f\n", cfg.editorUiDistance);
    fprintf(f, "editorUiWidth=%.3f\n", cfg.editorUiWidth);
    fprintf(f, "editorMapWorldScale=%.3f\n", cfg.editorMapWorldScale);
    fprintf(f, "driveSteerMode=%d\n", std::clamp(cfg.driveSteerMode, 0, 1));
    fprintf(f, "airWheelRangeDeg=%.1f\n", cfg.airWheelRangeDeg);
    fprintf(f, "airWheelLinearity=%.3f\n", cfg.airWheelLinearity);
    fprintf(f, "airWheelFfb=%d\n", cfg.airWheelFfb ? 1 : 0);
    fprintf(f, "airWheelStickyGrip=%d\n", cfg.airWheelStickyGrip ? 1 : 0);
    fprintf(f, "airWheelLedStrip=%d\n", cfg.airWheelLedStrip ? 1 : 0);
    fprintf(f, "airWheelShowHands=%d\n", cfg.airWheelShowHands ? 1 : 0);
    fprintf(f, "airWheelHandPitchDeg=%.2f\n", std::clamp(cfg.airWheelHandPitchDeg, -90.0f, 90.0f));
    fprintf(f, "airWheelHandYawDeg=%.2f\n", std::clamp(cfg.airWheelHandYawDeg, -90.0f, 90.0f));
    fprintf(f, "airWheelHandRollDeg=%.2f\n", std::clamp(cfg.airWheelHandRollDeg, -180.0f, 180.0f));
    fprintf(f, "wheelOffX=%.3f\n", cfg.wheelOffX);
    fprintf(f, "wheelOffY=%.3f\n", cfg.wheelOffY);
    fprintf(f, "wheelOffZ=%.3f\n", cfg.wheelOffZ);
    fprintf(f, "wheelPitchDeg=%.2f\n", cfg.wheelPitchDeg);
    fprintf(f, "wheelRadius=%.3f\n", cfg.wheelRadius);
    fprintf(f, "hideStandardRaceHud=%d\n", cfg.hideStandardRaceHud ? 1 : 0);
    fprintf(f, "cockpitOnlyWheelAndHud=%d\n", cfg.cockpitOnlyWheelAndHud ? 1 : 0);
    fprintf(f, "autoRestoreHudOutsideCockpit=%d\n", cfg.autoRestoreHudOutsideCockpit ? 1 : 0);
    fprintf(f, "enableTelemetryHud=%d\n", cfg.hudPanelEnabled[HUD_PANEL_SPEED] ? 1 : 0);
    for (int i = 1; i < HUD_PANEL_COUNT; ++i) {
        fprintf(f, "hudPanel%d_enabled=%d\n", i, cfg.hudPanelEnabled[i] ? 1 : 0);
    }
    fprintf(f, "hudPanelOpacity=%.3f\n", std::clamp(cfg.hudPanelOpacity, 0.0f, 1.0f));
    fprintf(f, "hudMinimalStyle=%d\n", cfg.hudMinimalStyle ? 1 : 0);
    fprintf(f, "showPerfStats=%d\n", cfg.showPerfStats ? 1 : 0);
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        WriteHudPanelIni(f, i, ClampHudPanelPose(cfg.hudPanels[i]));
    }
    fprintf(f, "enableDrivingHaptics=%d\n", cfg.enableDrivingHaptics ? 1 : 0);
    fprintf(f, "drivingHapticsStrength=%.3f\n", cfg.drivingHapticsStrength);
    fprintf(f, "ffbSurfaceGain=%.3f\n", std::clamp(cfg.ffbSurfaceGain, 0.0f, 2.0f));
    fprintf(f, "ffbDriftGain=%.3f\n", std::clamp(cfg.ffbDriftGain, 0.0f, 2.0f));
    fprintf(f, "ffbImpactGain=%.3f\n", std::clamp(cfg.ffbImpactGain, 0.0f, 2.0f));
    fprintf(f, "ffbShiftTurboGain=%.3f\n", std::clamp(cfg.ffbShiftTurboGain, 0.0f, 2.0f));
    fprintf(f, "comfortVignette=%d\n", std::clamp(cfg.comfortVignette, 0, 3));
    fprintf(f, "comfortFadeTransitions=%d\n", cfg.comfortFadeTransitions ? 1 : 0);
    fprintf(f, "gForceHeadStrength=%.3f\n", std::clamp(cfg.gForceHeadStrength, 0.0f, 1.0f));
    fprintf(f, "lookToApexStrength=%.3f\n", std::clamp(cfg.lookToApexStrength, 0.0f, 1.0f));
    fprintf(f, "enableHapticRaceCues=%d\n", cfg.enableHapticRaceCues ? 1 : 0);
    fprintf(f, "enableRearviewMirror=%d\n", cfg.enableRearviewMirror ? 1 : 0);
    fprintf(f, "rearMirrorRefreshDiv=%d\n", std::clamp(cfg.rearMirrorRefreshDiv, 1, 3));
    {
        const HudPanelPose mp = ClampMirrorPose(cfg.mirrorPose);
        fprintf(f, "mirrorOffX=%.3f\n", mp.offX);
        fprintf(f, "mirrorOffY=%.3f\n", mp.offY);
        fprintf(f, "mirrorOffZ=%.3f\n", mp.offZ);
        fprintf(f, "mirrorPitchDeg=%.2f\n", mp.pitchDeg);
        fprintf(f, "mirrorYawDeg=%.2f\n", mp.yawDeg);
        fprintf(f, "mirrorWidth=%.3f\n", mp.width);
    }
    fprintf(f, "mirrorCamOffX=%.3f\n", std::clamp(cfg.mirrorCamOffX, -1.5f, 1.5f));
    fprintf(f, "mirrorCamOffY=%.3f\n", std::clamp(cfg.mirrorCamOffY, -1.2f, 2.5f));
    fprintf(f, "mirrorCamOffZ=%.3f\n", std::clamp(cfg.mirrorCamOffZ, -3.5f, 2.5f));
    fprintf(f, "mirrorCamPitchDeg=%.2f\n", std::clamp(cfg.mirrorCamPitchDeg, -30.0f, 30.0f));
    fprintf(f, "enableTabletopReplay=%d\n", cfg.enableTabletopReplay ? 1 : 0);
    fprintf(f, "tabletopReplayScale=%.2f\n", std::clamp(cfg.tabletopReplayScale, 2.0f, 40.0f));
    fprintf(f, "showEditorHints=%d\n", cfg.showEditorHints ? 1 : 0);
    fprintf(f, "uiLanguage=%d\n", std::clamp(cfg.uiLanguage, 0, 2));
    fprintf(f, "uiSimpleMode=%d\n", cfg.uiSimpleMode ? 1 : 0);
    fprintf(f, "menuCtrlCombo=%d\n", std::clamp(cfg.menuCtrlCombo, 0, VR_MENU_CTRL_COUNT - 1));
    fprintf(f, "ctrlBindRecenter=%d\n", std::clamp(cfg.ctrlBindRecenter, 0, VR_CTRL_BTN_COUNT - 1));
    fprintf(f, "ctrlBindPreset=%d\n", std::clamp(cfg.ctrlBindPreset, 0, VR_CTRL_BTN_COUNT - 1));
    fprintf(f, "ctrlBindHandedness=%d\n", std::clamp(cfg.ctrlBindHandedness, 0, VR_CTRL_BTN_COUNT - 1));
    fprintf(f, "ctrlBindPeekHud=%d\n", std::clamp(cfg.ctrlBindPeekHud, 0, VR_CTRL_BTN_COUNT - 1));
    fprintf(f, "ctrlBindPassthrough=%d\n", std::clamp(cfg.ctrlBindPassthrough, 0, VR_CTRL_BTN_COUNT - 1));
    fprintf(f, "quickSetupCompleted=%d\n", cfg.quickSetupCompleted ? 1 : 0);
    fprintf(f, "randomLookMode=%d\n", cfg.randomLookMode ? 1 : 0);
    fprintf(f, "enableChatHud=%d\n", cfg.enableChatHud ? 1 : 0);
    fprintf(f, "chatAutoFade=%d\n", cfg.chatAutoFade ? 1 : 0);
    fprintf(f, "chatFadeSec=%.1f\n", std::clamp(cfg.chatFadeSec, 3.0f, 60.0f));
    fprintf(f, "chatOpacity=%.2f\n", std::clamp(cfg.chatOpacity, 0.25f, 1.00f));
    {
        const HudPanelPose cp = ClampHudPanelPose(cfg.chatPose);
        fprintf(f, "chatOffX=%.3f\n", cp.offX);
        fprintf(f, "chatOffY=%.3f\n", cp.offY);
        fprintf(f, "chatOffZ=%.3f\n", cp.offZ);
        fprintf(f, "chatPitchDeg=%.2f\n", cp.pitchDeg);
        fprintf(f, "chatYawDeg=%.2f\n", cp.yawDeg);
        fprintf(f, "chatWidth=%.3f\n", cp.width);
    }
    fprintf(f, "smEnableHitIndicator=%d\n", cfg.smEnableHitIndicator ? 1 : 0);
    fprintf(f, "enableMrPassthrough=%d\n", cfg.enableMrPassthrough ? 1 : 0);
    fprintf(f, "mrPassthroughCockpitOnly=%d\n", cfg.mrPassthroughCockpitOnly ? 1 : 0);
    {
        const HudPanelPose pp = ClampHudPanelPose(cfg.mrPassthroughPose);
        fprintf(f, "mrPtOffX=%.3f\n", pp.offX);
        fprintf(f, "mrPtOffY=%.3f\n", pp.offY);
        fprintf(f, "mrPtOffZ=%.3f\n", pp.offZ);
        fprintf(f, "mrPtPitchDeg=%.2f\n", pp.pitchDeg);
        fprintf(f, "mrPtYawDeg=%.2f\n", pp.yawDeg);
        fprintf(f, "mrPtWidth=%.3f\n", pp.width);
    }
    fprintf(f, "mrPassthroughHeight=%.3f\n", std::clamp(cfg.mrPassthroughHeight, 0.12f, 0.85f));
    fprintf(f, "mrPassthroughFeather=%.3f\n", std::clamp(cfg.mrPassthroughFeather, 0.01f, 0.20f));
    fprintf(f, "mrPassthroughOpacity=%.2f\n", std::clamp(cfg.mrPassthroughOpacity, 0.20f, 1.00f));
    GetDisableCarGlassReflectionsAtomic().store(cfg.disableCarGlassReflections, std::memory_order_relaxed);
    GetFixCockpitAutoExposureAtomic().store(cfg.fixCockpitAutoExposure, std::memory_order_relaxed);
    GetCockpitExposureBiasAtomic().store(std::clamp(cfg.cockpitExposureBias, -1.5f, 1.5f), std::memory_order_relaxed);
    GetFixDistantCarShadowsAtomic().store(cfg.fixDistantCarShadows, std::memory_order_relaxed);
    GetCarShadowDistScaleAtomic().store(std::clamp(cfg.carShadowDistScale, 1.0f, 4.0f), std::memory_order_relaxed);
    GetActivePresetAtomic().store(cfg.presetIndex, std::memory_order_relaxed);
    GetStereoMethodAtomic().store(std::clamp(cfg.stereoMethod, 0, VR_STEREO_COUNT - 1), std::memory_order_relaxed);
    GetTmvsEnabledAtomic().store(cfg.tmvsEnabled, std::memory_order_relaxed);
    GetEnableControllersAtomic().store(cfg.enableControllers, std::memory_order_relaxed);
    GetReuseDualEyePssmAtomic().store(cfg.reuseDualEyePssm, std::memory_order_relaxed);
    GetRtxModeAtomic().store(std::clamp(cfg.rtxMode, 0, VR_RTX_COUNT - 1), std::memory_order_relaxed);

    fprintf(f, "\n[TMVS]\n");
    fprintf(f, "enabled=%d\n", cfg.tmvsEnabled ? 1 : 0);
    fprintf(f, "vrQuality=%d\n", std::clamp(cfg.tmvsVrQuality, 0, 2));
    fprintf(f, "smaaQuality=%d\n", std::clamp(cfg.tmvsSmaaQuality, 0, 3));
    fprintf(f, "autoSuppressSharpenWithCas=%d\n", cfg.tmvsAutoSuppressSharpenWithCas ? 1 : 0);
    fprintf(f, "expLensDrops=%d\n", cfg.tmvsExpLensDrops ? 1 : 0);
    fprintf(f, "expRoadReflections=%d\n", cfg.tmvsExpRoadReflections ? 1 : 0);
    fprintf(f, "expVolumetricClouds=%d\n", cfg.tmvsExpVolumetricClouds ? 1 : 0);
    fprintf(f, "expMotionBlur=%d\n", cfg.tmvsExpMotionBlur ? 1 : 0);
    fprintf(f, "expDof=%d\n", cfg.tmvsExpDof ? 1 : 0);
    fprintf(f, "expLensFlare=%d\n", cfg.tmvsExpLensFlare ? 1 : 0);
    fprintf(f, "expChromaticAberration=%d\n", cfg.tmvsExpChromaticAberration ? 1 : 0);
    fprintf(f, "expVignetteGrain=%d\n", cfg.tmvsExpVignetteGrain ? 1 : 0);
    fprintf(f, "expEngineTweaks=%d\n", cfg.tmvsExpEngineTweaks ? 1 : 0);
    fprintf(f, "expDebugView=%d\n", cfg.tmvsExpDebugView ? 1 : 0);

    fprintf(f, "\n[RTX]\n");
    fprintf(f, "mode=%d\n", std::clamp(cfg.rtxMode, 0, VR_RTX_COUNT - 1));
    fprintf(f, "quality=%d\n", std::clamp(cfg.rtxQuality, 0, 2));
    fprintf(f, "reflectQuality=%d\n", std::clamp(cfg.rtxReflectQuality, 0, 2));
    fprintf(f, "giStrength=%.2f\n", std::clamp(cfg.rtxGiStrength, 0.0f, 2.0f));
    fprintf(f, "reflectStrength=%.2f\n", std::clamp(cfg.rtxReflectStrength, 0.0f, 2.0f));
    fprintf(f, "shadowStrength=%.2f\n", std::clamp(cfg.rtxShadowStrength, 0.0f, 1.5f));
    fprintf(f, "maxRange=%.1f\n", std::clamp(cfg.rtxMaxRange, 24.0f, 128.0f));
    fprintf(f, "stylePreset=%d\n", std::clamp(cfg.rtxStylePreset, 0, VR_RTX_STYLE_COUNT - 1));
    fprintf(f, "clearcoat=%.2f\n", std::clamp(cfg.rtxClearcoat, 0.0f, 1.5f));
    fprintf(f, "roadSheen=%.2f\n", std::clamp(cfg.rtxRoadSheen, 0.0f, 1.5f));
    fprintf(f, "wetAsphalt=%.2f\n", std::clamp(cfg.rtxWetAsphalt, 0.0f, 1.5f));
    fprintf(f, "localSpec=%.2f\n", std::clamp(cfg.rtxLocalSpec, 0.0f, 2.0f));
    fprintf(f, "foliageGlow=%.2f\n", std::clamp(cfg.rtxFoliageGlow, 0.0f, 1.5f));
    fprintf(f, "atmoGlow=%.2f\n", std::clamp(cfg.rtxAtmoGlow, 0.0f, 1.5f));
    fprintf(f, "waterReflections=%d\n", cfg.rtxWaterReflections ? 1 : 0);

    fprintf(f, "\n[Keybinds]\n");
    for (int i = 0; i < HK_COUNT; ++i) {
        fprintf(f, "%s=%d,%u\n", GetHotkeyIniName(i),
                std::clamp(cfg.keybinds[i].vk, 0, 255),
                static_cast<unsigned int>(cfg.keybinds[i].mods & 0x07u));
    }

    for (const auto& kv : cfg.modeProfiles) {
        if (kv.first.empty()) continue;
        WriteModeProfileSectionIni(f, kv.first.c_str(), kv.second);
    }
    for (const auto& kv : cfg.modeLooks) {
        if (kv.first.empty() || !kv.second.hasSaved || kv.second.tmvsCode.empty()) continue;
        fprintf(f, "\n[Look.%s]\n", kv.first.c_str());
        fprintf(f, "rtxStylePreset=%d\n", std::clamp(kv.second.rtxStylePreset, 0, VR_RTX_STYLE_COUNT - 1));
        fprintf(f, "tmvsCode=%s\n", kv.second.tmvsCode.c_str());
    }
    fclose(f);
}

inline void SaveVRConfig() {
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    SaveVRConfigUnlocked(GetVRConfig());
}

inline void ApplyRtxStylePresetToConfigUnlocked(VRConfig& cfg, int preset) {
    preset = std::clamp(preset, 0, VR_RTX_STYLE_COUNT - 1);
    cfg.rtxStylePreset = preset;
    if (preset == VR_RTX_STYLE_CLASSIC) {
        cfg.rtxClearcoat = 0.0f;
        cfg.rtxRoadSheen = 0.0f;
        cfg.rtxWetAsphalt = 0.0f;
        cfg.rtxLocalSpec = 0.0f;
        cfg.rtxFoliageGlow = 0.0f;
        cfg.rtxAtmoGlow = 0.0f;
    } else if (preset == VR_RTX_STYLE_PHOTOREAL) {
        cfg.rtxClearcoat = 0.85f;
        cfg.rtxRoadSheen = 0.55f;
        cfg.rtxWetAsphalt = 0.00f;
        cfg.rtxLocalSpec = 0.70f;
        cfg.rtxFoliageGlow = 0.55f;
        cfg.rtxAtmoGlow = 0.25f;
    } else if (preset == VR_RTX_STYLE_CINEMATIC) {
        cfg.rtxClearcoat = 1.15f;
        cfg.rtxRoadSheen = 0.95f;
        cfg.rtxWetAsphalt = 0.65f;
        cfg.rtxLocalSpec = 1.45f;
        cfg.rtxFoliageGlow = 0.80f;
        cfg.rtxAtmoGlow = 0.70f;
    }
}

inline void ResetActiveCarProfileUnlocked(VRConfig& cfg) {
    if (cfg.activeProfileKey.empty()) {
        cfg.activeProfileKey = "Default";
    }
    ModeCameraProfile fresh{};
    cfg.modeProfiles[cfg.activeProfileKey] = fresh;
    ApplyProfileToConfigUnlocked(cfg, fresh);
    GetActivePresetAtomic().store(cfg.presetIndex, std::memory_order_relaxed);
    SaveVRConfigUnlocked(cfg);
    LOG("Reset car/mode profile [%s] to defaults", cfg.activeProfileKey.c_str());
}

inline void LoadVRConfig() {
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    VRConfig& cfg = GetVRConfig();
    const char* path = GetVRConfigPath();

    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        cfg.activeProfileKey = "Default";
        cfg.modeProfiles.clear();
        SyncActiveProfileFromConfigUnlocked(cfg);
        SaveVRConfigUnlocked(cfg);
        LOG("Created default VR config at %s", path);
        return;
    }

    int loadedVersion = static_cast<int>(GetPrivateProfileIntA("VR", "configVersion", 1, path));
    cfg.forceMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "forceMode", cfg.forceMode, path)), 0, 2);
    cfg.stereoMethod = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "stereoMethod", cfg.stereoMethod, path)), 0, VR_STEREO_COUNT - 1);
    cfg.presetIndex = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "presetIndex", cfg.presetIndex, path)), 0, 4);
    cfg.cockpitLateral = std::clamp(ReadIniFloat("VR", "cockpitLateral", cfg.cockpitLateral, path), 0.05f, 0.80f);
    cfg.cockpitHeight = std::clamp(ReadIniFloat("VR", "cockpitHeight", cfg.cockpitHeight, path), 0.30f, 2.20f);
    cfg.cockpitForward = std::clamp(ReadIniFloat("VR", "cockpitForward", cfg.cockpitForward, path), -1.50f, 1.50f);
    cfg.hoodHeight = std::clamp(ReadIniFloat("VR", "hoodHeight", cfg.hoodHeight, path), 0.50f, 2.50f);
    cfg.hoodForward = std::clamp(ReadIniFloat("VR", "hoodForward", cfg.hoodForward, path), -0.50f, 2.00f);
    cfg.offsetX = std::clamp(ReadIniFloat("VR", "offsetX", cfg.offsetX, path), -2.5f, 2.5f);
    cfg.offsetY = std::clamp(ReadIniFloat("VR", "offsetY", cfg.offsetY, path), -2.0f, 5.0f);
    cfg.offsetZ = std::clamp(ReadIniFloat("VR", "offsetZ", cfg.offsetZ, path), -10.0f, 5.0f);
    cfg.worldScale = std::clamp(ReadIniFloat("VR", "worldScale", cfg.worldScale, path), 0.2f, 3.0f);
    cfg.ipdScale = std::clamp(ReadIniFloat("VR", "ipdScale", cfg.ipdScale, path), 0.0f, 2.5f);
    cfg.horizonLock = std::clamp(ReadIniFloat("VR", "horizonLock", cfg.horizonLock, path), 0.0f, 1.0f);
    cfg.adaptiveHorizon = (GetPrivateProfileIntA("VR", "adaptiveHorizon", cfg.adaptiveHorizon ? 1 : 0, path) != 0);
    cfg.nearZ = std::clamp(ReadIniFloat("VR", "nearZ", cfg.nearZ, path), 0.01f, 0.5f);
    cfg.quadDistance = std::clamp(ReadIniFloat("VR", "quadDistance", cfg.quadDistance, path), 0.8f, 6.0f);
    cfg.quadWidth = std::clamp(ReadIniFloat("VR", "quadWidth", cfg.quadWidth, path), 0.6f, 8.0f);
    cfg.quadHeightOffset = std::clamp(ReadIniFloat("VR", "quadHeightOffset", cfg.quadHeightOffset, path), -1.5f, 1.5f);
    cfg.screenCurveDeg = std::clamp(ReadIniFloat("VR", "screenCurveDeg", cfg.screenCurveDeg, path), 0.0f, 70.0f);
    cfg.hudDistance = std::clamp(ReadIniFloat("VR", "hudDistance", cfg.hudDistance, path), 0.8f, 5.0f);
    cfg.hudWidth = std::clamp(ReadIniFloat("VR", "hudWidth", cfg.hudWidth, path), 0.6f, 5.0f);
    cfg.hudHeightOffset = std::clamp(ReadIniFloat("VR", "hudHeightOffset", cfg.hudHeightOffset, path), -1.0f, 1.0f);
    cfg.hud2dOpacity = std::clamp(ReadIniFloat("VR", "hud2dOpacity", cfg.hud2dOpacity, path), 0.20f, 1.00f);
    cfg.hudHeadLocked = (GetPrivateProfileIntA("VR", "hudHeadLocked", cfg.hudHeadLocked ? 1 : 0, path) != 0);
    cfg.showCursor = (GetPrivateProfileIntA("VR", "showCursor", cfg.showCursor ? 1 : 0, path) != 0);
    cfg.disableVsync = (GetPrivateProfileIntA("VR", "disableVsync", cfg.disableVsync ? 1 : 0, path) != 0);
    cfg.nativeVrResolution = (GetPrivateProfileIntA("VR", "nativeVrResolution", cfg.nativeVrResolution ? 1 : 0, path) != 0);
    cfg.vrResolutionScale = std::clamp(ReadIniFloat("VR", "vrResolutionScale", cfg.vrResolutionScale, path), 0.50f, 1.50f);
    cfg.vrSquareAspectRender = (GetPrivateProfileIntA("VR", "vrSquareAspectRender", cfg.vrSquareAspectRender ? 1 : 0, path) != 0);
    cfg.reuseDualEyePssm = (GetPrivateProfileIntA("VR", "reuseDualEyePssm", cfg.reuseDualEyePssm ? 1 : 0, path) != 0);
    cfg.desktopMirrorMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "desktopMirrorMode", cfg.desktopMirrorMode, path)), 0, VR_MIRROR_COUNT - 1);
    cfg.desktopMirrorZoom = std::clamp(ReadIniFloat("VR", "desktopMirrorZoom", cfg.desktopMirrorZoom, path), 1.00f, 1.40f);
    cfg.desktopMirrorCrop16x9 = (GetPrivateProfileIntA("VR", "desktopMirrorCrop16x9", cfg.desktopMirrorCrop16x9 ? 1 : 0, path) != 0);
    cfg.hideMenuOnMirror = (GetPrivateProfileIntA("VR", "hideMenuOnMirror", cfg.hideMenuOnMirror ? 1 : 0, path) != 0);
    cfg.casSharpening = std::clamp(ReadIniFloat("VR", "casSharpening", cfg.casSharpening, path), 0.0f, 1.0f);
    cfg.vrUpscalerMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "vrUpscalerMode", cfg.vrUpscalerMode, path)), 0, VR_UPSCALE_COUNT - 1);
    cfg.fovCropScale = std::clamp(ReadIniFloat("VR", "fovCropScale", cfg.fovCropScale, path), 0.70f, 1.00f);
    cfg.enableXrDepthSubmit = (GetPrivateProfileIntA("VR", "enableXrDepthSubmit", cfg.enableXrDepthSubmit ? 1 : 0, path) != 0);
    cfg.enableControllers = (GetPrivateProfileIntA("VR", "enableControllers", cfg.enableControllers ? 1 : 0, path) != 0);
    cfg.controllerProfile = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "controllerProfile", cfg.controllerProfile, path)), 0, VR_CTRL_PROF_COUNT - 1);
    cfg.stickDeadzone = std::clamp(ReadIniFloat("VR", "stickDeadzone", cfg.stickDeadzone, path), 0.0f, 0.35f);
    cfg.steerNonLinearity = std::clamp(ReadIniFloat("VR", "steerNonLinearity", cfg.steerNonLinearity, path), 1.00f, 2.50f);
    cfg.steerCap = std::clamp(ReadIniFloat("VR", "steerCap", cfg.steerCap, path), 0.20f, 1.00f);
    cfg.disableCarGlassReflections = (GetPrivateProfileIntA("VR", "disableCarGlassReflections", cfg.disableCarGlassReflections ? 1 : 0, path) != 0);
    cfg.fixCockpitAutoExposure = (GetPrivateProfileIntA("VR", "fixCockpitAutoExposure", cfg.fixCockpitAutoExposure ? 1 : 0, path) != 0);
    cfg.cockpitExposureBias = std::clamp(ReadIniFloat("VR", "cockpitExposureBias", cfg.cockpitExposureBias, path), -1.5f, 1.5f);
    cfg.fixDistantCarShadows = (GetPrivateProfileIntA("VR", "fixDistantCarShadows", cfg.fixDistantCarShadows ? 1 : 0, path) != 0);
    cfg.carShadowDistScale = std::clamp(ReadIniFloat("VR", "carShadowDistScale", cfg.carShadowDistScale, path), 1.0f, 4.0f);
    cfg.smAimMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smAimMode", cfg.smAimMode, path)), 0, 2);
    cfg.smTurnMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smTurnMode", cfg.smTurnMode, path)), 0, 3);
    cfg.smSmoothTurnSpeed = std::clamp(ReadIniFloat("VR", "smSmoothTurnSpeed", cfg.smSmoothTurnSpeed, path), 30.0f, 240.0f);
    cfg.smMoveBasis = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smMoveBasis", cfg.smMoveBasis, path)), 0, 2);
    cfg.smShowAimLaser = (GetPrivateProfileIntA("VR", "smShowAimLaser", cfg.smShowAimLaser ? 1 : 0, path) != 0);
    cfg.smShowOriginalBody = (GetPrivateProfileIntA("VR", "smShowOriginalBody", cfg.smShowOriginalBody ? 1 : 0, path) != 0);
    cfg.smHideTorsoInFp = (GetPrivateProfileIntA("VR", "smHideTorsoInFp", cfg.smHideTorsoInFp ? 1 : 0, path) != 0);
    cfg.smBindShoot = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindShoot", cfg.smBindShoot, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindAction = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindAction", cfg.smBindAction, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindJump = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindJump", cfg.smBindJump, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindSlot1 = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindSlot1", cfg.smBindSlot1, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindSlot2 = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindSlot2", cfg.smBindSlot2, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindSlot3 = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindSlot3", cfg.smBindSlot3, path)), 0, SM_BTN_COUNT - 1);
    cfg.smBindSlot4 = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "smBindSlot4", cfg.smBindSlot4, path)), 0, SM_BTN_COUNT - 1);
    cfg.smEnableWeaponRecoil = (GetPrivateProfileIntA("VR", "SmEnableWeaponRecoil", cfg.smEnableWeaponRecoil ? 1 : 0, path) != 0);
    cfg.smRecoilStrength = std::clamp(ReadIniFloat("VR", "SmRecoilStrength", cfg.smRecoilStrength, path), 0.0f, 1.50f);
    cfg.smEnableCombatHaptics = (GetPrivateProfileIntA("VR", "SmEnableCombatHaptics", cfg.smEnableCombatHaptics ? 1 : 0, path) != 0);
    cfg.smCombatHapticsStrength = std::clamp(ReadIniFloat("VR", "SmCombatHapticsStrength", cfg.smCombatHapticsStrength, path), 0.0f, 1.50f);
    cfg.smEnableJetpackHitHaptics = (GetPrivateProfileIntA("VR", "SmEnableJetpackHitHaptics", cfg.smEnableJetpackHitHaptics ? 1 : 0, path) != 0);
    cfg.smHideStandardHud = (GetPrivateProfileIntA("VR", "SmHideStandardHud", cfg.smHideStandardHud ? 1 : 0, path) != 0);
    cfg.smHudMinimalStyle = (GetPrivateProfileIntA("VR", "SmHudMinimalStyle", cfg.smHudMinimalStyle ? 1 : 0, path) != 0);
    cfg.smHudOpacity = std::clamp(ReadIniFloat("VR", "SmHudOpacity", cfg.smHudOpacity, path), 0.0f, 1.0f);
    for (int i = 0; i < SM_HUD_PANEL_COUNT; ++i) {
        char kBuf[48] = {};
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dEnabled", i);
        cfg.smHudPanelEnabled[i] = (GetPrivateProfileIntA("VR", kBuf, cfg.smHudPanelEnabled[i] ? 1 : 0, path) != 0);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dAnchor", i);
        const int anchor = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", kBuf, cfg.smHudPanelAnchor[i], path)), 0, SM_HUD_ANCHOR_COUNT - 1);
        cfg.smHudPanelAnchor[i] = anchor;
        HudPanelPose hp = GetDefaultSmHudPanelPose(i, anchor);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dOffX", i);
        hp.offX = ReadIniFloat("VR", kBuf, hp.offX, path);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dOffY", i);
        hp.offY = ReadIniFloat("VR", kBuf, hp.offY, path);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dOffZ", i);
        hp.offZ = ReadIniFloat("VR", kBuf, hp.offZ, path);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dPitchDeg", i);
        hp.pitchDeg = ReadIniFloat("VR", kBuf, hp.pitchDeg, path);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dYawDeg", i);
        hp.yawDeg = ReadIniFloat("VR", kBuf, hp.yawDeg, path);
        snprintf(kBuf, sizeof(kBuf), "SmHudPanel%dWidth", i);
        hp.width = ReadIniFloat("VR", kBuf, hp.width, path);
        cfg.smHudPanels[i] = ClampSmHudPanelPose(hp, anchor);
    }
    cfg.showControllersInMenu = (GetPrivateProfileIntA("VR", "showControllersInMenu", cfg.showControllersInMenu ? 1 : 0, path) != 0);
    cfg.enableEditorVR = (GetPrivateProfileIntA("VR", "enableEditorVR", cfg.enableEditorVR ? 1 : 0, path) != 0);
    cfg.editorUiMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "editorUiMode", cfg.editorUiMode, path)), 0, 3);
    cfg.painterUiMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "painterUiMode", cfg.painterUiMode, path)), 0, 3);
    cfg.meshUiMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "meshUiMode", cfg.meshUiMode, path)), 0, 3);
    cfg.editorUiDistance = std::clamp(ReadIniFloat("VR", "editorUiDistance", cfg.editorUiDistance, path), 0.8f, 4.0f);
    cfg.editorUiWidth = std::clamp(ReadIniFloat("VR", "editorUiWidth", cfg.editorUiWidth, path), 0.8f, 4.5f);
    cfg.editorMapWorldScale = std::clamp(ReadIniFloat("VR", "editorMapWorldScale", cfg.editorMapWorldScale, path), 0.25f, 10.0f);
    cfg.driveSteerMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "driveSteerMode", cfg.driveSteerMode, path)), 0, 1);
    cfg.airWheelRangeDeg = std::clamp(ReadIniFloat("VR", "airWheelRangeDeg", cfg.airWheelRangeDeg, path), 90.0f, 270.0f);
    cfg.airWheelLinearity = std::clamp(ReadIniFloat("VR", "airWheelLinearity", cfg.airWheelLinearity, path), 0.70f, 1.80f);
    cfg.airWheelFfb = (GetPrivateProfileIntA("VR", "airWheelFfb", cfg.airWheelFfb ? 1 : 0, path) != 0);
    cfg.airWheelStickyGrip = (GetPrivateProfileIntA("VR", "airWheelStickyGrip", cfg.airWheelStickyGrip ? 1 : 0, path) != 0);
    cfg.airWheelLedStrip = (GetPrivateProfileIntA("VR", "airWheelLedStrip", cfg.airWheelLedStrip ? 1 : 0, path) != 0);
    cfg.airWheelShowHands = (GetPrivateProfileIntA("VR", "airWheelShowHands", cfg.airWheelShowHands ? 1 : 0, path) != 0);
    cfg.airWheelHandPitchDeg = std::clamp(ReadIniFloat("VR", "airWheelHandPitchDeg", cfg.airWheelHandPitchDeg, path), -90.0f, 90.0f);
    cfg.airWheelHandYawDeg = std::clamp(ReadIniFloat("VR", "airWheelHandYawDeg", cfg.airWheelHandYawDeg, path), -90.0f, 90.0f);
    cfg.airWheelHandRollDeg = std::clamp(ReadIniFloat("VR", "airWheelHandRollDeg", cfg.airWheelHandRollDeg, path), -180.0f, 180.0f);
    cfg.wheelOffX = std::clamp(ReadIniFloat("VR", "wheelOffX", cfg.wheelOffX, path), -0.8f, 0.8f);
    cfg.wheelOffY = std::clamp(ReadIniFloat("VR", "wheelOffY", cfg.wheelOffY, path), -0.8f, 0.4f);
    cfg.wheelOffZ = std::clamp(ReadIniFloat("VR", "wheelOffZ", cfg.wheelOffZ, path), -0.95f, -0.18f);
    cfg.wheelPitchDeg = std::clamp(ReadIniFloat("VR", "wheelPitchDeg", cfg.wheelPitchDeg, path), -20.0f, 70.0f);
    cfg.wheelRadius = std::clamp(ReadIniFloat("VR", "wheelRadius", cfg.wheelRadius, path), 0.10f, 0.28f);
    cfg.hideStandardRaceHud = (GetPrivateProfileIntA("VR", "hideStandardRaceHud", cfg.hideStandardRaceHud ? 1 : 0, path) != 0);
    cfg.cockpitOnlyWheelAndHud = (GetPrivateProfileIntA("VR", "cockpitOnlyWheelAndHud", cfg.cockpitOnlyWheelAndHud ? 1 : 0, path) != 0);
    cfg.autoRestoreHudOutsideCockpit = (GetPrivateProfileIntA("VR", "autoRestoreHudOutsideCockpit", cfg.autoRestoreHudOutsideCockpit ? 1 : 0, path) != 0);
    cfg.hudPanelEnabled[HUD_PANEL_SPEED] = (GetPrivateProfileIntA("VR", "enableTelemetryHud", cfg.hudPanelEnabled[HUD_PANEL_SPEED] ? 1 : 0, path) != 0);
    for (int i = 1; i < HUD_PANEL_COUNT; ++i) {
        char kEn[32] = {};
        snprintf(kEn, sizeof(kEn), "hudPanel%d_enabled", i);
        cfg.hudPanelEnabled[i] = (GetPrivateProfileIntA("VR", kEn, cfg.hudPanelEnabled[i] ? 1 : 0, path) != 0);
    }
    cfg.hudPanelOpacity = std::clamp(ReadIniFloat("VR", "hudPanelOpacity", cfg.hudPanelOpacity, path), 0.0f, 1.0f);
    cfg.hudMinimalStyle = (GetPrivateProfileIntA("VR", "hudMinimalStyle", cfg.hudMinimalStyle ? 1 : 0, path) != 0);
    cfg.showPerfStats = (GetPrivateProfileIntA("VR", "showPerfStats", cfg.showPerfStats ? 1 : 0, path) != 0);
    for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
        cfg.hudPanels[i] = ReadHudPanelIni("VR", i, GetDefaultHudPanelPose(i), path);
    }
    cfg.enableDrivingHaptics = (GetPrivateProfileIntA("VR", "enableDrivingHaptics", cfg.enableDrivingHaptics ? 1 : 0, path) != 0);
    cfg.drivingHapticsStrength = std::clamp(ReadIniFloat("VR", "drivingHapticsStrength", cfg.drivingHapticsStrength, path), 0.0f, 1.50f);
    cfg.ffbSurfaceGain = std::clamp(ReadIniFloat("VR", "ffbSurfaceGain", cfg.ffbSurfaceGain, path), 0.0f, 2.0f);
    cfg.ffbDriftGain = std::clamp(ReadIniFloat("VR", "ffbDriftGain", cfg.ffbDriftGain, path), 0.0f, 2.0f);
    cfg.ffbImpactGain = std::clamp(ReadIniFloat("VR", "ffbImpactGain", cfg.ffbImpactGain, path), 0.0f, 2.0f);
    cfg.ffbShiftTurboGain = std::clamp(ReadIniFloat("VR", "ffbShiftTurboGain", cfg.ffbShiftTurboGain, path), 0.0f, 2.0f);
    cfg.comfortVignette = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "comfortVignette", cfg.comfortVignette, path)), 0, 3);
    cfg.comfortFadeTransitions = (GetPrivateProfileIntA("VR", "comfortFadeTransitions", cfg.comfortFadeTransitions ? 1 : 0, path) != 0);
    cfg.gForceHeadStrength = std::clamp(ReadIniFloat("VR", "gForceHeadStrength", cfg.gForceHeadStrength, path), 0.0f, 1.0f);
    cfg.lookToApexStrength = std::clamp(ReadIniFloat("VR", "lookToApexStrength", cfg.lookToApexStrength, path), 0.0f, 1.0f);
    cfg.enableHapticRaceCues = (GetPrivateProfileIntA("VR", "enableHapticRaceCues", cfg.enableHapticRaceCues ? 1 : 0, path) != 0);
    cfg.enableRearviewMirror = (GetPrivateProfileIntA("VR", "enableRearviewMirror", cfg.enableRearviewMirror ? 1 : 0, path) != 0);
    cfg.rearMirrorRefreshDiv = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "rearMirrorRefreshDiv", cfg.rearMirrorRefreshDiv, path)), 1, 3);
    {
        HudPanelPose mp = GetDefaultMirrorPose();
        mp.offX     = ReadIniFloat("VR", "mirrorOffX", mp.offX, path);
        mp.offY     = ReadIniFloat("VR", "mirrorOffY", mp.offY, path);
        mp.offZ     = ReadIniFloat("VR", "mirrorOffZ", mp.offZ, path);
        mp.pitchDeg = ReadIniFloat("VR", "mirrorPitchDeg", mp.pitchDeg, path);
        mp.yawDeg   = ReadIniFloat("VR", "mirrorYawDeg", mp.yawDeg, path);
        mp.width    = ReadIniFloat("VR", "mirrorWidth", mp.width, path);
        cfg.mirrorPose = ClampMirrorPose(mp);
    }
    cfg.mirrorCamOffX = std::clamp(ReadIniFloat("VR", "mirrorCamOffX", cfg.mirrorCamOffX, path), -1.5f, 1.5f);
    cfg.mirrorCamOffY = std::clamp(ReadIniFloat("VR", "mirrorCamOffY", cfg.mirrorCamOffY, path), -1.2f, 2.5f);
    cfg.mirrorCamOffZ = std::clamp(ReadIniFloat("VR", "mirrorCamOffZ", cfg.mirrorCamOffZ, path), -3.5f, 2.5f);
    cfg.mirrorCamPitchDeg = std::clamp(ReadIniFloat("VR", "mirrorCamPitchDeg", cfg.mirrorCamPitchDeg, path), -30.0f, 30.0f);
    cfg.enableTabletopReplay = (GetPrivateProfileIntA("VR", "enableTabletopReplay", cfg.enableTabletopReplay ? 1 : 0, path) != 0);
    cfg.tabletopReplayScale = std::clamp(ReadIniFloat("VR", "tabletopReplayScale", cfg.tabletopReplayScale, path), 2.0f, 40.0f);
    cfg.showEditorHints = (GetPrivateProfileIntA("VR", "showEditorHints", cfg.showEditorHints ? 1 : 0, path) != 0);
    cfg.uiLanguage = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "uiLanguage", cfg.uiLanguage, path)), 0, 2);
    cfg.uiSimpleMode = (GetPrivateProfileIntA("VR", "uiSimpleMode", cfg.uiSimpleMode ? 1 : 0, path) != 0);
    cfg.menuCtrlCombo = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "menuCtrlCombo", cfg.menuCtrlCombo, path)), 0, VR_MENU_CTRL_COUNT - 1);
    cfg.ctrlBindRecenter = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "ctrlBindRecenter", cfg.ctrlBindRecenter, path)), 0, VR_CTRL_BTN_COUNT - 1);
    cfg.ctrlBindPreset = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "ctrlBindPreset", cfg.ctrlBindPreset, path)), 0, VR_CTRL_BTN_COUNT - 1);
    cfg.ctrlBindHandedness = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "ctrlBindHandedness", cfg.ctrlBindHandedness, path)), 0, VR_CTRL_BTN_COUNT - 1);
    cfg.ctrlBindPeekHud = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "ctrlBindPeekHud", cfg.ctrlBindPeekHud, path)), 0, VR_CTRL_BTN_COUNT - 1);
    cfg.ctrlBindPassthrough = std::clamp(static_cast<int>(GetPrivateProfileIntA("VR", "ctrlBindPassthrough", cfg.ctrlBindPassthrough, path)), 0, VR_CTRL_BTN_COUNT - 1);
    cfg.quickSetupCompleted = (GetPrivateProfileIntA("VR", "quickSetupCompleted", cfg.quickSetupCompleted ? 1 : 0, path) != 0);
    cfg.randomLookMode = (GetPrivateProfileIntA("VR", "randomLookMode", cfg.randomLookMode ? 1 : 0, path) != 0);
    cfg.enableChatHud = (GetPrivateProfileIntA("VR", "enableChatHud", cfg.enableChatHud ? 1 : 0, path) != 0);
    cfg.chatAutoFade = (GetPrivateProfileIntA("VR", "chatAutoFade", cfg.chatAutoFade ? 1 : 0, path) != 0);
    cfg.chatFadeSec = std::clamp(ReadIniFloat("VR", "chatFadeSec", cfg.chatFadeSec, path), 3.0f, 60.0f);
    cfg.chatOpacity = std::clamp(ReadIniFloat("VR", "chatOpacity", cfg.chatOpacity, path), 0.25f, 1.00f);
    {
        HudPanelPose cp = GetDefaultChatPose();
        cp.offX     = ReadIniFloat("VR", "chatOffX", cp.offX, path);
        cp.offY     = ReadIniFloat("VR", "chatOffY", cp.offY, path);
        cp.offZ     = ReadIniFloat("VR", "chatOffZ", cp.offZ, path);
        cp.pitchDeg = ReadIniFloat("VR", "chatPitchDeg", cp.pitchDeg, path);
        cp.yawDeg   = ReadIniFloat("VR", "chatYawDeg", cp.yawDeg, path);
        cp.width    = ReadIniFloat("VR", "chatWidth", cp.width, path);
        cfg.chatPose = ClampHudPanelPose(cp);
    }
    cfg.smEnableHitIndicator = (GetPrivateProfileIntA("VR", "smEnableHitIndicator", cfg.smEnableHitIndicator ? 1 : 0, path) != 0);
    cfg.enableMrPassthrough = (GetPrivateProfileIntA("VR", "enableMrPassthrough", cfg.enableMrPassthrough ? 1 : 0, path) != 0);
    cfg.mrPassthroughCockpitOnly = (GetPrivateProfileIntA("VR", "mrPassthroughCockpitOnly", cfg.mrPassthroughCockpitOnly ? 1 : 0, path) != 0);
    {
        HudPanelPose pp = GetDefaultPassthroughPose();
        pp.offX     = ReadIniFloat("VR", "mrPtOffX", pp.offX, path);
        pp.offY     = ReadIniFloat("VR", "mrPtOffY", pp.offY, path);
        pp.offZ     = ReadIniFloat("VR", "mrPtOffZ", pp.offZ, path);
        pp.pitchDeg = ReadIniFloat("VR", "mrPtPitchDeg", pp.pitchDeg, path);
        pp.yawDeg   = ReadIniFloat("VR", "mrPtYawDeg", pp.yawDeg, path);
        pp.width    = ReadIniFloat("VR", "mrPtWidth", pp.width, path);
        cfg.mrPassthroughPose = ClampHudPanelPose(pp);
    }
    cfg.mrPassthroughHeight = std::clamp(ReadIniFloat("VR", "mrPassthroughHeight", cfg.mrPassthroughHeight, path), 0.12f, 0.85f);
    cfg.mrPassthroughFeather = std::clamp(ReadIniFloat("VR", "mrPassthroughFeather", cfg.mrPassthroughFeather, path), 0.01f, 0.20f);
    cfg.mrPassthroughOpacity = std::clamp(ReadIniFloat("VR", "mrPassthroughOpacity", cfg.mrPassthroughOpacity, path), 0.20f, 1.00f);

    cfg.tmvsEnabled = (GetPrivateProfileIntA("TMVS", "enabled", cfg.tmvsEnabled ? 1 : 0, path) != 0);
    cfg.tmvsVrQuality = std::clamp(static_cast<int>(GetPrivateProfileIntA("TMVS", "vrQuality", cfg.tmvsVrQuality, path)), 0, 2);
    cfg.tmvsSmaaQuality = std::clamp(static_cast<int>(GetPrivateProfileIntA("TMVS", "smaaQuality", cfg.tmvsSmaaQuality, path)), 0, 3);
    cfg.tmvsAutoSuppressSharpenWithCas = (GetPrivateProfileIntA("TMVS", "autoSuppressSharpenWithCas", cfg.tmvsAutoSuppressSharpenWithCas ? 1 : 0, path) != 0);
    cfg.tmvsExpLensDrops = (GetPrivateProfileIntA("TMVS", "expLensDrops", cfg.tmvsExpLensDrops ? 1 : 0, path) != 0);
    cfg.tmvsExpRoadReflections = (GetPrivateProfileIntA("TMVS", "expRoadReflections", cfg.tmvsExpRoadReflections ? 1 : 0, path) != 0);
    cfg.tmvsExpVolumetricClouds = (GetPrivateProfileIntA("TMVS", "expVolumetricClouds", cfg.tmvsExpVolumetricClouds ? 1 : 0, path) != 0);
    cfg.tmvsExpMotionBlur = (GetPrivateProfileIntA("TMVS", "expMotionBlur", cfg.tmvsExpMotionBlur ? 1 : 0, path) != 0);
    cfg.tmvsExpDof = (GetPrivateProfileIntA("TMVS", "expDof", cfg.tmvsExpDof ? 1 : 0, path) != 0);
    cfg.tmvsExpLensFlare = (GetPrivateProfileIntA("TMVS", "expLensFlare", cfg.tmvsExpLensFlare ? 1 : 0, path) != 0);
    cfg.tmvsExpChromaticAberration = (GetPrivateProfileIntA("TMVS", "expChromaticAberration", cfg.tmvsExpChromaticAberration ? 1 : 0, path) != 0);
    cfg.tmvsExpVignetteGrain = (GetPrivateProfileIntA("TMVS", "expVignetteGrain", cfg.tmvsExpVignetteGrain ? 1 : 0, path) != 0);
    cfg.tmvsExpEngineTweaks = (GetPrivateProfileIntA("TMVS", "expEngineTweaks", cfg.tmvsExpEngineTweaks ? 1 : 0, path) != 0);
    cfg.tmvsExpDebugView = (GetPrivateProfileIntA("TMVS", "expDebugView", cfg.tmvsExpDebugView ? 1 : 0, path) != 0);

    cfg.rtxMode = std::clamp(static_cast<int>(GetPrivateProfileIntA("RTX", "mode", cfg.rtxMode, path)), 0, VR_RTX_COUNT - 1);
    cfg.rtxQuality = std::clamp(static_cast<int>(GetPrivateProfileIntA("RTX", "quality", cfg.rtxQuality, path)), 0, 2);
    cfg.rtxReflectQuality = std::clamp(static_cast<int>(GetPrivateProfileIntA("RTX", "reflectQuality", cfg.rtxReflectQuality, path)), 0, 2);
    cfg.rtxGiStrength = std::clamp(ReadIniFloat("RTX", "giStrength", cfg.rtxGiStrength, path), 0.0f, 2.0f);
    cfg.rtxReflectStrength = std::clamp(ReadIniFloat("RTX", "reflectStrength", cfg.rtxReflectStrength, path), 0.0f, 2.0f);
    cfg.rtxShadowStrength = std::clamp(ReadIniFloat("RTX", "shadowStrength", cfg.rtxShadowStrength, path), 0.0f, 1.5f);
    cfg.rtxMaxRange = std::clamp(ReadIniFloat("RTX", "maxRange", cfg.rtxMaxRange, path), 24.0f, 128.0f);
    cfg.rtxStylePreset = std::clamp(static_cast<int>(GetPrivateProfileIntA("RTX", "stylePreset", cfg.rtxStylePreset, path)), 0, VR_RTX_STYLE_COUNT - 1);
    cfg.rtxClearcoat = std::clamp(ReadIniFloat("RTX", "clearcoat", cfg.rtxClearcoat, path), 0.0f, 1.5f);
    cfg.rtxRoadSheen = std::clamp(ReadIniFloat("RTX", "roadSheen", cfg.rtxRoadSheen, path), 0.0f, 1.5f);
    cfg.rtxWetAsphalt = std::clamp(ReadIniFloat("RTX", "wetAsphalt", cfg.rtxWetAsphalt, path), 0.0f, 1.5f);
    cfg.rtxLocalSpec = std::clamp(ReadIniFloat("RTX", "localSpec", cfg.rtxLocalSpec, path), 0.0f, 2.0f);
    cfg.rtxFoliageGlow = std::clamp(ReadIniFloat("RTX", "foliageGlow", cfg.rtxFoliageGlow, path), 0.0f, 1.5f);
    cfg.rtxAtmoGlow = std::clamp(ReadIniFloat("RTX", "atmoGlow", cfg.rtxAtmoGlow, path), 0.0f, 1.5f);
    cfg.rtxWaterReflections = (GetPrivateProfileIntA("RTX", "waterReflections", cfg.rtxWaterReflections ? 1 : 0, path) != 0);

    InitDefaultKeybinds(cfg.keybinds);
    for (int i = 0; i < HK_COUNT; ++i) {
        char defBuf[32] = {};
        char valBuf[64] = {};
        snprintf(defBuf, sizeof(defBuf), "%d,%u",
                 cfg.keybinds[i].vk, static_cast<unsigned int>(cfg.keybinds[i].mods & 0x07u));
        GetPrivateProfileStringA("Keybinds", GetHotkeyIniName(i), defBuf, valBuf, sizeof(valBuf), path);
        int vk = cfg.keybinds[i].vk;
        unsigned int mods = cfg.keybinds[i].mods;
        if (sscanf_s(valBuf, "%d,%u", &vk, &mods) >= 1) {
            cfg.keybinds[i].vk = std::clamp(vk, 0, 255);
            cfg.keybinds[i].mods = static_cast<uint8_t>(mods & 0x07u);
        }
    }

    if (loadedVersion < 2) {
        cfg.configVersion = 5;
        cfg.presetIndex = 0; // Cockpit LHD
        cfg.horizonLock = 0.00f;
        cfg.nearZ = 0.03f;
        cfg.offsetX = 0.0f;
        cfg.offsetY = 0.0f;
        cfg.offsetZ = 0.0f;
        cfg.nativeVrResolution = true;
        cfg.vrResolutionScale = 1.00f;
        cfg.enableControllers = true;
        if (cfg.menuCtrlCombo == VR_MENU_CTRL_BOTH_TRIGS) {
            cfg.menuCtrlCombo = VR_MENU_CTRL_BTN_A;
        }
        if (cfg.smTurnMode == SM_TURN_SNAP_45) {
            cfg.smTurnMode = SM_TURN_SMOOTH;
        }
    } else if (loadedVersion < 3) {
        cfg.configVersion = 5;
        if (cfg.menuCtrlCombo == VR_MENU_CTRL_BOTH_TRIGS) {
            cfg.menuCtrlCombo = VR_MENU_CTRL_BTN_A;
        }
        if (cfg.smTurnMode == SM_TURN_SNAP_45) {
            cfg.smTurnMode = SM_TURN_SMOOTH;
        }
    } else if (loadedVersion < 5) {
        cfg.configVersion = 5;
        if (cfg.smTurnMode == SM_TURN_SNAP_45) {
            cfg.smTurnMode = SM_TURN_SMOOTH;
        }
    } else {
        cfg.configVersion = 5;
    }

    cfg.modeProfiles.clear();
    cfg.modeLooks.clear();
    cfg.hadSavedProfilesOnLoad = false;
    std::vector<char> secBuf(65536, '\0');
    DWORD secLen = GetPrivateProfileSectionNamesA(secBuf.data(), static_cast<DWORD>(secBuf.size()), path);
    if (secLen > 0) {
        const char* cur = secBuf.data();
        while (*cur != '\0') {
            if (_strnicmp(cur, "Profile.", 8) == 0) {
                std::string key = SanitizeProfileKey(cur + 8);
                if (!key.empty()) {
                    cfg.modeProfiles[key] = ReadModeProfileSectionIni(cur, cfg, path);
                    if (key != "Default") {
                        cfg.hadSavedProfilesOnLoad = true;
                    }
                }
            } else if (_strnicmp(cur, "Look.", 5) == 0) {
                std::string key = SanitizeProfileKey(cur + 5);
                if (!key.empty()) {
                    char codeBuf[4096] = {};
                    GetPrivateProfileStringA(cur, "tmvsCode", "", codeBuf, sizeof(codeBuf), path);
                    if (codeBuf[0] != '\0') {
                        ModeLookProfile lp{};
                        lp.hasSaved = true;
                        lp.tmvsCode = codeBuf;
                        lp.rtxStylePreset = std::clamp(static_cast<int>(GetPrivateProfileIntA(cur, "rtxStylePreset", VR_RTX_STYLE_PHOTOREAL, path)), 0, VR_RTX_STYLE_COUNT - 1);
                        cfg.modeLooks[key] = lp;
                    }
                }
            }
            cur += strlen(cur) + 1;
        }
    }

    if (cfg.modeProfiles.find("Default") == cfg.modeProfiles.end()) {
        ModeCameraProfile defProf{};
        defProf.presetIndex = cfg.presetIndex;
        defProf.lastCockpitPreset = IsCockpitCameraPreset(cfg.presetIndex) ? cfg.presetIndex : std::clamp(cfg.lastCockpitPreset, 0, 2);
        defProf.horizonLock = cfg.horizonLock;
        defProf.offsetX[cfg.presetIndex] = cfg.offsetX;
        defProf.offsetY[cfg.presetIndex] = cfg.offsetY;
        defProf.offsetZ[cfg.presetIndex] = cfg.offsetZ;
        for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
            defProf.hudPanels[i] = cfg.hudPanels[i];
        }
        defProf.wheelOffX = cfg.wheelOffX;
        defProf.wheelOffY = cfg.wheelOffY;
        defProf.wheelOffZ = cfg.wheelOffZ;
        defProf.wheelPitchDeg = cfg.wheelPitchDeg;
        defProf.wheelRadius = cfg.wheelRadius;
        defProf.mirrorPose = ClampMirrorPose(cfg.mirrorPose);
        defProf.mirrorCamOffX = std::clamp(cfg.mirrorCamOffX, -1.5f, 1.5f);
        defProf.mirrorCamOffY = std::clamp(cfg.mirrorCamOffY, -1.2f, 2.5f);
        defProf.mirrorCamOffZ = std::clamp(cfg.mirrorCamOffZ, -3.5f, 2.5f);
        defProf.mirrorCamPitchDeg = std::clamp(cfg.mirrorCamPitchDeg, -30.0f, 30.0f);
        cfg.modeProfiles["Default"] = defProf;
    } else {
        ApplyProfileToConfigUnlocked(cfg, cfg.modeProfiles["Default"]);
    }
    cfg.activeProfileKey = "Default";

    if (loadedVersion < 3) {
        SaveVRConfigUnlocked(cfg);
        LOG("Migrated VR config from v%d to v5 (Non-colliding A Menu Toggle + Modular Race HUD + ShootMania Stage 2)", loadedVersion);
    } else if (loadedVersion < 5) {
        SaveVRConfigUnlocked(cfg);
        LOG("Migrated VR config from v%d to v5 (ShootMania Smooth Turn default + rebindable combat & body IK)", loadedVersion);
    }
    GetDisableCarGlassReflectionsAtomic().store(cfg.disableCarGlassReflections, std::memory_order_relaxed);
    GetFixCockpitAutoExposureAtomic().store(cfg.fixCockpitAutoExposure, std::memory_order_relaxed);
    GetCockpitExposureBiasAtomic().store(std::clamp(cfg.cockpitExposureBias, -1.5f, 1.5f), std::memory_order_relaxed);
    GetFixDistantCarShadowsAtomic().store(cfg.fixDistantCarShadows, std::memory_order_relaxed);
    GetCarShadowDistScaleAtomic().store(std::clamp(cfg.carShadowDistScale, 1.0f, 4.0f), std::memory_order_relaxed);
    GetActivePresetAtomic().store(cfg.presetIndex, std::memory_order_relaxed);
    GetStereoMethodAtomic().store(std::clamp(cfg.stereoMethod, 0, VR_STEREO_COUNT - 1), std::memory_order_relaxed);
    GetTmvsEnabledAtomic().store(cfg.tmvsEnabled, std::memory_order_relaxed);
    GetEnableControllersAtomic().store(cfg.enableControllers, std::memory_order_relaxed);
    GetReuseDualEyePssmAtomic().store(cfg.reuseDualEyePssm, std::memory_order_relaxed);
    GetRtxModeAtomic().store(std::clamp(cfg.rtxMode, 0, VR_RTX_COUNT - 1), std::memory_order_relaxed);

    LOG("Loaded VR config from %s (mode=%d, preset=%d, off=(%.2f,%.2f,%.2f), horizon=%.2f, nativeRes=%d@%.2fx, ctrl=%d, menuCombo=%d, hideRaceHud=%d, profiles=%zu)",
        path, cfg.forceMode, cfg.presetIndex, cfg.offsetX, cfg.offsetY, cfg.offsetZ, cfg.horizonLock,
        cfg.nativeVrResolution ? 1 : 0, cfg.vrResolutionScale, cfg.enableControllers ? 1 : 0,
        cfg.menuCtrlCombo, cfg.hideStandardRaceHud ? 1 : 0, cfg.modeProfiles.size());
}

inline bool SwitchActiveModeProfile(const char* rawKey, const char* legacyFallbackKey = nullptr) {
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    VRConfig& cfg = GetVRConfig();
    std::string key = SanitizeProfileKey(rawKey);
    if (key.empty() || key == cfg.activeProfileKey) {
        return false;
    }

    SyncActiveProfileFromConfigUnlocked(cfg);

    auto it = cfg.modeProfiles.find(key);
    if (it != cfg.modeProfiles.end()) {
        ApplyProfileToConfigUnlocked(cfg, it->second);
        cfg.activeProfileKey = key;
        LOG("Loaded saved camera/cockpit profile [%s]: preset=%d, off=(%.2f,%.2f,%.2f), horizon=%.2f, wheel=(%.2f,%.2f,%.2f r=%.2f), hud0w=%.2f",
            key.c_str(), cfg.presetIndex, cfg.offsetX, cfg.offsetY, cfg.offsetZ, cfg.horizonLock,
            cfg.wheelOffX, cfg.wheelOffY, cfg.wheelOffZ, cfg.wheelRadius, cfg.hudPanels[0].width);
    } else {
        ModeCameraProfile prof{};
        bool seededFromExisting = false;
        if (legacyFallbackKey && legacyFallbackKey[0] != '\0') {
            std::string legKey = SanitizeProfileKey(legacyFallbackKey);
            auto legIt = (!legKey.empty()) ? cfg.modeProfiles.find(legKey) : cfg.modeProfiles.end();
            if (legIt != cfg.modeProfiles.end()) {
                prof = legIt->second;
                seededFromExisting = true;
            }
        }
        if (!seededFromExisting) {
            auto defIt = cfg.modeProfiles.find("Default");
            if (defIt != cfg.modeProfiles.end()) {
                prof.presetIndex = std::clamp(defIt->second.presetIndex, 0, 4);
                prof.lastCockpitPreset = IsCockpitCameraPreset(prof.presetIndex)
                    ? prof.presetIndex
                    : std::clamp(defIt->second.lastCockpitPreset, 0, 2);
                prof.horizonLock = std::clamp(defIt->second.horizonLock, 0.0f, 1.0f);
                for (int i = 0; i < HUD_PANEL_COUNT; ++i) {
                    prof.hudPanels[i] = defIt->second.hudPanels[i];
                }
                prof.wheelOffX = defIt->second.wheelOffX;
                prof.wheelOffY = defIt->second.wheelOffY;
                prof.wheelOffZ = defIt->second.wheelOffZ;
                prof.wheelPitchDeg = defIt->second.wheelPitchDeg;
                prof.wheelRadius = defIt->second.wheelRadius;
                prof.mirrorPose = ClampMirrorPose(defIt->second.mirrorPose);
                prof.mirrorCamOffX = std::clamp(defIt->second.mirrorCamOffX, -1.5f, 1.5f);
                prof.mirrorCamOffY = std::clamp(defIt->second.mirrorCamOffY, -1.2f, 2.5f);
                prof.mirrorCamOffZ = std::clamp(defIt->second.mirrorCamOffZ, -3.5f, 2.5f);
                prof.mirrorCamPitchDeg = std::clamp(defIt->second.mirrorCamPitchDeg, -30.0f, 30.0f);
            } else {
                prof.presetIndex = std::clamp(cfg.presetIndex, 0, 4);
                prof.lastCockpitPreset = IsCockpitCameraPreset(prof.presetIndex)
                    ? prof.presetIndex
                    : std::clamp(cfg.lastCockpitPreset, 0, 2);
                prof.horizonLock = std::clamp(cfg.horizonLock, 0.0f, 1.0f);
            }
        }

        if (!cfg.hadSavedProfilesOnLoad &&
            (std::fabs(cfg.offsetX) > 1e-4f || std::fabs(cfg.offsetY) > 1e-4f || std::fabs(cfg.offsetZ) > 1e-4f)) {
            int pCur = std::clamp(cfg.presetIndex, 0, 4);
            prof.presetIndex = pCur;
            if (IsCockpitCameraPreset(pCur)) prof.lastCockpitPreset = pCur;
            prof.horizonLock = std::clamp(cfg.horizonLock, 0.0f, 1.0f);
            prof.offsetX[pCur] = cfg.offsetX;
            prof.offsetY[pCur] = cfg.offsetY;
            prof.offsetZ[pCur] = cfg.offsetZ;
            cfg.hadSavedProfilesOnLoad = true;
        }

        cfg.modeProfiles[key] = prof;
        ApplyProfileToConfigUnlocked(cfg, prof);
        cfg.activeProfileKey = key;
        SaveVRConfigUnlocked(cfg);
        LOG("Created new camera/cockpit profile [%s]%s: preset=%d, off=(%.2f,%.2f,%.2f), horizon=%.2f, wheel=(%.2f,%.2f,%.2f r=%.2f), hud0w=%.2f",
            key.c_str(), seededFromExisting ? " (inherited seat from mode)" : "",
            cfg.presetIndex, cfg.offsetX, cfg.offsetY, cfg.offsetZ, cfg.horizonLock,
            cfg.wheelOffX, cfg.wheelOffY, cfg.wheelOffZ, cfg.wheelRadius, cfg.hudPanels[0].width);
    }
    GetActivePresetAtomic().store(cfg.presetIndex, std::memory_order_relaxed);
    return true;
}

inline const char* SetSeatPresetUnlocked(VRConfig& cfg, int idx) {
    SyncActiveProfileFromConfigUnlocked(cfg);
    int newP = ((idx % 5) + 5) % 5;
    ModeCameraProfile& prof = cfg.modeProfiles[cfg.activeProfileKey];
    prof.presetIndex = newP;
    if (IsCockpitCameraPreset(newP)) {
        prof.lastCockpitPreset = newP;
        cfg.lastCockpitPreset = newP;
    }
    cfg.presetIndex = newP;
    cfg.offsetX = prof.offsetX[newP];
    cfg.offsetY = prof.offsetY[newP];
    cfg.offsetZ = prof.offsetZ[newP];
    SaveVRConfigUnlocked(cfg);
    return GetPresetDisplayName(newP);
}

inline const char* ApplySeatPreset(int idx) {
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    return SetSeatPresetUnlocked(GetVRConfig(), idx);
}

inline const char* ToggleCockpitVsDefaultUnlocked(VRConfig& cfg) {
    SyncActiveProfileFromConfigUnlocked(cfg);
    ModeCameraProfile& prof = cfg.modeProfiles[cfg.activeProfileKey];
    if (IsCockpitCameraPreset(cfg.presetIndex)) {
        prof.lastCockpitPreset = cfg.presetIndex;
        cfg.lastCockpitPreset = cfg.presetIndex;
        return SetSeatPresetUnlocked(cfg, 4); // Game Cam Default (3rd-person)
    }
    int restoreCockpit = std::clamp(prof.lastCockpitPreset, 0, 2);
    return SetSeatPresetUnlocked(cfg, restoreCockpit);
}

inline const char* ToggleCockpitHandedness() {
    std::lock_guard<std::mutex> lock(GetVRConfigMutex());
    return ToggleCockpitVsDefaultUnlocked(GetVRConfig());
}

inline int ExportCarProfilesUnlocked(VRConfig& cfg, char* outPathBuf = nullptr, size_t outPathCap = 0) {
    SyncActiveProfileFromConfigUnlocked(cfg);
    const char* path = GetCarProfilesExportPath();
    if (outPathBuf && outPathCap > 0) {
        snprintf(outPathBuf, outPathCap, "%s", path);
    }

    FILE* f = nullptr;
    if (fopen_s(&f, path, "w") != 0 || !f) {
        LOG("WARNING: Could not export car profiles to %s", path);
        return -1;
    }

    fprintf(f, "; Trackmania 2 / ManiaPlanet VR - Exported Car & Mode Profiles\n");
    fprintf(f, "; Share this file without sharing personal VR display/controller settings.\n");
    fprintf(f, "; Place at Documents\\Maniaplanet\\cars_profiles.ini and click Import in VR Settings.\n");

    int nonDefaultCount = 0;
    for (const auto& kv : cfg.modeProfiles) {
        if (!kv.first.empty() && kv.first != "Default") {
            ++nonDefaultCount;
        }
    }

    int exported = 0;
    for (const auto& kv : cfg.modeProfiles) {
        if (kv.first.empty()) continue;
        if (nonDefaultCount > 0 && kv.first == "Default") continue;
        WriteModeProfileSectionIni(f, kv.first.c_str(), kv.second);
        ++exported;
    }
    fclose(f);
    LOG("Exported %d car/mode profiles to %s", exported, path);
    return exported;
}

inline int ImportCarProfilesUnlocked(VRConfig& cfg) {
    const char* path = GetCarProfilesExportPath();
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        LOG("ImportCarProfiles: file not found at %s", path);
        return -1;
    }

    std::vector<char> secBuf(65536, '\0');
    DWORD secLen = GetPrivateProfileSectionNamesA(secBuf.data(), static_cast<DWORD>(secBuf.size()), path);
    int imported = 0;
    bool activeImported = false;
    if (secLen > 0) {
        const char* cur = secBuf.data();
        while (*cur != '\0') {
            if (_strnicmp(cur, "Profile.", 8) == 0) {
                std::string key = SanitizeProfileKey(cur + 8);
                if (!key.empty()) {
                    cfg.modeProfiles[key] = ReadModeProfileSectionIni(cur, cfg, path);
                    if (key != "Default") {
                        cfg.hadSavedProfilesOnLoad = true;
                    }
                    if (key == cfg.activeProfileKey) {
                        activeImported = true;
                    }
                    ++imported;
                }
            }
            cur += strlen(cur) + 1;
        }
    }

    if (imported > 0) {
        if (activeImported) {
            ApplyProfileToConfigUnlocked(cfg, cfg.modeProfiles[cfg.activeProfileKey]);
            GetActivePresetAtomic().store(cfg.presetIndex, std::memory_order_relaxed);
        }
        SaveVRConfigUnlocked(cfg);
    }
    LOG("Imported %d car/mode profiles from %s (activeUpdated=%d)", imported, path, activeImported ? 1 : 0);
    return imported;
}
