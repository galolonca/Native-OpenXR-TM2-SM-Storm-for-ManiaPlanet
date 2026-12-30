#include "game_hooks.h"
#include "openxr_manager.h"
#include "vr_config.h"
#include "log.h"
#include "MinHook.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

namespace {

// Verified RVAs for ManiaPlanet.exe (2019.11.19.1850)
constexpr uintptr_t RVA_HeavyUpdate             = 0x719650;
constexpr uintptr_t RVA_BeginCamRender          = 0x5D08C0;
constexpr uintptr_t RVA_EndCamRender            = 0x5D1160;
constexpr uintptr_t RVA_RenderOverlaysInner     = 0x5BDA80;
constexpr uintptr_t RVA_CamGetLoc               = 0x1CCE00;
constexpr uintptr_t RVA_CamSetLoc               = 0x1CE350;
constexpr uintptr_t RVA_CamGetFrustum           = 0x1CEBF0;
constexpr uintptr_t RVA_CamSetFrustum           = 0x1CE030;
constexpr uintptr_t RVA_GetSwapChainTargetSize  = 0x5F5D50;
constexpr uintptr_t RVA_VehicleInternal_Update  = 0xD6EF10;
constexpr uintptr_t RVA_TrackManiaRace_Update   = 0xD725D0;
constexpr uintptr_t RVA_TrackManiaRace2_Update  = 0xD73540;
constexpr uintptr_t RVA_TrackManiaRace3_Update  = 0xD75E80;
constexpr uintptr_t RVA_SetupPickRay            = 0x5E4A70;
constexpr uintptr_t RVA_GetCameraResult         = 0x8DF040;
constexpr uintptr_t RVA_EditorOrbital_Update    = 0x841F60;
constexpr uintptr_t RVA_EditorOrbital_ComputeLoc= 0x844430;
constexpr uintptr_t RVA_Orbital3d_Update        = 0x8E3270;
constexpr uintptr_t RVA_Painter_Project         = 0xA201B0;
constexpr uintptr_t RVA_Painter_Undo            = 0xA26DE0;
constexpr uintptr_t RVA_Painter_Redo            = 0xA26E80;
constexpr uintptr_t RVA_Painter_ToggleSymmetry  = 0xA221D0;
constexpr uintptr_t RVA_Painter_ToggleColorPicker = 0xA21750;
constexpr uintptr_t RVA_Painter_AdjustScale     = 0xA1EBA0;
constexpr uintptr_t RVA_Painter_AdjustRoll      = 0xA1E7E0;
constexpr uintptr_t RVA_Painter_AdjustOpacity   = 0xA1E830;
constexpr uintptr_t RVA_Painter_AdjustShininess = 0xA1E860;
constexpr uintptr_t RVA_Mesh_ComputeWorldRay    = 0xB502C0;
constexpr uintptr_t RVA_Mesh_GetMousePosNDC     = 0xB508D0;
constexpr uintptr_t RVA_MwIdToCStr              = 0x285710;
constexpr uintptr_t RVA_CollectionIdToCStr      = 0x6B7EA0;
constexpr uintptr_t RVA_SceneFindVehicleVis     = 0x3DEF00;
constexpr uintptr_t RVA_ArenaNow                = 0x1C99808;
constexpr uintptr_t RVA_RenderPssmCascades        = 0x665860;
constexpr uintptr_t RVA_ComputePssmSplits         = 0x1EF250;
constexpr uintptr_t RVA_RenderFrame               = 0x5D2F90;
constexpr uintptr_t RVA_EndStereoEye              = 0x5D07D0;

constexpr uint32_t INVALID_ENTITY_ID = 0x0FF00000u;

constexpr uint32_t CLSID_CGameCtnEditorCommon = 0x0310E000u;
constexpr uint32_t CLSID_CGameCtnPainter      = 0x030B8000u;
constexpr uint32_t CLSID_CGameEditorMesh      = 0x0328B000u;
constexpr uint32_t CLSID_CGameEditorItem      = 0x0319B000u;
constexpr uint32_t CLSID_CGameEditorVehicle   = 0x0322F000u;
constexpr uint32_t CLSID_CGameCtnMediaTracker = 0x030B1000u;
constexpr uint32_t CLSID_CSceneVehicleVis     = 0x0A018000u;
constexpr uint32_t CLSID_CSystemFidFile       = 0x0B00A000u;
constexpr uint32_t CLSID_CSystemPackDesc      = 0x0B015000u;
constexpr uint32_t CLSID_CTrackManiaRaceNew   = 0x24016000u;
constexpr uint32_t CLSID_CTrackManiaPlayer    = 0x24031000u;

constexpr size_t OFF_TARGET_SCENE             = 0x00;
constexpr size_t OFF_TARGET_ENTITY_ID         = 0x20;
constexpr size_t OFF_VIS_MODEL                = 0x08;
constexpr size_t OFF_VIS_ASYNC_STATE          = 0x4B4;
constexpr size_t OFF_NOD_FID                  = 0x08;
constexpr size_t OFF_FID_SHORT_FILENAME       = 0xC8;
constexpr size_t OFF_FID_SHORT_LEN            = 0xD0;

// Verified SkinModelManager & vehicle model/skin layout (ManiaPlanet.exe 2019.11.19.1850)
constexpr size_t OFF_APP_SKIN_MGR                 = 0x6B8;
constexpr size_t OFF_PL_SKIN_HANDLE               = 0x2C0;
constexpr size_t OFF_SKINMGR_HANDLE_TO_SLOT       = 0x00;
constexpr size_t OFF_SKINMGR_HANDLE_CAP           = 0x10;
constexpr size_t OFF_SKINMGR_ENTRIES_PTR          = 0x18;
constexpr size_t OFF_SKINMGR_ENTRIES_CNT          = 0x20;
constexpr size_t OFF_SKINMGR_ASYNC_HANDLE_TO_SLOT = 0x28;
constexpr size_t OFF_SKINMGR_ASYNC_HANDLE_CAP     = 0x38;
constexpr size_t OFF_SKINMGR_ASYNC_ENTRIES_PTR    = 0x40;
constexpr size_t OFF_SKINMGR_ASYNC_ENTRIES_CNT    = 0x48;
constexpr size_t SKIN_ENTRY_STRIDE                = 0x1A8;
constexpr size_t ASYNC_ENTRY_STRIDE               = 0x1C0;
constexpr size_t OFF_ASYNC_REAL_HANDLE            = 0x1B4;
constexpr size_t OFF_SKINENTRY_BASE_MODEL         = 0x00;
constexpr size_t OFF_SKINENTRY_PACKS_0            = 0x08;
constexpr size_t OFF_SKINENTRY_PACKS_CNT          = 0x30;
constexpr size_t OFF_SKINENTRY_VIS_MODEL          = 0x158;
constexpr size_t OFF_SKINENTRY_INDIRECT_IDX       = 0x1A0;
constexpr size_t OFF_PACKDESC_NAME                = 0x20;
constexpr size_t OFF_PACKDESC_NAME_LEN            = 0x28;
constexpr size_t OFF_PACKDESC_FID                 = 0x60;
constexpr size_t OFF_COLLECTOR_MWID               = 0x28;
constexpr size_t OFF_COLLECTOR_NAME               = 0x38;
constexpr size_t OFF_COLLECTOR_NAME_LEN           = 0x40;

// Verified struct offsets
constexpr size_t OFF_APP_ACTIVE_MENUS_COUNT = 0x180;
constexpr size_t OFF_APP_NETWORK            = 0x250;
constexpr size_t OFF_NET_CHAT_LINES_PTR     = 0x148;
constexpr size_t OFF_NET_CHAT_LINES_CNT     = 0x150;
constexpr size_t OFF_NET_CHAT_FMT_PTR       = 0x178;
constexpr size_t OFF_APP_MENUS              = 0x368;
constexpr size_t OFF_APP_ROOT_MAP           = 0x378;
constexpr size_t OFF_APP_CURRENT_PLAYGROUND = 0x3F8;
constexpr size_t OFF_APP_EDITOR             = 0x7C8;
constexpr size_t OFF_APP_LOADED_TITLE       = 0x8B8;
constexpr size_t OFF_MENUS_PAINTER          = 0xB98;
constexpr size_t OFF_MENUS_DIALOG_FRAME_0   = 0x1268; // CControlFrame*[3]: InGameDialog/Dialog/SystemDialog (0x140932DC0)
constexpr size_t OFF_MENUS_INGAME_MENU_DISP = 0x1294; // uint32_t ActiveContext_InGameMenuDisplayed (0x140945E54)
constexpr size_t OFF_MENUS_DIALOG_LAYER_0   = 0x1920; // CUILayer*[3] (0x140933020)
constexpr size_t OFF_MENUS_DIALOG_LAYER_FB  = 0x1928; // CUILayer* fallback (0x140933038)
constexpr size_t OFF_MENUS_CLASSIC_DIALOG   = 0x1938; // ClassicDialog (0x140949FE0 -> 0x1407695B0)
constexpr size_t OFF_UILAYER_VISIBLE        = 0x110;  // uint32_t visible flag (0x14093304F / 0x1407695BC)
constexpr size_t OFF_CLASSIC_DLG_LAYER      = 0x160;  // (0x1407695B0)
constexpr size_t OFF_CLASSIC_DLG_ACTIVE     = 0x2C;   // (0x1407695C5)
constexpr size_t OFF_TITLE_ID               = 0x18;
constexpr size_t OFF_MAP_COLLECTION_ID      = 0x54;
constexpr size_t OFF_MAP_VEHICLE_NAME       = 0x5C;
constexpr size_t OFF_MAP_TITLE_ID           = 0x74;
constexpr size_t OFF_CAM_IS_OVERLAY_3D      = 0x230;
constexpr size_t OFF_CAM_PICKER             = 0x288;
constexpr size_t OFF_CAM_FOV_RECT           = 0x2F0;
constexpr size_t OFF_CAM_FOV_RECT_ENABLE    = 0x30C;
constexpr size_t OFF_VP_PICKER              = 0x3D0;
constexpr size_t OFF_VP_OFFSCREEN_CAM       = 0x590;
constexpr size_t OFF_VP_RENDER_STATE        = 0x13C8;
constexpr size_t OFF_RS_PICK_NDC            = 0x6FC;
constexpr size_t OFF_RS_PICK_VALID          = 0x714;
constexpr size_t OFF_RS_PICK_ORIGIN         = 0x718;
constexpr size_t OFF_RS_PICK_DIR            = 0x724;
constexpr size_t OFF_RS_PICK_FRUSTUM        = 0x730;
constexpr size_t OFF_RS_CUBEMAP_FACE        = 0x778;
constexpr size_t OFF_PICKER_HAS_HIT         = 0x18;
constexpr size_t OFF_PICKER_MODE            = 0x1C;
constexpr size_t OFF_PICKER_MOUSE_NDC       = 0x20;
constexpr size_t OFF_PICKER_NDC             = 0x48;
constexpr size_t OFF_PICKER_DIR             = 0x50;
constexpr size_t OFF_PICKER_ORIGIN          = 0x5C;
constexpr size_t OFF_PICKER_HIT_WORLD       = 0x74;
constexpr size_t OFF_PICKER_HIT_MOBIL       = 0x100;
constexpr size_t OFF_CAMCTRL_HIDE_DIST      = 0x5C;
constexpr size_t OFF_CAMCTRL_HIDE_ENT       = 0x78;
constexpr size_t OFF_CAMCTRL_TARGET_INFO    = 0xB0;
constexpr size_t OFF_TARGET_CHASSIS_LOC     = 0x30;
constexpr size_t OFF_CAMRES_HIDE_DIST       = 0x3C;
constexpr size_t OFF_CAMRES_HIDE_ENT        = 0x58;
constexpr size_t OFF_EDORB_VANGLE           = 0xD0;
constexpr size_t OFF_EDORB_HANGLE           = 0xD4;
constexpr size_t OFF_EDORB_DIST             = 0xD8;
constexpr size_t OFF_EDORB_TARGET_X         = 0xDC;
constexpr size_t OFF_ORB3D_RADIUS           = 0xC4;
constexpr size_t OFF_ORB3D_LATITUDE         = 0xC8;
constexpr size_t OFF_ORB3D_LONGITUDE        = 0xCC;
constexpr size_t OFF_ORB3D_RAD_MIN          = 0xD4;
constexpr size_t OFF_ORB3D_RAD_MAX          = 0xD8;
constexpr size_t OFF_ORB3D_LAT_MIN          = 0xDC;
constexpr size_t OFF_ORB3D_LAT_MAX          = 0xE0;
constexpr size_t OFF_ORB3D_PAN_X            = 0x12C;
constexpr size_t OFF_PAINTER_MODE           = 0x18;
constexpr size_t OFF_PAINTER_VIEW_CONT      = 0x138;
constexpr size_t OFF_PAINTER_ROLL           = 0x404;
constexpr size_t OFF_PAINTER_EYEDROPPER     = 0x4C8;
constexpr size_t OFF_PAINTER_SYMMETRY       = 0x4D0;

// Verified Race HUD & UI visibility offsets
constexpr size_t OFF_MAP_IS_LAP             = 0xA8;
constexpr size_t OFF_MAP_NB_LAPS            = 0xAC;
constexpr size_t OFF_MAP_BLOCKS_PTR         = 0x248;
constexpr size_t OFF_MAP_BLOCKS_CNT         = 0x250;
constexpr size_t OFF_MAP_CHALLENGE_PARAMS   = 0x2A8;
constexpr size_t OFF_CPARAMS_BRONZE         = 0x18;
constexpr size_t OFF_CPARAMS_SILVER         = 0x1C;
constexpr size_t OFF_CPARAMS_GOLD           = 0x20;
constexpr size_t OFF_CPARAMS_AUTHOR         = 0x24;
constexpr size_t OFF_BLOCK_INFO             = 0x28;
constexpr size_t OFF_BLOCKINFO_WAYPOINT_TYPE= 0x138;
constexpr size_t OFF_BLOCK_COORD_X          = 0x414;
constexpr size_t OFF_MAP_ANCHORED_PTR       = 0x5A8;
constexpr size_t OFF_MAP_ANCHORED_CNT       = 0x5B0;
constexpr size_t OFF_MAP_GRID_SQ_SIZE       = 0x6E0;
constexpr size_t OFF_MAP_GRID_SQ_HEIGHT     = 0x6E4;
constexpr size_t OFF_MAP_GRID_MODE          = 0x710;
constexpr size_t OFF_ANCHORED_POS           = 0x44;
constexpr size_t OFF_ANCHORED_ITEMMODEL     = 0x130;
constexpr size_t OFF_ITEMMODEL_WAYPOINT     = 0x160;
constexpr size_t OFF_APP_ARENA_MGR          = 0x2D8;
constexpr size_t OFF_PG_UICONFIGS_PTR       = 0x1A0;
constexpr size_t OFF_PG_UICONFIGS_CNT       = 0x1A8;
constexpr size_t OFF_PG_UICONFIG_DEF        = 0x1B0;
constexpr size_t OFF_PG_PLAYERS_CNT         = 0x1C8;
constexpr size_t OFF_PG_RESOURCES           = 0x1E8;
constexpr size_t OFF_PGRES_MAP              = 0x18;
constexpr size_t OFF_PGRES_LANDMARKS_PTR    = 0x68;
constexpr size_t OFF_PGRES_LANDMARKS_CNT    = 0x70;
constexpr size_t STRIDE_LANDMARK            = 0x78;
constexpr size_t OFF_LM_ORDER               = 0x10;
constexpr size_t OFF_LM_POS                 = 0x44;
constexpr size_t OFF_LM_FLAGS               = 0x50;
constexpr size_t OFF_PG_TERMINALS_PTR       = 0xA00;
constexpr size_t OFF_PG_TERMINALS_CNT       = 0xA08;
constexpr size_t OFF_UICFG_SEQUENCE         = 0x50;
constexpr size_t OFF_UICFG_SCORETABLE_VIS   = 0x100;
constexpr size_t OFF_TERM_CTRL_PLAYER       = 0x18;
constexpr size_t OFF_TERM_GUI_PLAYER        = 0x20;
constexpr size_t OFF_PL_INNER_A             = 0x18;
constexpr size_t OFF_PL_RACE_STATE          = 0x2D0;
constexpr size_t OFF_PL_RACE_START          = 0x428;
constexpr size_t OFF_PL_LAP_START           = 0x42C;
constexpr size_t OFF_PL_RANK                = 0x438;
constexpr size_t OFF_PL_RESPAWNS            = 0x458;
constexpr size_t OFF_PL_CP_RACE_PTR         = 0x460;
constexpr size_t OFF_PL_CP_RACE_CNT         = 0x468;
constexpr size_t OFF_PL_CP_LAP_PTR          = 0x480;
constexpr size_t OFF_PL_CP_LAP_CNT          = 0x488;
constexpr size_t OFF_PL_CUR_NB_LAPS         = 0x490;
constexpr size_t OFF_PL_INNER_SCORE         = 0x668;
constexpr size_t OFF_SCORE_BEST_TIME        = 0x60;
constexpr size_t OFF_SCORE_LAPS_NB_CP       = 0x78;
constexpr size_t OFF_SCORE_LAST_RACE_TIME   = 0xA8;
constexpr size_t OFF_SCORE_BEST_RACE        = 0x140;
constexpr size_t OFF_SCORE_PREV_RACE        = 0x150;
constexpr size_t OFF_SCORE_VALID            = 0x244;
constexpr size_t OFF_RR_INNER               = 0x18;
constexpr size_t OFF_RR_TIME                = 0x00;
constexpr size_t OFF_RR_CP_PTR              = 0x10;
constexpr size_t OFF_RR_CP_CNT              = 0x18;

struct CMwClassInfoRaw {
    void* vtbl;
    const char* className;
    uint8_t pad10[8];
    uint32_t classId;
    uint32_t pad1c;
    CMwClassInfoRaw* parent;
};

struct GmNat2 {
    uint32_t x;
    uint32_t y;
};
static_assert(sizeof(GmNat2) == 8, "GmNat2 size mismatch");

struct SceneEntityHandle {
    uint32_t clsid;
    uint32_t pad;
    void* ptr;
};
static_assert(sizeof(SceneEntityHandle) == 16, "SceneEntityHandle size mismatch");

struct RawVehicleVisData {
    float speedMs;
    float inputSteer;
    float inputGas;
    bool  isBraking;
    float engineRpm;
    int32_t engineGear;
    bool  isTurbo;
    float turboRatio;
    bool  isSliding;
    int   wheelsContact;
    int   wheelsSkidding;
    float maxWheelSlip;
    bool  offRoadSurface;
    uint32_t primarySurfaceMat;
    WheelTelemetry wheels[4];
    char  carModelRaw[96];
};

using PFN_HeavyUpdate            = void(__fastcall*)(void* app);
using PFN_BeginCamRender         = void(__fastcall*)(void* vp, void* cam, void* backup);
using PFN_EndCamRender           = void(__fastcall*)(void* vp, void* cam, void* backup);
using PFN_RenderOverlaysInner    = void(__fastcall*)(void* vp, void* rect, uint32_t layerAfter3D, void* a4);
using PFN_CamGetLoc              = GmIso4*(__fastcall*)(void* cam);
using PFN_CamSetLoc              = void(__fastcall*)(void* cam, const GmIso4* loc, uint16_t flag);
using PFN_CamGetFrustum          = void(__fastcall*)(void* cam, GmFrustum* outFrustum);
using PFN_CamSetFrustum          = void(__fastcall*)(void* cam, const GmFrustum* frustum);
using PFN_GetSwapChainTargetSize = GmNat2*(__fastcall*)(void* vp, GmNat2* outSize);
constexpr uintptr_t RVA_SmFirstPerson_Update   = 0x8DD800;
constexpr uintptr_t RVA_SmThirdPerson_Update   = 0x818E90;
constexpr uintptr_t RVA_SmBuildPlayerInput     = 0xE44D10;
constexpr uintptr_t RVA_CharVis_PostCamVis     = 0x3F6780;
constexpr uintptr_t RVA_MwId_FromStr           = 0x285C50;

constexpr uint32_t CLSID_CSmArenaClient        = 0x2D004000u;
constexpr uint32_t CLSID_CSmArenaScore         = 0x2D005000u;
constexpr uint32_t CLSID_CSmPlayer             = 0x2D008000u;
constexpr uint32_t CLSID_CSmArena              = 0x2D019000u;
constexpr uint32_t CLSID_CSceneCharVis         = 0x0A019000u;

constexpr size_t OFF_SMCLIENT_ARENA            = 0xC80;
constexpr size_t OFF_SMARENA_RESOURCES         = 0x18;
constexpr size_t OFF_SMARENA_PHYSICS           = 0x6F8;
constexpr size_t OFF_SMARENA_RULES             = 0x8C0;
constexpr size_t OFF_SMRULES_START_TIME        = 0x3C;
constexpr size_t OFF_SMRULES_END_TIME          = 0x40;
constexpr size_t OFF_SMRULES_CUTOFF_TIME       = 0x4C;
constexpr size_t OFF_SMARES_WPNDESC_PTR        = 0x280;
constexpr size_t OFF_SMARES_WPNDESC_CNT        = 0x288;
constexpr size_t OFF_SMARES_WPNMAP             = 0x2D8;
constexpr size_t OFF_SMWPNDESC_AMMO_UNIT       = 0x1A8;
constexpr size_t OFF_SMWPNDESC_AMMO_MAX        = 0x1AC;

constexpr size_t OFF_SMPL_START_TIME           = 0x344;
constexpr size_t OFF_SMPL_END_TIME             = 0x350;
constexpr size_t OFF_SMPL_CLAN                 = 0x354;
constexpr size_t OFF_SMPL_ARMOR                = 0x358;
constexpr size_t OFF_SMPL_ARMOR_MAX            = 0x35C;
constexpr size_t OFF_SMPL_STAMINA_MAX_MUL      = 0x378;
constexpr size_t OFF_SMPL_HAS_SHIELD           = 0x3B0;
constexpr size_t OFF_SMPL_ENERGY_LEVEL_U8      = 0x3B9;
constexpr size_t OFF_SMPL_VEHICLE_FLAG         = 0x400;
constexpr size_t OFF_SMPL_ENERGY               = 0x40C;
constexpr size_t OFF_SMPL_ACTION_SLOT_A        = 0x424;
constexpr size_t OFF_SMPL_AMMO_STATE           = 0x460;
constexpr size_t OFF_SMPL_CUR_WEAPON           = 0x520;
constexpr size_t OFF_SMPL_AMMO_GAIN_U16        = 0x584;
constexpr size_t OFF_SMPL_VEHICLE_ARMOR_PTR    = 0x5F0;
constexpr size_t OFF_SMPL_AMMO_SPEED_MUL       = 0x5FC;
constexpr size_t OFF_SMPL_ACTION_AMMO          = 0x6DC;
constexpr size_t OFF_SMPL_ACTION_AMMO_MAX      = 0x6E0;
constexpr size_t OFF_SMPL_ACTION_AMMO_UNIT     = 0x6E4;
constexpr size_t OFF_SMPL_ACTION_SLOT_B        = 0x6E8;
constexpr size_t OFF_SMPL_CHAR_PHY             = 0x730;
constexpr size_t OFF_SMPL_SCORE                = 0x770;
constexpr size_t OFF_CHARPHY_STAMINA_U16       = 0x152;
constexpr size_t OFF_CHARPHY_MODEL_IDX_U8      = 0x608;
constexpr size_t OFF_SMSCORE_POINTS            = 0x5C;
constexpr size_t OFF_SMSCORE_ROUND_POINTS      = 0x60;
constexpr size_t OFF_SMSCORE_ELIMS             = 0x64;
constexpr size_t OFF_SMSCORE_DEATHS            = 0x68;
constexpr size_t OFF_SMSCORE_DMG_INFLICTED     = 0x70;
constexpr size_t OFF_SMSCORE_DMG_TAKEN         = 0x74;

constexpr size_t OFF_TARGET_VIS_CLSID          = 0x20;
constexpr size_t OFF_TARGET_VIS_PTR            = 0x28;
constexpr size_t OFF_CHARVIS_AIM_PITCH         = 0x40;
constexpr size_t OFF_CHARVIS_AIM_YAW           = 0x44;
constexpr size_t OFF_CHARVIS_POS               = 0x48;
constexpr size_t OFF_CHARVIS_EYE_HEIGHT        = 0x94;
constexpr size_t OFF_CHARVIS_BODY_QUAT         = 0x98;  // w, x, y, z (0x1401BC9D0)
constexpr size_t OFF_CHARVIS_FLAGS_290         = 0x290; // bits [18..25] = DiscontinuityCount (0x046D495 / 0x08DDB72)
constexpr size_t OFF_CHARVIS_SKEL_INST         = 0x3B0;

constexpr size_t OFF_CHARMGR_LIST_PTR          = 0x50;
constexpr size_t OFF_CHARMGR_LIST_CNT          = 0x58;

constexpr size_t OFF_SKELINST_SETUP            = 0x00;  // +0x18 = CPlugSkel*
constexpr size_t OFF_SKELINST_JOINTS           = 0x08;  // GmIso4* model-space joints
constexpr size_t OFF_SKELINST_JCOUNT           = 0x10;  // uint32_t

constexpr size_t OFF_PLUGSKEL_JCOUNT           = 0x1C;  // uint16_t
constexpr size_t OFF_PLUGSKEL_NAMEIDS          = 0x20;  // uint32_t* CMwId[]
constexpr size_t OFF_PLUGSKEL_NAMECNT          = 0x28;  // uint32_t
constexpr size_t OFF_PLUGSKEL_PARENTS          = 0x30;  // uint16_t* (0xFFFF = root)
constexpr size_t OFF_PLUGSKEL_RESTPOSE         = 0x40;  // GmIso4* model-space bind pose

constexpr size_t OFF_SMINPUT_MOVE_LEFT         = 0x00;
constexpr size_t OFF_SMINPUT_MOVE_FWD          = 0x04;
constexpr size_t OFF_SMINPUT_BUTTONS           = 0x14;

constexpr uint32_t SM_BTNBIT_ACTION            = 0x0001u | 0x0100u;
constexpr uint32_t SM_BTNBIT_SHOOT             = 0x0002u;
constexpr uint32_t SM_BTNBIT_JUMP              = 0x0080u;
constexpr uint32_t SM_BTNBIT_SLOT1             = 0x0400u | 0x0200u | 0x4000u;
constexpr uint32_t SM_BTNBIT_SLOT2             = 0x0800u | 0x0040u | 0x8000u;
constexpr uint32_t SM_BTNBIT_SLOT3             = 0x1000u;
constexpr uint32_t SM_BTNBIT_SLOT4             = 0x2000u;

struct alignas(16) MwStrView {
    const char* ptr;
    uint32_t len;
    uint32_t pad;
};

using PFN_CamCtrlUpdate          = void(__fastcall*)(void* camCtrl, void* timeCtx);
using PFN_CharVisPostCamVis      = void(__fastcall*)(void* mgr, void* arg2, void* hiddenIds, void* arg4);
using PFN_MwIdFromStr            = void(__fastcall*)(uint32_t* outId, const MwStrView* str);
using PFN_SmBuildPlayerInput     = void(__fastcall*)(
    uint32_t camMode,
    void* arg2,
    void* arg3,
    float dtOrSens,
    float arg5,
    void* prevPadState,
    void* curPadState,
    void* kbState,
    void* stateOut,
    void* outInput,
    float* outDeltaYaw,
    float* outDeltaPitch
);
using PFN_SetupPickRay           = void(__fastcall*)(void* vp, void* cam, void* overlay);
using PFN_GetCameraResult         = int(__fastcall*)(void* camCtrl, void* outResult);
using PFN_EditorOrbitalComputeLoc = void(__fastcall*)(void* camCtrl, int flag);
using PFN_PainterProject          = void(__fastcall*)(void* painter, float mouseX, float mouseY, int isApply, uint64_t unusedArg5, int isSymmetryPass);
using PFN_PainterVoid             = void(__fastcall*)(void* painter);
using PFN_PainterFloat            = void(__fastcall*)(void* painter, float delta);
using PFN_MeshComputeWorldRay     = void(__fastcall*)(void* helper, const float* mouseNDC, float* outOriginW, float* outDirW, int isOrtho);
using PFN_MeshGetMousePosNDC      = int(__fastcall*)(void* helper, float* outNdc);
using PFN_MwIdToCStr              = const char*(__fastcall*)(const uint32_t* pMwId);
using PFN_CollectionIdToCStr      = const char*(__fastcall*)(const uint32_t* pCollId);
using PFN_SceneFindVehicleVis     = SceneEntityHandle*(__fastcall*)(SceneEntityHandle* outHandle, void* scene, const void* entityId16, uint32_t targetClsid);
using PFN_RenderPssmCascades      = void(__fastcall*)(void* vp, void* lightList, void* cam);
using PFN_ComputePssmSplits       = void(__fastcall*)(void* pssmCfg);
using PFN_RenderFrame             = void(__fastcall*)(void* vp);
using PFN_EndStereoEye            = int(__fastcall*)(void* vp);

PFN_HeavyUpdate             g_origHeavyUpdate             = nullptr;
PFN_BeginCamRender          g_origBeginCamRender          = nullptr;
PFN_EndCamRender            g_origEndCamRender            = nullptr;
PFN_RenderOverlaysInner     g_origRenderOverlaysInner     = nullptr;
PFN_GetSwapChainTargetSize  g_origGetSwapChainTargetSize  = nullptr;
PFN_CamCtrlUpdate           g_origVehicleInternalUpdate   = nullptr;
PFN_CamCtrlUpdate           g_origSmFirstPersonUpdate     = nullptr;
PFN_CamCtrlUpdate           g_origSmThirdPersonUpdate     = nullptr;
PFN_SmBuildPlayerInput      g_origSmBuildPlayerInput      = nullptr;
PFN_CharVisPostCamVis       g_origCharVisPostCamVis       = nullptr;
PFN_MwIdFromStr             g_fnMwIdFromStr               = nullptr;

std::atomic<uint64_t>         g_smCamSeq{ 0 };
std::atomic<uint64_t>         g_smLastFpSeq{ 0 };
std::atomic<uint64_t>         g_smLastTpSeq{ 0 };
std::atomic<ULONGLONG>        g_smLastCamUpdateMs{ 0 };
std::atomic<bool>             g_loggedFirstOverrideSm{ false };
std::atomic<bool>             g_loggedSmCamActive{ false };
std::atomic<bool>             g_loggedSmFirstBtnInject{ false };
std::atomic<bool>             g_loggedSmUnhideBody{ false };
std::atomic<bool>             g_loggedSmBodyIkActive{ false };
std::atomic<uint32_t>         g_loggedSmTeleportCount{ 0 };
std::atomic<uintptr_t>        g_cachedSmPgPtr{ 0 };
std::atomic<bool>             g_cachedSmPgResult{ false };
std::atomic<ULONGLONG>        g_cachedSmPgMs{ 0 };

std::mutex                    g_smMutex;
bool                          g_smInFirstPerson = true;
bool                          g_smHasCharVis = false;
void*                         g_smLocalCharVis = nullptr;
float                         g_smLastCharPos[3] = { 0.0f, 0.0f, 0.0f };
float                         g_smLastCharEyeHeight = 1.62f;
float                         g_smLastCharBodyQuat[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; // x, y, z, w
bool                          g_smHasLastDiscontinuity = false;
uint8_t                       g_smLastDiscontinuityCount = 0;
float                         g_smCamOriginFromCharPos[3] = { 0.0f, 1.62f, 0.0f };
bool                          g_smHasCamOriginOffset = false;
float                         g_smLastEffScale = 1.0f;
float                         g_smLastCharAimYaw = 0.0f;
float                         g_smLastCharAimPitch = 0.0f;
ULONGLONG                     g_smLastCharVisMs = 0;
bool                          g_smPlayspaceInited = false;
float                         g_smPlayspaceYaw = 0.0f;
float                         g_smPendingYaw = 0.0f;
float                         g_smPendingPitch = 0.0f;
ULONGLONG                     g_smPendingMs = 0;
ULONGLONG                     g_smLastTickMs = 0;
int                           g_smLastEffAimMode = -1;

struct SmCombatTracker {
    void*     prevPlayer = nullptr;
    int32_t   prevWeapon = 0;
    bool      prevActionWeapon = false;
    bool      prevSpawned = false;
    int32_t   prevCurAmmo = 0;
    uint32_t  prevChangeTime = 0xFFFFFFFFu;
    int32_t   prevArmor = 0;
    int32_t   prevStamina = 0;
    int32_t   prevDmgTaken = 0;
    int32_t   prevDmgInflicted = 0;
    int32_t   prevElims = 0;
    uint64_t  staminaDrainUntilMs = 0;

    uint64_t  lastPollMs = 0;
    uint64_t  lastShotMs = 0;
    int32_t   lastShotWeapon = 0;
    uint32_t  shotEventSeq = 0;
    uint64_t  lastHitTakenMs = 0;
    int32_t   lastDamageTakenDelta = 0;
    uint32_t  hitTakenEventSeq = 0;
    uint64_t  lastHitInflictedMs = 0;
    uint32_t  hitInflictedEventSeq = 0;
    uint64_t  lastElimMs = 0;
    uint32_t  elimEventSeq = 0;
    bool      lastHitHasDir = false;
    float     lastHitWorldDir[3] = { 0.0f, 0.0f, 0.0f };

    ShootManiaHudData cachedHud{};
};

struct SmRecoilSpring {
    float    backM = 0.0f;
    float    pitchRad = 0.0f;
    float    rollRad = 0.0f;
    float    decayRate = 13.0f;
    int      rollSign = 1;
    uint32_t appliedShotSeq = 0;
    LONGLONG lastQpc = 0;
};

std::mutex      g_smHudMutex;
SmCombatTracker g_smTracker{};
SmRecoilSpring  g_smRecoilSpring{};

float WrapAnglePi(float a) {
    if (!std::isfinite(a)) return 0.0f;
    constexpr float kTwoPi = 6.2831853071795864769f;
    constexpr float kPi    = 3.1415926535897932385f;
    a = std::fmod(a + kPi, kTwoPi);
    if (a < 0.0f) a += kTwoPi;
    return a - kPi;
}
PFN_CamCtrlUpdate           g_origTrackManiaRaceUpdate    = nullptr;
PFN_CamCtrlUpdate           g_origTrackManiaRace2Update   = nullptr;
PFN_CamCtrlUpdate           g_origTrackManiaRace3Update   = nullptr;
PFN_CamCtrlUpdate           g_origEditorOrbitalUpdate     = nullptr;
PFN_CamCtrlUpdate           g_origOrbital3dUpdate         = nullptr;
PFN_SetupPickRay            g_origSetupPickRay            = nullptr;
PFN_GetCameraResult         g_origGetCameraResult         = nullptr;
PFN_PainterProject          g_origPainterProject          = nullptr;
PFN_MeshComputeWorldRay     g_origMeshComputeWorldRay     = nullptr;
PFN_MeshGetMousePosNDC      g_origMeshGetMousePosNDC      = nullptr;

PFN_CamGetLoc               g_fnCamGetLoc                 = nullptr;
PFN_CamSetLoc               g_fnCamSetLoc                 = nullptr;
PFN_CamGetFrustum           g_fnCamGetFrustum             = nullptr;
PFN_CamSetFrustum             g_fnCamSetFrustum             = nullptr;
PFN_EditorOrbitalComputeLoc g_fnEditorOrbitalComputeLoc   = nullptr;
PFN_PainterVoid             g_fnPainterUndo               = nullptr;
PFN_PainterVoid             g_fnPainterRedo               = nullptr;
PFN_PainterVoid             g_fnPainterToggleSymmetry     = nullptr;
PFN_PainterVoid             g_fnPainterToggleColorPicker  = nullptr;
PFN_PainterFloat            g_fnPainterAdjustScale        = nullptr;
PFN_PainterFloat            g_fnPainterAdjustRoll         = nullptr;
PFN_PainterFloat            g_fnPainterAdjustOpacity      = nullptr;
PFN_PainterFloat            g_fnPainterAdjustShininess    = nullptr;
PFN_MwIdToCStr              g_fnMwIdToCStr                = nullptr;
PFN_CollectionIdToCStr      g_fnCollectionIdToCStr        = nullptr;
PFN_SceneFindVehicleVis     g_fnSceneFindVehicleVis       = nullptr;
PFN_RenderPssmCascades      g_origRenderPssmCascades      = nullptr;
PFN_ComputePssmSplits       g_origComputePssmSplits       = nullptr;
PFN_RenderFrame             g_origRenderFrame             = nullptr;
PFN_EndStereoEye            g_origEndStereoEye            = nullptr;

thread_local int  t_renderFrameDepth = 0;
thread_local bool t_dualEyeActive    = false;
thread_local int  t_dualEyePass      = 0;
thread_local bool t_rearMirrorPass   = false;

std::atomic<bool>     g_rearMirrorPassActive{ false };
std::atomic<bool>     g_cachedIsSpectatorOrReplay{ false };
std::atomic<bool>     g_cachedTabletopActive{ false };
std::atomic<bool>     g_loggedFirstRearMirror{ false };
std::atomic<bool>     g_loggedFirstTabletop{ false };

std::mutex g_tabletopMutex;
float      g_tabletopPan[3] = { 0.0f, 0.0f, 0.0f };
float      g_tabletopYaw = 0.0f;
float      g_tabletopPitch = -0.48f; // ~ -27.5 deg tabletop look-down angle
bool       g_tabletopCockpitOverride = false;
float      g_tabletopSmoothTarget[3] = { 0.0f, 0.0f, 0.0f };
bool       g_tabletopHasSmoothTarget = false;
ULONGLONG  g_tabletopLastFrameMs = 0;

// VR Photo Mode (Free 6DoF camera in Replays / Spectator)
std::atomic<bool> g_photoModeActive{ false };
std::mutex g_photoCamMutex;
bool       g_photoCamSeeded = false;
float      g_photoCamPos[3] = { 0.0f, 0.0f, 0.0f };
float      g_photoCamYaw = 0.0f;

// ShootMania enemy & local velocity cache for 3D damage direction indicator
struct SmEnemySnap {
    float pos[3];
    float aimYaw;
    float aimPitch;
};
std::mutex  g_smDirMutex;
SmEnemySnap g_smEnemies[24] = {};
int         g_smEnemyCount = 0;
bool        g_smHasLocalVel = false;
float       g_smLocalPrevPos[3] = {};
float       g_smLocalVelXZ[2] = {};
float       g_smLocalPrevVelXZ[2] = {};
ULONGLONG   g_smLocalPosMs = 0;
float       g_smLiveCamFwdW[3] = { 0.0f, 0.0f, 1.0f };
float       g_smLiveCamLeftW[3] = { 1.0f, 0.0f, 0.0f };

// Native ManiaPlanet Chat reader cache
std::mutex     g_chatMutex;
VRChatSnapshot g_chatCache{};
uint64_t       g_chatLastPollMs = 0;
uint64_t       g_chatLastHash = 0;
std::atomic<uintptr_t> g_lastSeenMapPtrForSeq{ 0 };
std::atomic<uint32_t>  g_mapChangeSeq{ 0 };

std::atomic<float>    g_lastSceneNearZ{ 0.03f };
std::atomic<float>    g_lastSceneFarZ{ 50000.0f };
std::atomic<uint32_t> g_lastSceneZMode{ 2u };
std::atomic<float>    g_lastWorldCamX{ 0.0f };
std::atomic<float>    g_lastWorldCamY{ 0.0f };
std::atomic<float>    g_lastWorldCamZ{ 0.0f };
std::atomic<bool>     g_lastWorldCamValid{ false };
std::atomic<uintptr_t> g_currentRootMapPtr{ 0 };
std::atomic<bool>     g_loggedPssmNative{ false };

std::atomic<bool>  g_installed{ false };
std::atomic<bool>  g_loggedFirstOverrideMenu{ false };
std::atomic<bool>  g_loggedFirstOverrideRace{ false };
std::atomic<bool>  g_loggedFirstOverrideEditor{ false };
std::atomic<bool>  g_loggedFirstEditorWorldPick{ false };
std::atomic<bool>  g_loggedFirstPainterSpray{ false };
std::atomic<bool>  g_loggedFirstOrbital3d{ false };
std::atomic<bool>  g_loggedFirstEditorOrbital{ false };
std::atomic<bool>  g_loggedFirstMeshRay{ false };
std::atomic<bool>  g_loggedFirstChassis{ false };
std::atomic<bool>  g_loggedFirstTelemetry{ false };
std::atomic<bool>  g_loggedCarModel{ false };
std::atomic<bool>  g_loggedResOverride{ false };
std::atomic<bool>  g_loggedSecondaryMenuCam{ false };
std::atomic<bool>  g_loggedOverlay3dMenuCam{ false };
std::atomic<bool>  g_loggedEditorOverlay3dCam{ false };
std::atomic<bool>  g_loggedMenuPickDecouple{ false };
std::atomic<bool>  g_loggedPreventCarHide{ false };
std::atomic<bool>  g_loggedCamPickerRestore{ false };
std::atomic<uint32_t> g_leakedStackLogCount{ 0 };
std::atomic<void*> g_app{ nullptr };
std::atomic<uintptr_t> g_exeBase{ 0 };
std::atomic<uintptr_t> g_exeSize{ 0 };
std::atomic<uint64_t> g_camTickSeq{ 0 };
std::atomic<uint64_t> g_lastEditorCamSeq{ 0 };
std::atomic<uint64_t> g_lastRaceCamSeq{ 0 };
std::atomic<bool>  g_cachedInEditor{ false };
std::atomic<int>   g_cachedEditorKind{ EDITOR_NONE };
std::atomic<bool>  g_cachedHasActiveMenus{ false };

std::mutex g_editorStateMutex;
char       g_cachedEditorClassName[96] = {};
bool       g_prevLoggedInEditor = false;
int        g_prevLoggedEditorKind = -1;
char       g_prevLoggedEditorClass[96] = {};
bool       g_prevLoggedEditorHasMenu = false;
void*      g_editorBaselinePtr = nullptr;
uint32_t   g_editorBaselineMenus = 0;
PainterLiveState g_painterLiveState{};

std::mutex g_editorCtrlMutex;
bool       g_hasEditorCtrlLoc = false;
GmIso4     g_editorCtrlLoc{};
float      g_editorCtrlPosW[3] = {};
GmFrustum  g_lastPainterProjF{};
bool       g_hasLastPainterProjF = false;
ULONGLONG  g_editorCtrlLocMs = 0;

void*     g_lastMenuPickCam = nullptr;
ULONGLONG g_lastMenuPickCamMs = 0;
bool      g_hasLastMenuOrigPick = false;
float     g_lastMenuOrigPickNdcX = 0.0f;
float     g_lastMenuOrigPickNdcY = 0.0f;
float     g_lastMenuOrigPickTanX = 0.0f;
float     g_lastMenuOrigPickTanY = 0.0f;
ULONGLONG g_lastMenuOrigPickMs = 0;

std::mutex g_diagMutex;
bool       g_hasMenuDiag = false;
float      g_prevRawL = 0.0f, g_prevRawR = 0.0f, g_prevRawB = 0.0f, g_prevRawT = 0.0f;
float      g_prevEffL = 0.0f, g_prevEffR = 0.0f, g_prevEffB = 0.0f, g_prevEffT = 0.0f;
uint32_t   g_prevFovRectEn = 0;
float      g_prevMenuFarZ = 0.0f;

std::mutex g_chassisMutex;
GmIso4     g_carChassis{};
ULONGLONG  g_carChassisMs = 0;

struct Vec3 {
    float x, y, z;
    Vec3 operator+(const Vec3& o) const { return { x + o.x, y + o.y, z + o.z }; }
    Vec3 operator-(const Vec3& o) const { return { x - o.x, y - o.y, z - o.z }; }
    Vec3 operator*(float s) const { return { x * s, y * s, z * s }; }
};

std::mutex g_telemetryMutex;
VehicleTelemetry g_vehicleTelemetry{};
uint64_t   g_vehicleTelemetryMs = 0;
bool       g_hasPrevDerivChassis = false;
GmIso4     g_prevDerivChassis{};
float      g_prevDerivSpeedMs = 0.0f;
LARGE_INTEGER g_prevDerivQpc{};
bool       g_hasPrevVelWorld = false;
Vec3       g_prevVelWorld{};
float      g_smoothGForceLatM = 0.0f;
float      g_smoothGForceVertM = 0.0f;
float      g_smoothGForceLonM = 0.0f;
float      g_smoothLookToApexYaw = 0.0f;
int        g_prevWheelsContact = -1;
int        g_prevEngineGear = -99;
char       g_lastLoggedCarModel[64] = {};
std::atomic<uint32_t> g_carModelVersion{ 0 };

struct MapWaypoint {
    float   x;
    float   y;
    float   z;
    int32_t order;
    uint8_t isFinish;
    uint8_t isCp;
};
constexpr int kMaxCachedWaypoints = 256;

std::mutex g_raceHudMutex;
void*      g_cachedCpMap = nullptr;
uint32_t   g_cachedCpBlockCnt = 0;
int32_t    g_cachedCpCount = 0;
void*      g_cachedWpMap = nullptr;
uint32_t   g_cachedWpBlockCnt = 0;
MapWaypoint g_cachedWaypoints[kMaxCachedWaypoints] = {};
int        g_cachedWaypointCount = 0;
int32_t    g_prevCpProgress = 0;
uint64_t   g_lastCpCrossMs = 0;

struct ScopedIntGuard {
    int& val;
    explicit ScopedIntGuard(int& v) : val(v) { ++val; }
    ~ScopedIntGuard() { --val; }
    ScopedIntGuard(const ScopedIntGuard&) = delete;
    ScopedIntGuard& operator=(const ScopedIntGuard&) = delete;
};

// Isolated SEH memory helpers (no C++ objects on stack)
bool SafeReadPtr(const void* addr, void** outVal) {
    if (!addr || !outVal) return false;
    __try {
        *outVal = *reinterpret_cast<void* const*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWritePtr(void* addr, void* val) {
    if (!addr) return false;
    __try {
        *reinterpret_cast<void**>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU32(const void* addr, uint32_t* outVal) {
    if (!addr || !outVal) return false;
    __try {
        *outVal = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteU32(void* addr, uint32_t val) {
    if (!addr) return false;
    __try {
        *reinterpret_cast<uint32_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadFloat4(const void* addr, float out[4]) {
    if (!addr || !out) return false;
    __try {
        const float* p = static_cast<const float*>(addr);
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
        out[3] = p[3];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadFloat2(const void* addr, float out[2]) {
    if (!addr || !out) return false;
    __try {
        const float* p = static_cast<const float*>(addr);
        out[0] = p[0];
        out[1] = p[1];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadFloat(const void* addr, float* outVal) {
    if (!addr || !outVal) return false;
    __try {
        *outVal = *reinterpret_cast<const float*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadFloat3(const void* addr, float out[3]) {
    if (!addr || !out) return false;
    __try {
        const float* p = static_cast<const float*>(addr);
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteFloat(void* addr, float val) {
    if (!addr) return false;
    __try {
        *reinterpret_cast<float*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteFloat2(void* addr, float a, float b) {
    if (!addr) return false;
    __try {
        float* p = static_cast<float*>(addr);
        p[0] = a;
        p[1] = b;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteFloat3(void* addr, float a, float b, float c) {
    if (!addr) return false;
    __try {
        float* p = static_cast<float*>(addr);
        p[0] = a;
        p[1] = b;
        p[2] = c;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadFrustum(const void* addr, GmFrustum* out) {
    if (!addr || !out) return false;
    __try {
        *out = *reinterpret_cast<const GmFrustum*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteFrustum(void* addr, const GmFrustum& f) {
    if (!addr) return false;
    __try {
        *reinterpret_cast<GmFrustum*>(addr) = f;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct PssmRestoreEntry {
    void* pssmCfg = nullptr;
    float origNF[5] = {};
    float origDistScale = 1.0f;
    float origSkipStaticScale = 0.0f;
};
static thread_local bool t_inPssmRender = false;
static thread_local void* t_dualEyePssmVp = nullptr;
static std::atomic<bool> g_loggedDualEyePssmReuse{ false };
static thread_local PssmRestoreEntry t_pssmRestores[4] = {};
static thread_local int t_pssmRestoreCount = 0;

bool SafeReadPssmParams(const void* pssmCfg, uint32_t& activeCount, float nf[5], float& distScale, float& skipScale) {
    activeCount = 0;
    distScale = 1.0f;
    skipScale = 0.0f;
    for (int i = 0; i < 5; ++i) nf[i] = 0.0f;
    if (reinterpret_cast<uintptr_t>(pssmCfg) <= 0x10000) return false;
    __try {
        const char* p = static_cast<const char*>(pssmCfg);
        activeCount = *reinterpret_cast<const uint32_t*>(p + 0x90);
        const float* pNF = reinterpret_cast<const float*>(p + 0x6C);
        for (int i = 0; i < 5; ++i) nf[i] = pNF[i];
        distScale = *reinterpret_cast<const float*>(p + 0x80);
        skipScale = *reinterpret_cast<const float*>(p + 0x84);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWritePssmParams(void* pssmCfg, const float nf[5], float distScale, float skipScale) {
    if (reinterpret_cast<uintptr_t>(pssmCfg) <= 0x10000) return false;
    __try {
        char* p = static_cast<char*>(pssmCfg);
        float* pNF = reinterpret_cast<float*>(p + 0x6C);
        for (int i = 0; i < 5; ++i) pNF[i] = nf[i];
        *reinterpret_cast<float*>(p + 0x80) = distScale;
        *reinterpret_cast<float*>(p + 0x84) = skipScale;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadCamViewportRect(const void* cam, float outRect[4]) {
    if (!cam || !outRect) return false;
    __try {
        const uintptr_t* tlsArray = reinterpret_cast<const uintptr_t*>(__readgsqword(0x58));
        if (!tlsArray) return false;
        const char* tlsBlock = reinterpret_cast<const char*>(tlsArray[0]);
        if (!tlsBlock) return false;
        const uint32_t tlsSlot = *reinterpret_cast<const uint32_t*>(tlsBlock + 0x20);
        if (tlsSlot >= 8) return false;
        const float* p = reinterpret_cast<const float*>(
            static_cast<const char*>(cam) + (static_cast<size_t>(tlsSlot) + 10u) * 40u);
        outRect[0] = p[0];
        outRect[1] = p[1];
        outRect[2] = p[2];
        outRect[3] = p[3];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCheckIsInRace(void* app) {
    if (!app) return false;
    __try {
        const char* base = static_cast<const char*>(app);
        void* playground = *reinterpret_cast<void* const*>(base + OFF_APP_CURRENT_PLAYGROUND);
        uint32_t activeMenus = *reinterpret_cast<const uint32_t*>(base + OFF_APP_ACTIVE_MENUS_COUNT);
        return (playground != nullptr && activeMenus == 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadEditorHeader(void* app, void** outPlayground, void** outEditor,
                          uint32_t* outActiveMenus, void** outMenuPainter = nullptr) {
    if (outPlayground) *outPlayground = nullptr;
    if (outEditor) *outEditor = nullptr;
    if (outActiveMenus) *outActiveMenus = 0;
    if (outMenuPainter) *outMenuPainter = nullptr;
    if (reinterpret_cast<uintptr_t>(app) <= 0x10000) return false;
    __try {
        const char* base = static_cast<const char*>(app);
        void* pg = *reinterpret_cast<void* const*>(base + OFF_APP_CURRENT_PLAYGROUND);
        void* ed = *reinterpret_cast<void* const*>(base + OFF_APP_EDITOR);
        uint32_t menus = *reinterpret_cast<const uint32_t*>(base + OFF_APP_ACTIVE_MENUS_COUNT);
        void* menuPainter = nullptr;
        void* menuMgr = *reinterpret_cast<void* const*>(base + OFF_APP_MENUS);
        if (reinterpret_cast<uintptr_t>(menuMgr) > 0x10000) {
            void* mp = *reinterpret_cast<void* const*>(
                static_cast<const char*>(menuMgr) + OFF_MENUS_PAINTER);
            if (reinterpret_cast<uintptr_t>(mp) > 0x10000) {
                menuPainter = mp;
            }
        }
        if (outPlayground) *outPlayground = pg;
        if (outEditor) *outEditor = ed;
        if (outActiveMenus) *outActiveMenus = menus;
        if (outMenuPainter) *outMenuPainter = menuPainter;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeClassifyEditor(void* editor, uintptr_t exeBase, uintptr_t exeSize,
                        int* outKind, char* outClassName, size_t cap) {
    if (outKind) *outKind = EDITOR_NONE;
    if (outClassName && cap > 0) outClassName[0] = '\0';
    if (reinterpret_cast<uintptr_t>(editor) <= 0x10000 || exeBase == 0 || exeSize == 0) {
        return false;
    }
    const uintptr_t exeEnd = exeBase + exeSize;
    __try {
        void** vt = *reinterpret_cast<void***>(editor);
        uintptr_t vtAddr = reinterpret_cast<uintptr_t>(vt);
        if (vtAddr < exeBase || vtAddr + 24 > exeEnd) {
            return false;
        }
        uintptr_t fnAddr = reinterpret_cast<uintptr_t>(vt[2]);
        if (fnAddr < exeBase || fnAddr + 8 > exeEnd) {
            return false;
        }
        const uint8_t* code = reinterpret_cast<const uint8_t*>(fnAddr);
        if (code[0] == 0xE9) {
            int32_t jdisp = 0;
            std::memcpy(&jdisp, code + 1, sizeof(jdisp));
            fnAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 5) + static_cast<intptr_t>(jdisp));
            if (fnAddr < exeBase || fnAddr + 8 > exeEnd) {
                return false;
            }
            code = reinterpret_cast<const uint8_t*>(fnAddr);
        }
        if (code[0] != 0x48 || code[1] != 0x8D || code[2] != 0x05 || code[7] != 0xC3) {
            return false;
        }
        int32_t disp = 0;
        std::memcpy(&disp, code + 3, sizeof(disp));
        const uintptr_t ciAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 7) + static_cast<intptr_t>(disp));
        if (ciAddr < exeBase || ciAddr + sizeof(CMwClassInfoRaw) > exeEnd) {
            return false;
        }
        const CMwClassInfoRaw* ci = reinterpret_cast<const CMwClassInfoRaw*>(ciAddr);

        const char* leafName = ci->className;
        if (leafName && outClassName && cap > 1 &&
            reinterpret_cast<uintptr_t>(leafName) >= exeBase &&
            reinterpret_cast<uintptr_t>(leafName) < exeEnd) {
            size_t i = 0;
            for (; i + 1 < cap; ++i) {
                unsigned char ch = static_cast<unsigned char>(leafName[i]);
                if (ch == '\0') break;
                if (ch < 0x20 || ch > 0x7E) {
                    i = 0;
                    break;
                }
                outClassName[i] = static_cast<char>(ch);
            }
            outClassName[i] = '\0';
        }

        int kind = EDITOR_OTHER;
        const CMwClassInfoRaw* cur = ci;
        for (int hop = 0; hop < 16 && cur != nullptr; ++hop) {
            uintptr_t curAddr = reinterpret_cast<uintptr_t>(cur);
            if (curAddr < exeBase || curAddr + sizeof(CMwClassInfoRaw) > exeEnd) {
                break;
            }
            const uint32_t cid = cur->classId;
            if (cid == CLSID_CGameCtnPainter) {
                kind = EDITOR_PAINTER;
                break;
            }
            if (cid == CLSID_CGameEditorMesh) {
                kind = EDITOR_MESH;
                break;
            }
            if (cid == CLSID_CGameCtnEditorCommon) {
                kind = EDITOR_MAP;
                break;
            }
            if (cid == CLSID_CGameEditorItem || cid == CLSID_CGameEditorVehicle) {
                kind = EDITOR_ITEM_VEHICLE;
                break;
            }
            if (cid == CLSID_CGameCtnMediaTracker) {
                kind = EDITOR_MEDIATRACKER;
                break;
            }
            cur = cur->parent;
        }
        if (outKind) *outKind = kind;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadPainterCam(void* painter, void** outCam) {
    if (outCam) *outCam = nullptr;
    if (reinterpret_cast<uintptr_t>(painter) <= 0x10000) return false;
    __try {
        void* v1 = *reinterpret_cast<void* const*>(static_cast<const char*>(painter) + OFF_PAINTER_VIEW_CONT);
        if (reinterpret_cast<uintptr_t>(v1) <= 0x10000) return false;
        void* v2 = *reinterpret_cast<void* const*>(static_cast<const char*>(v1) + 0xF0);
        if (reinterpret_cast<uintptr_t>(v2) <= 0x10000) return false;
        void* cam = *reinterpret_cast<void* const*>(static_cast<const char*>(v2) + 0x48);
        if (reinterpret_cast<uintptr_t>(cam) <= 0x10000) return false;
        if (outCam) *outCam = cam;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadPickerHit(void* picker, uint32_t* outHasHit, float outHitW[3]) {
    if (outHasHit) *outHasHit = 0;
    if (reinterpret_cast<uintptr_t>(picker) <= 0x10000) return false;
    __try {
        const char* base = static_cast<const char*>(picker);
        uint32_t h = *reinterpret_cast<const uint32_t*>(base + OFF_PICKER_HAS_HIT);
        const float* p = reinterpret_cast<const float*>(base + OFF_PICKER_HIT_WORLD);
        if (outHasHit) *outHasHit = h;
        if (outHitW) {
            outHitW[0] = p[0];
            outHitW[1] = p[1];
            outHitW[2] = p[2];
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadPainterLiveState(void* painter, int* outMode, uint32_t* outSym, uint32_t* outEye) {
    if (outMode) *outMode = 0;
    if (outSym) *outSym = 0;
    if (outEye) *outEye = 0;
    if (reinterpret_cast<uintptr_t>(painter) <= 0x10000) return false;
    __try {
        const char* base = static_cast<const char*>(painter);
        if (outMode) *outMode = *reinterpret_cast<const int*>(base + OFF_PAINTER_MODE);
        if (outSym)  *outSym  = *reinterpret_cast<const uint32_t*>(base + OFF_PAINTER_SYMMETRY);
        if (outEye)  *outEye  = *reinterpret_cast<const uint32_t*>(base + OFF_PAINTER_EYEDROPPER);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallPainterVoid(PFN_PainterVoid fn, void* painter) {
    if (!fn || reinterpret_cast<uintptr_t>(painter) <= 0x10000) return false;
    __try {
        fn(painter);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCallPainterFloat(PFN_PainterFloat fn, void* painter, float val) {
    if (!fn || reinterpret_cast<uintptr_t>(painter) <= 0x10000) return false;
    __try {
        fn(painter, val);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadTargetChassis(void* camCtrl, GmIso4* outLoc) {
    if (!camCtrl || !outLoc) return false;
    __try {
        void* targetInfo = *reinterpret_cast<void* const*>(
            static_cast<const char*>(camCtrl) + OFF_CAMCTRL_TARGET_INFO);
        if (!targetInfo) return false;
        const GmIso4* loc = reinterpret_cast<const GmIso4*>(
            static_cast<const char*>(targetInfo) + OFF_TARGET_CHASSIS_LOC);
        *outLoc = *loc;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeObjectHasClassId(const void* obj, uint32_t targetClsid, uintptr_t exeBase, uintptr_t exeSize) {
    if (reinterpret_cast<uintptr_t>(obj) <= 0x10000 || exeBase == 0 || exeSize == 0) {
        return false;
    }
    const uintptr_t exeEnd = exeBase + exeSize;
    __try {
        void** vt = *reinterpret_cast<void** const*>(obj);
        uintptr_t vtAddr = reinterpret_cast<uintptr_t>(vt);
        if (vtAddr < exeBase || vtAddr + 24 > exeEnd) {
            return false;
        }
        uintptr_t fnAddr = reinterpret_cast<uintptr_t>(vt[2]);
        if (fnAddr < exeBase || fnAddr + 8 > exeEnd) {
            return false;
        }
        const uint8_t* code = reinterpret_cast<const uint8_t*>(fnAddr);
        if (code[0] == 0xE9) {
            int32_t jdisp = 0;
            std::memcpy(&jdisp, code + 1, sizeof(jdisp));
            fnAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 5) + static_cast<intptr_t>(jdisp));
            if (fnAddr < exeBase || fnAddr + 8 > exeEnd) {
                return false;
            }
            code = reinterpret_cast<const uint8_t*>(fnAddr);
        }
        if (code[0] != 0x48 || code[1] != 0x8D || code[2] != 0x05 || code[7] != 0xC3) {
            return false;
        }
        int32_t disp = 0;
        std::memcpy(&disp, code + 3, sizeof(disp));
        const uintptr_t ciAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 7) + static_cast<intptr_t>(disp));
        const CMwClassInfoRaw* cur = reinterpret_cast<const CMwClassInfoRaw*>(ciAddr);
        for (int hop = 0; hop < 16 && cur != nullptr; ++hop) {
            uintptr_t curAddr = reinterpret_cast<uintptr_t>(cur);
            if (curAddr < exeBase || curAddr + sizeof(CMwClassInfoRaw) > exeEnd) {
                break;
            }
            if (cur->classId == targetClsid) {
                return true;
            }
            cur = cur->parent;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadNodFidRawPtr(const void* nod, void** outFid) {
    if (outFid) *outFid = nullptr;
    if (reinterpret_cast<uintptr_t>(nod) <= 0x10000 || !outFid) return false;
    __try {
        *outFid = *reinterpret_cast<void* const*>(static_cast<const char*>(nod) + OFF_NOD_FID);
        return reinterpret_cast<uintptr_t>(*outFid) > 0x10000;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outFid = nullptr;
        return false;
    }
}

bool SafeReadFidWStr(const void* fid, wchar_t* outW, size_t capW) {
    if (!outW || capW == 0) return false;
    outW[0] = L'\0';
    if (reinterpret_cast<uintptr_t>(fid) <= 0x10000) return false;
    __try {
        const char* base = static_cast<const char*>(fid);
        const wchar_t* wName = *reinterpret_cast<const wchar_t* const*>(base + OFF_FID_SHORT_FILENAME);
        uint32_t wLen = *reinterpret_cast<const uint32_t*>(base + OFF_FID_SHORT_LEN);
        if (reinterpret_cast<uintptr_t>(wName) <= 0x10000 || wLen == 0 || wLen > 256) {
            return false;
        }
        size_t n = (std::min)(static_cast<size_t>(wLen), capW - 1);
        for (size_t i = 0; i < n; ++i) {
            wchar_t ch = wName[i];
            if (ch == L'\0') {
                n = i;
                break;
            }
            outW[i] = ch;
        }
        outW[n] = L'\0';
        return n > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outW[0] = L'\0';
        return false;
    }
}

bool ExtractCleanCarStem(const wchar_t* rawW, char* outBuf, size_t cap) {
    if (!rawW || !outBuf || cap < 2) return false;
    outBuf[0] = '\0';

    const wchar_t* stemStart = rawW;
    for (const wchar_t* p = rawW; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') {
            stemStart = p + 1;
        }
    }

    char ascii[128] = {};
    size_t n = 0;
    for (const wchar_t* p = stemStart; *p != L'\0' && n + 1 < sizeof(ascii); ++p) {
        unsigned int uc = static_cast<unsigned int>(*p);
        if (uc >= 0x20 && uc <= 0x7E) {
            ascii[n++] = static_cast<char>(uc);
        } else {
            ascii[n++] = '_';
        }
    }
    ascii[n] = '\0';
    if (n == 0 || ascii[0] == '<') return false;

    auto stripSuffix = [&](const char* suffix) {
        const size_t sLen = std::strlen(suffix);
        if (n > sLen && _stricmp(ascii + (n - sLen), suffix) == 0) {
            n -= sLen;
            ascii[n] = '\0';
            return true;
        }
        return false;
    };
    if (!stripSuffix(".Skin.Pack.Gbx")) {
        if (!stripSuffix(".Pack.Gbx")) {
            if (!stripSuffix(".Vehicle.Gbx")) {
                if (!stripSuffix(".Item.Gbx")) {
                    if (!stripSuffix(".Solid2.Gbx")) {
                        if (!stripSuffix(".Mesh.Gbx")) {
                            if (!stripSuffix(".Gbx")) {
                                stripSuffix(".zip");
                            }
                        }
                    }
                }
            }
        }
    }

    char sanitized[64] = {};
    size_t si = 0;
    bool prevUnd = true;
    for (size_t i = 0; i < n && si + 1 < sizeof(sanitized); ++i) {
        unsigned char c = static_cast<unsigned char>(ascii[i]);
        bool ok = (std::isalnum(c) != 0) || c == '-' || c == '.';
        if (ok) {
            sanitized[si++] = static_cast<char>(c);
            prevUnd = false;
        } else if (!prevUnd) {
            sanitized[si++] = '_';
            prevUnd = true;
        }
    }
    while (si > 0 && sanitized[si - 1] == '_') --si;
    sanitized[si] = '\0';
    if (si == 0) return false;

    if (_stricmp(sanitized, "MainBody") == 0 ||
        _stricmp(sanitized, "Body") == 0 ||
        _stricmp(sanitized, "Car") == 0 ||
        _stricmp(sanitized, "Skin") == 0 ||
        _stricmp(sanitized, "Default") == 0 ||
        _stricmp(sanitized, "Unassigned") == 0 ||
        _stricmp(sanitized, "None") == 0 ||
        _stricmp(sanitized, "CarCommon") == 0 ||
        _stricmp(sanitized, "Vehicle") == 0 ||
        _stricmp(sanitized, "Standard") == 0 ||
        _stricmp(sanitized, "Base") == 0 ||
        _stricmp(sanitized, "Stock") == 0 ||
        _stricmp(sanitized, "Original") == 0) {
        return false;
    }

    snprintf(outBuf, cap, "%s", sanitized);
    return outBuf[0] != '\0';
}

bool TryReadFidStemAscii(const void* nod, uintptr_t exeBase, uintptr_t exeSize, char* outBuf, size_t cap) {
    if (!outBuf || cap == 0) return false;
    outBuf[0] = '\0';
    void* fid = nullptr;
    if (!SafeReadNodFidRawPtr(nod, &fid)) return false;
    if (!SafeObjectHasClassId(fid, CLSID_CSystemFidFile, exeBase, exeSize)) return false;
    wchar_t wName[160] = {};
    if (!SafeReadFidWStr(fid, wName, sizeof(wName) / sizeof(wName[0]))) return false;
    return ExtractCleanCarStem(wName, outBuf, cap);
}

bool IsOffRoadMaterialId(uint32_t mat) {
    switch (mat) {
        case 2:  // Grass
        case 5:  // Sand
        case 6:  // Dirt
        case 8:  // DirtRoad
        case 12: // Rock
        case 13: // Water
        case 14: // Wood
        case 17: // WetDirtRoad
        case 20: // WetGrass
        case 21: // Snow
        case 33: // Stone
        case 37: // SlidingWood
        case 49: // Forest
        case 50: // Wheat
            return true;
        default:
            return false;
    }
}

bool SafeReadVehicleVisSnapshot(void* camCtrl, RawVehicleVisData* outRaw, void** outVisModel, void** outSolidModel) {
    if (outVisModel) *outVisModel = nullptr;
    if (outSolidModel) *outSolidModel = nullptr;
    if (!camCtrl || !outRaw || !g_fnSceneFindVehicleVis) return false;
    std::memset(outRaw, 0, sizeof(*outRaw));

    __try {
        void* targetInfo = *reinterpret_cast<void* const*>(
            static_cast<const char*>(camCtrl) + OFF_CAMCTRL_TARGET_INFO);
        if (reinterpret_cast<uintptr_t>(targetInfo) <= 0x10000) return false;

        void* scene = *reinterpret_cast<void* const*>(
            static_cast<const char*>(targetInfo) + OFF_TARGET_SCENE);
        if (reinterpret_cast<uintptr_t>(scene) <= 0x10000) return false;

        alignas(16) uint8_t entId[16] = {};
        std::memcpy(entId, static_cast<const char*>(targetInfo) + OFF_TARGET_ENTITY_ID, 16);

        SceneEntityHandle handle{};
        g_fnSceneFindVehicleVis(&handle, scene, entId, CLSID_CSceneVehicleVis);
        if (handle.clsid != CLSID_CSceneVehicleVis || reinterpret_cast<uintptr_t>(handle.ptr) <= 0x10000) {
            return false;
        }

        const char* vis = static_cast<const char*>(handle.ptr);
        const char* st = vis + OFF_VIS_ASYNC_STATE;

        outRaw->speedMs    = *reinterpret_cast<const float*>(st + 0x74);
        outRaw->inputSteer = *reinterpret_cast<const float*>(st + 0x0C);
        outRaw->inputGas   = *reinterpret_cast<const float*>(st + 0x10);
        outRaw->isBraking  = (*reinterpret_cast<const uint32_t*>(st + 0x18)) != 0;
        outRaw->engineRpm  = *reinterpret_cast<const float*>(st + 0x134);
        outRaw->engineGear = *reinterpret_cast<const int32_t*>(st + 0x140);
        uint32_t turboFlag = *reinterpret_cast<const uint32_t*>(st + 0x150);
        float    turboProg = *reinterpret_cast<const float*>(st + 0x154);
        outRaw->isTurbo    = (turboFlag != 0);
        outRaw->turboRatio = outRaw->isTurbo ? (1.0f - turboProg) : 0.0f;
        outRaw->isSliding  = (*reinterpret_cast<const uint32_t*>(st + 0x15C)) != 0;

        int contact = 0;
        int skidding = 0;
        float maxSlip = 0.0f;
        bool offRoad = false;
        for (int wi = 0; wi < 4; ++wi) {
            const size_t wBase = 0x88 + static_cast<size_t>(wi) * 0x24;
            uint16_t mat16   = *reinterpret_cast<const uint16_t*>(st + wBase + 0x10);
            uint32_t wCont   = *reinterpret_cast<const uint32_t*>(st + wBase + 0x14);
            float    slipVal = *reinterpret_cast<const float*>(st + wBase + 0x18);

            const bool onGround = (wCont != 0);
            const float cleanSlip = (onGround && std::isfinite(slipVal) && slipVal > 0.0f) ? slipVal : 0.0f;
            const bool wheelSkid = onGround && (cleanSlip > 0.05f || outRaw->isSliding);
            const bool wheelOffRoad = onGround && IsOffRoadMaterialId(mat16);

            outRaw->wheels[wi].contact    = onGround;
            outRaw->wheels[wi].skidding   = wheelSkid;
            outRaw->wheels[wi].offRoad    = wheelOffRoad;
            outRaw->wheels[wi].materialId = onGround ? static_cast<uint32_t>(mat16) : 0xFFFFu;
            outRaw->wheels[wi].slipCoef   = cleanSlip;

            if (onGround) {
                ++contact;
                if (IsOffRoadMaterialId(mat16)) {
                    offRoad = true;
                }
                if (wheelSkid) {
                    ++skidding;
                }
                if (cleanSlip > maxSlip) {
                    maxSlip = cleanSlip;
                }
            }
        }
        uint32_t chosenMat = 0xFFFFu;
        for (int wi = 0; wi < 4; ++wi) {
            if (!outRaw->wheels[wi].contact) continue;
            const uint32_t m = outRaw->wheels[wi].materialId;
            if (chosenMat == 0xFFFFu) chosenMat = m;
            if (IsOffRoadMaterialId(m) || m == 3u || m == 7u || m == 26u || m == 30u) {
                chosenMat = m;
                break;
            }
        }
        outRaw->wheelsContact     = contact;
        outRaw->wheelsSkidding    = skidding;
        outRaw->maxWheelSlip      = maxSlip;
        outRaw->offRoadSurface    = offRoad;
        outRaw->primarySurfaceMat = chosenMat;

        void* visModel = *reinterpret_cast<void* const*>(vis + OFF_VIS_MODEL);
        if (outVisModel) *outVisModel = visModel;
        if (reinterpret_cast<uintptr_t>(visModel) > 0x10000 && outSolidModel) {
            *outSolidModel = *reinterpret_cast<void* const*>(static_cast<const char*>(visModel) + 0x28);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCopyCStr(const char* src, char* dst, size_t dstCap) {
    if (!dst || dstCap == 0) return false;
    dst[0] = '\0';
    if (reinterpret_cast<uintptr_t>(src) <= 0x10000) return false;
    __try {
        size_t i = 0;
        for (; i + 1 < dstCap; ++i) {
            unsigned char ch = static_cast<unsigned char>(src[i]);
            if (ch == '\0') break;
            if (ch < 0x20 || ch > 0x7E) {
                dst[0] = '\0';
                return false;
            }
            dst[i] = static_cast<char>(ch);
        }
        dst[i] = '\0';
        return (i > 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = '\0';
        return false;
    }
}

bool SafeResolveMwId(uint32_t mwId, char* dst, size_t dstCap) {
    if (!dst || dstCap == 0) return false;
    dst[0] = '\0';
    if (!g_fnMwIdToCStr || (mwId & 0xC0000000u) != 0x40000000u) return false;
    const char* resolved = nullptr;
    __try {
        resolved = g_fnMwIdToCStr(&mwId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return SafeCopyCStr(resolved, dst, dstCap);
}

bool SafeReadModeComponents(void* app,
                            char* outLoadedTitle, size_t capLT,
                            char* outMapTitle, size_t capMT,
                            char* outVehicle, size_t capV,
                            char* outColl, size_t capC,
                            bool* outHasMap) {
    if (outLoadedTitle && capLT > 0) outLoadedTitle[0] = '\0';
    if (outMapTitle && capMT > 0) outMapTitle[0] = '\0';
    if (outVehicle && capV > 0) outVehicle[0] = '\0';
    if (outColl && capC > 0) outColl[0] = '\0';
    if (outHasMap) *outHasMap = false;
    if (reinterpret_cast<uintptr_t>(app) <= 0x10000) return false;

    bool hasLoadedTitle = false;
    uint32_t loadedTitleId = 0;
    bool hasMap = false;
    uint32_t mapTitleId = 0;
    uint32_t vehMwId = 0;
    uint32_t collId = 0;

    __try {
        const char* base = static_cast<const char*>(app);
        void* loadedTitle = *reinterpret_cast<void* const*>(base + OFF_APP_LOADED_TITLE);
        if (reinterpret_cast<uintptr_t>(loadedTitle) > 0x10000) {
            loadedTitleId = *reinterpret_cast<const uint32_t*>(
                static_cast<const char*>(loadedTitle) + OFF_TITLE_ID);
            hasLoadedTitle = true;
        }
        void* rootMap = *reinterpret_cast<void* const*>(base + OFF_APP_ROOT_MAP);
        g_currentRootMapPtr.store(reinterpret_cast<uintptr_t>(rootMap), std::memory_order_relaxed);
        if (reinterpret_cast<uintptr_t>(rootMap) > 0x10000) {
            const char* mapBase = static_cast<const char*>(rootMap);
            hasMap = true;
            mapTitleId = *reinterpret_cast<const uint32_t*>(mapBase + OFF_MAP_TITLE_ID);
            vehMwId    = *reinterpret_cast<const uint32_t*>(mapBase + OFF_MAP_VEHICLE_NAME);
            collId     = *reinterpret_cast<const uint32_t*>(mapBase + OFF_MAP_COLLECTION_ID);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

    if (outHasMap) *outHasMap = hasMap;
    if (hasLoadedTitle && outLoadedTitle) {
        SafeResolveMwId(loadedTitleId, outLoadedTitle, capLT);
    }
    if (hasMap) {
        if (outMapTitle) SafeResolveMwId(mapTitleId, outMapTitle, capMT);
        if (outVehicle)  SafeResolveMwId(vehMwId, outVehicle, capV);
        if (outColl && g_fnCollectionIdToCStr) {
            const char* cstr = nullptr;
            __try {
                cstr = g_fnCollectionIdToCStr(&collId);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                cstr = nullptr;
            }
            SafeCopyCStr(cstr, outColl, capC);
        }
    }
    return true;
}

inline bool IsCanonAddr(const void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return (a >= 0x10000ULL && a < 0x00007FFFFFFFFFFFULL);
}

inline bool HasExeVtable(const void* obj, uintptr_t exeBase, uintptr_t exeEnd) {
    if (!IsCanonAddr(obj) || exeBase == 0 || exeEnd <= exeBase) return false;
    const uintptr_t vt = reinterpret_cast<uintptr_t>(*reinterpret_cast<void* const*>(obj));
    return (vt >= exeBase && vt < exeEnd);
}

bool SafeReadManiaWStr(const void* obj, size_t ptrOff, size_t lenOff, wchar_t* outW, size_t capW) {
    if (!outW || capW == 0) return false;
    outW[0] = L'\0';
    if (!IsCanonAddr(obj)) return false;
    __try {
        const char* base = static_cast<const char*>(obj);
        const wchar_t* wStr = *reinterpret_cast<const wchar_t* const*>(base + ptrOff);
        uint32_t wLen = *reinterpret_cast<const uint32_t*>(base + lenOff);
        if (!IsCanonAddr(wStr) || wLen == 0u || wLen > 256u) {
            return false;
        }
        size_t n = (static_cast<size_t>(wLen) < (capW - 1)) ? static_cast<size_t>(wLen) : (capW - 1);
        for (size_t i = 0; i < n; ++i) {
            wchar_t ch = wStr[i];
            if (ch == L'\0') {
                n = i;
                break;
            }
            outW[i] = ch;
        }
        outW[n] = L'\0';
        return n > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outW[0] = L'\0';
        return false;
    }
}

bool SafeReadPackDescFid(const void* pack, void** outFid) {
    if (outFid) *outFid = nullptr;
    if (!IsCanonAddr(pack) || !outFid) return false;
    __try {
        void* fid = *reinterpret_cast<void* const*>(static_cast<const char*>(pack) + OFF_PACKDESC_FID);
        *outFid = fid;
        return IsCanonAddr(fid);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outFid = nullptr;
        return false;
    }
}

bool SafeReadCollectorMwId(const void* baseModel, uint32_t* outMwId) {
    if (outMwId) *outMwId = 0;
    if (!IsCanonAddr(baseModel) || !outMwId) return false;
    __try {
        *outMwId = *reinterpret_cast<const uint32_t*>(
            static_cast<const char*>(baseModel) + OFF_COLLECTOR_MWID);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outMwId = 0;
        return false;
    }
}

struct SkinEntrySnapshot {
    void*    baseModel;
    void*    skinPacks[5];
    uint32_t skinPackCount;
};

bool SafeFindSkinEntryForVehicle(void* app, const void* visModel, uintptr_t exeBase, uintptr_t exeSize,
                                 SkinEntrySnapshot* outSnap) {
    if (!outSnap) return false;
    std::memset(outSnap, 0, sizeof(*outSnap));
    if (!IsCanonAddr(app) || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;

    __try {
        const char* appB = static_cast<const char*>(app);
        const char* mgrB = *reinterpret_cast<const char* const*>(appB + OFF_APP_SKIN_MGR);
        if (!IsCanonAddr(mgrB)) return false;

        const char* entries = *reinterpret_cast<const char* const*>(mgrB + OFF_SKINMGR_ENTRIES_PTR);
        uint32_t entryCount = *reinterpret_cast<const uint32_t*>(mgrB + OFF_SKINMGR_ENTRIES_CNT);
        if (!IsCanonAddr(entries) || entryCount == 0u || entryCount > 2048u) {
            return false;
        }

        const uint32_t* handleToSlot = *reinterpret_cast<const uint32_t* const*>(
            mgrB + OFF_SKINMGR_HANDLE_TO_SLOT);
        uint32_t handleCap = *reinterpret_cast<const uint32_t*>(mgrB + OFF_SKINMGR_HANDLE_CAP);

        const char* matched = nullptr;
        const char* pathAFallback = nullptr;

        // Path A: Resolve directly from local player's active skinHandle (+0x2C0)
        if (IsCanonAddr(handleToSlot) && handleCap > 0u && handleCap <= 4096u) {
            void* pg = *reinterpret_cast<void* const*>(appB + OFF_APP_CURRENT_PLAYGROUND);
            if (HasExeVtable(pg, exeBase, exeEnd)) {
                const char* pgB = static_cast<const char*>(pg);
                void* const* termsPtr = *reinterpret_cast<void* const* const*>(pgB + OFF_PG_TERMINALS_PTR);
                uint32_t termsCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_TERMINALS_CNT);
                if (IsCanonAddr(termsPtr) && termsCnt >= 1u && termsCnt < 64u) {
                    void* term = termsPtr[0];
                    if (HasExeVtable(term, exeBase, exeEnd)) {
                        const char* termB = static_cast<const char*>(term);
                        void* player = *reinterpret_cast<void* const*>(termB + OFF_TERM_CTRL_PLAYER);
                        if (!IsCanonAddr(player)) {
                            player = *reinterpret_cast<void* const*>(termB + OFF_TERM_GUI_PLAYER);
                        }
                        if (HasExeVtable(player, exeBase, exeEnd)) {
                            uint32_t handle = *reinterpret_cast<const uint32_t*>(
                                static_cast<const char*>(player) + OFF_PL_SKIN_HANDLE);
                            if (handle < handleCap) {
                                uint32_t slot = handleToSlot[handle];
                                if (slot < entryCount) {
                                    const char* cand = entries + static_cast<size_t>(slot) * SKIN_ENTRY_STRIDE;
                                    int32_t indIdx = *reinterpret_cast<const int32_t*>(
                                        cand + OFF_SKINENTRY_INDIRECT_IDX);
                                    if (indIdx >= 0) {
                                        const uint32_t* aHandleToSlot = *reinterpret_cast<const uint32_t* const*>(
                                            mgrB + OFF_SKINMGR_ASYNC_HANDLE_TO_SLOT);
                                        uint32_t aHandleCap = *reinterpret_cast<const uint32_t*>(
                                            mgrB + OFF_SKINMGR_ASYNC_HANDLE_CAP);
                                        const char* aEntries = *reinterpret_cast<const char* const*>(
                                            mgrB + OFF_SKINMGR_ASYNC_ENTRIES_PTR);
                                        uint32_t aEntryCnt = *reinterpret_cast<const uint32_t*>(
                                            mgrB + OFF_SKINMGR_ASYNC_ENTRIES_CNT);
                                        uint32_t uInd = static_cast<uint32_t>(indIdx);
                                        if (IsCanonAddr(aHandleToSlot) && IsCanonAddr(aEntries) &&
                                            aHandleCap > 0u && aHandleCap <= 4096u &&
                                            aEntryCnt > 0u && aEntryCnt <= 2048u &&
                                            uInd < aHandleCap) {
                                            uint32_t aSlot = aHandleToSlot[uInd];
                                            if (aSlot < aEntryCnt) {
                                                const char* aEntry = aEntries + static_cast<size_t>(aSlot) * ASYNC_ENTRY_STRIDE;
                                                uint32_t realHandle = *reinterpret_cast<const uint32_t*>(
                                                    aEntry + OFF_ASYNC_REAL_HANDLE);
                                                if (realHandle < handleCap) {
                                                    uint32_t rSlot = handleToSlot[realHandle];
                                                    if (rSlot < entryCount) {
                                                        cand = entries + static_cast<size_t>(rSlot) * SKIN_ENTRY_STRIDE;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    void* candVis = *reinterpret_cast<void* const*>(cand + OFF_SKINENTRY_VIS_MODEL);
                                    if (!IsCanonAddr(visModel) || candVis == visModel) {
                                        matched = cand;
                                    } else {
                                        pathAFallback = cand;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // Path B: Scan SkinEntry list by matching CPlugVehicleVisModel* (+0x158)
        if (!matched && IsCanonAddr(visModel)) {
            const uint32_t scanMax = (entryCount <= 512u) ? entryCount : 512u;
            const char* firstMatch = nullptr;
            for (uint32_t i = 0; i < scanMax; ++i) {
                const char* e = entries + static_cast<size_t>(i) * SKIN_ENTRY_STRIDE;
                void* eVis = *reinterpret_cast<void* const*>(e + OFF_SKINENTRY_VIS_MODEL);
                if (eVis == visModel) {
                    if (!firstMatch) firstMatch = e;
                    int32_t ind = *reinterpret_cast<const int32_t*>(e + OFF_SKINENTRY_INDIRECT_IDX);
                    uint32_t pCnt = *reinterpret_cast<const uint32_t*>(e + OFF_SKINENTRY_PACKS_CNT);
                    if (ind == -1 && pCnt > 0u) {
                        matched = e;
                        break;
                    }
                }
            }
            if (!matched) matched = firstMatch;
        }

        if (!matched) matched = pathAFallback;
        if (!matched) return false;

        outSnap->baseModel = *reinterpret_cast<void* const*>(matched + OFF_SKINENTRY_BASE_MODEL);
        uint32_t rawCnt = *reinterpret_cast<const uint32_t*>(matched + OFF_SKINENTRY_PACKS_CNT);
        uint32_t cnt = (rawCnt <= 5u) ? rawCnt : 5u;
        outSnap->skinPackCount = cnt;
        for (uint32_t k = 0; k < cnt; ++k) {
            outSnap->skinPacks[k] = *reinterpret_cast<void* const*>(
                matched + OFF_SKINENTRY_PACKS_0 + static_cast<size_t>(k) * sizeof(void*));
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::memset(outSnap, 0, sizeof(*outSnap));
        return false;
    }
}

bool ResolveLiveCarModelName(void* app, const void* visModel, const void* solidModel,
                             uintptr_t exeBase, uintptr_t exeSize,
                             char* outStem, size_t cap, const char** outSource) {
    if (outStem && cap > 0) outStem[0] = '\0';
    if (outSource) *outSource = "none";
    if (!outStem || cap < 2) return false;

    SkinEntrySnapshot snap{};
    if (SafeFindSkinEntryForVehicle(app, visModel, exeBase, exeSize, &snap)) {
        wchar_t wBuf[160] = {};
        for (uint32_t k = 0; k < snap.skinPackCount; ++k) {
            void* pack = snap.skinPacks[k];
            if (!SafeObjectHasClassId(pack, CLSID_CSystemPackDesc, exeBase, exeSize)) {
                continue;
            }
            void* fid = nullptr;
            if (SafeReadPackDescFid(pack, &fid) &&
                SafeObjectHasClassId(fid, CLSID_CSystemFidFile, exeBase, exeSize) &&
                SafeReadFidWStr(fid, wBuf, sizeof(wBuf) / sizeof(wBuf[0])) &&
                ExtractCleanCarStem(wBuf, outStem, cap)) {
                if (outSource) *outSource = "skin_pack_fid";
                return true;
            }
            if (SafeReadManiaWStr(pack, OFF_PACKDESC_NAME, OFF_PACKDESC_NAME_LEN,
                                  wBuf, sizeof(wBuf) / sizeof(wBuf[0])) &&
                ExtractCleanCarStem(wBuf, outStem, cap)) {
                if (outSource) *outSource = "skin_pack_name";
                return true;
            }
        }

        if (IsCanonAddr(snap.baseModel)) {
            if (SafeReadManiaWStr(snap.baseModel, OFF_COLLECTOR_NAME, OFF_COLLECTOR_NAME_LEN,
                                  wBuf, sizeof(wBuf) / sizeof(wBuf[0])) &&
                ExtractCleanCarStem(wBuf, outStem, cap)) {
                if (outSource) *outSource = "base_model_name";
                return true;
            }
            uint32_t mwId = 0;
            char tmpAscii[64] = {};
            if (SafeReadCollectorMwId(snap.baseModel, &mwId) &&
                SafeResolveMwId(mwId, tmpAscii, sizeof(tmpAscii))) {
                size_t wi = 0;
                for (; tmpAscii[wi] != '\0' && wi + 1 < (sizeof(wBuf) / sizeof(wBuf[0])); ++wi) {
                    wBuf[wi] = static_cast<unsigned char>(tmpAscii[wi]);
                }
                wBuf[wi] = L'\0';
                if (ExtractCleanCarStem(wBuf, outStem, cap)) {
                    if (outSource) *outSource = "base_model_id";
                    return true;
                }
            }
            if (TryReadFidStemAscii(snap.baseModel, exeBase, exeSize, outStem, cap)) {
                if (outSource) *outSource = "base_model_fid";
                return true;
            }
        }
    }

    if (TryReadFidStemAscii(visModel, exeBase, exeSize, outStem, cap)) {
        if (outSource) *outSource = "vis_fid";
        return true;
    }
    if (solidModel && TryReadFidStemAscii(solidModel, exeBase, exeSize, outStem, cap)) {
        if (outSource) *outSource = "solid_fid";
        return true;
    }
    return false;
}

void ResetShootManiaState() {
    g_smLastFpSeq.store(0, std::memory_order_relaxed);
    g_smLastTpSeq.store(0, std::memory_order_relaxed);
    g_smLastCamUpdateMs.store(0, std::memory_order_relaxed);
    g_cachedSmPgPtr.store(0, std::memory_order_release);
    g_cachedSmPgResult.store(false, std::memory_order_release);
    g_cachedSmPgMs.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_smMutex);
    g_smInFirstPerson = true;
    g_smHasCharVis = false;
    g_smLocalCharVis = nullptr;
    g_smLastCharPos[0] = g_smLastCharPos[1] = g_smLastCharPos[2] = 0.0f;
    g_smLastCharEyeHeight = 1.62f;
    g_smLastCharBodyQuat[0] = g_smLastCharBodyQuat[1] = g_smLastCharBodyQuat[2] = 0.0f;
    g_smLastCharBodyQuat[3] = 1.0f;
    g_smHasLastDiscontinuity = false;
    g_smLastDiscontinuityCount = 0;
    g_smCamOriginFromCharPos[0] = 0.0f;
    g_smCamOriginFromCharPos[1] = 1.62f;
    g_smCamOriginFromCharPos[2] = 0.0f;
    g_smHasCamOriginOffset = false;
    g_smLastEffScale = 1.0f;
    g_smLastCharAimYaw = 0.0f;
    g_smLastCharAimPitch = 0.0f;
    g_smLastCharVisMs = 0;
    g_smPlayspaceInited = false;
    g_smPlayspaceYaw = 0.0f;
    g_smPendingYaw = 0.0f;
    g_smPendingPitch = 0.0f;
    g_smPendingMs = 0;
    g_smLastTickMs = 0;
    g_smLastEffAimMode = -1;
    {
        std::lock_guard<std::mutex> hLock(g_smHudMutex);
        g_smTracker = {};
        g_smRecoilSpring = {};
    }
}

bool IsPlaygroundShootManiaCached(const void* pg) {
    if (!pg) {
        g_cachedSmPgPtr.store(0, std::memory_order_release);
        g_cachedSmPgResult.store(false, std::memory_order_release);
        return false;
    }
    const uintptr_t pgAddr = reinterpret_cast<uintptr_t>(pg);
    const ULONGLONG now = GetTickCount64();
    if (pgAddr == g_cachedSmPgPtr.load(std::memory_order_acquire) &&
        (now - g_cachedSmPgMs.load(std::memory_order_relaxed)) < 500) {
        return g_cachedSmPgResult.load(std::memory_order_relaxed);
    }
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    const bool isSm = SafeObjectHasClassId(pg, CLSID_CSmArenaClient, exeBase, exeSize);
    g_cachedSmPgResult.store(isSm, std::memory_order_release);
    g_cachedSmPgMs.store(now, std::memory_order_relaxed);
    g_cachedSmPgPtr.store(pgAddr, std::memory_order_release);
    return isSm;
}

bool SafeReadCharVisPosEye(const void* charVis, float outPos[3], float* outEyeH, float outBodyQuat[4] = nullptr) {
    if (outPos) { outPos[0] = outPos[1] = outPos[2] = 0.0f; }
    if (outEyeH) *outEyeH = 1.62f;
    if (outBodyQuat) {
        outBodyQuat[0] = 0.0f; outBodyQuat[1] = 0.0f; outBodyQuat[2] = 0.0f; outBodyQuat[3] = 1.0f;
    }
    if (!IsCanonAddr(charVis)) return false;
    __try {
        const char* cv = static_cast<const char*>(charVis);
        const float* p = reinterpret_cast<const float*>(cv + OFF_CHARVIS_POS);
        const float eyeH = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_EYE_HEIGHT);
        const float* pQ = outBodyQuat ? reinterpret_cast<const float*>(cv + OFF_CHARVIS_BODY_QUAT) : nullptr; // w, x, y, z
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
        if (outPos) {
            outPos[0] = p[0];
            outPos[1] = p[1];
            outPos[2] = p[2];
        }
        if (outEyeH) {
            *outEyeH = (std::isfinite(eyeH) && eyeH > 0.3f && eyeH < 3.0f) ? eyeH : 1.62f;
        }
        if (outBodyQuat && pQ &&
            std::isfinite(pQ[0]) && std::isfinite(pQ[1]) && std::isfinite(pQ[2]) && std::isfinite(pQ[3])) {
            const float lenSq = pQ[0] * pQ[0] + pQ[1] * pQ[1] + pQ[2] * pQ[2] + pQ[3] * pQ[3];
            if (lenSq > 1e-6f) {
                const float inv = 1.0f / std::sqrt(lenSq);
                outBodyQuat[0] = pQ[1] * inv;
                outBodyQuat[1] = pQ[2] * inv;
                outBodyQuat[2] = pQ[3] * inv;
                outBodyQuat[3] = pQ[0] * inv;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadCharVisAim(void* camCtrl, void** outCharVis, float* outYaw, float* outPitch,
                        float outPos[3], float* outEyeH,
                        float outBodyQuat[4] = nullptr, uint8_t* outDiscontinuity = nullptr) {
    if (outCharVis) *outCharVis = nullptr;
    if (outYaw) *outYaw = 0.0f;
    if (outPitch) *outPitch = 0.0f;
    if (outPos) { outPos[0] = outPos[1] = outPos[2] = 0.0f; }
    if (outEyeH) *outEyeH = 1.62f;
    if (outBodyQuat) {
        outBodyQuat[0] = 0.0f; outBodyQuat[1] = 0.0f; outBodyQuat[2] = 0.0f; outBodyQuat[3] = 1.0f;
    }
    if (outDiscontinuity) *outDiscontinuity = 0;
    if (reinterpret_cast<uintptr_t>(camCtrl) <= 0x10000) return false;
    __try {
        void* targetInfo = *reinterpret_cast<void* const*>(
            static_cast<const char*>(camCtrl) + OFF_CAMCTRL_TARGET_INFO);
        if (reinterpret_cast<uintptr_t>(targetInfo) <= 0x10000) return false;
        const uint32_t visClsid = *reinterpret_cast<const uint32_t*>(
            static_cast<const char*>(targetInfo) + OFF_TARGET_VIS_CLSID);
        if (visClsid != CLSID_CSceneCharVis) return false;
        void* charVis = *reinterpret_cast<void* const*>(
            static_cast<const char*>(targetInfo) + OFF_TARGET_VIS_PTR);
        if (reinterpret_cast<uintptr_t>(charVis) <= 0x10000) return false;
        const char* cv = static_cast<const char*>(charVis);
        const float yaw = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_AIM_YAW);
        const float pitch = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_AIM_PITCH);
        const float* p = reinterpret_cast<const float*>(cv + OFF_CHARVIS_POS);
        const float eyeH = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_EYE_HEIGHT);
        const float* pQ = outBodyQuat ? reinterpret_cast<const float*>(cv + OFF_CHARVIS_BODY_QUAT) : nullptr; // w, x, y, z
        const uint32_t flags290 = outDiscontinuity ? *reinterpret_cast<const uint32_t*>(cv + OFF_CHARVIS_FLAGS_290) : 0u;
        if (!std::isfinite(yaw) || !std::isfinite(pitch)) return false;
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
        if (outCharVis) *outCharVis = charVis;
        if (outYaw) *outYaw = yaw;
        if (outPitch) *outPitch = pitch;
        if (outPos) {
            outPos[0] = p[0];
            outPos[1] = p[1];
            outPos[2] = p[2];
        }
        if (outEyeH) {
            *outEyeH = (std::isfinite(eyeH) && eyeH > 0.3f && eyeH < 3.0f) ? eyeH : 1.62f;
        }
        if (outBodyQuat && pQ &&
            std::isfinite(pQ[0]) && std::isfinite(pQ[1]) && std::isfinite(pQ[2]) && std::isfinite(pQ[3])) {
            const float lenSq = pQ[0] * pQ[0] + pQ[1] * pQ[1] + pQ[2] * pQ[2] + pQ[3] * pQ[3];
            if (lenSq > 1e-6f) {
                const float inv = 1.0f / std::sqrt(lenSq);
                outBodyQuat[0] = pQ[1] * inv;
                outBodyQuat[1] = pQ[2] * inv;
                outBodyQuat[2] = pQ[3] * inv;
                outBodyQuat[3] = pQ[0] * inv;
            }
        }
        if (outDiscontinuity) {
            *outDiscontinuity = static_cast<uint8_t>((flags290 >> 18) & 0xFFu);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint32_t SafeReadInGameMenuFlags(void* app, uintptr_t exeBase, uintptr_t exeSize) {
    if (!IsCanonAddr(app) || exeBase == 0 || exeSize == 0) return 0;
    const uintptr_t exeEnd = exeBase + exeSize;
    __try {
        const char* appB = static_cast<const char*>(app);
        uint32_t menuFlags = 0;
        void* menuMgr = *reinterpret_cast<void* const*>(appB + OFF_APP_MENUS);
        if (HasExeVtable(menuMgr, exeBase, exeEnd)) {
            const char* mB = static_cast<const char*>(menuMgr);
            if (*reinterpret_cast<const uint32_t*>(mB + OFF_MENUS_INGAME_MENU_DISP) != 0u) {
                menuFlags |= 1u;
            }
            void* layerFb = *reinterpret_cast<void* const*>(mB + OFF_MENUS_DIALOG_LAYER_FB);
            for (size_t slot = 0; slot < 3; ++slot) {
                void* frame = *reinterpret_cast<void* const*>(mB + OFF_MENUS_DIALOG_FRAME_0 + slot * sizeof(void*));
                if (!IsCanonAddr(frame)) continue;
                void* layer = *reinterpret_cast<void* const*>(mB + OFF_MENUS_DIALOG_LAYER_0 + slot * sizeof(void*));
                if (!IsCanonAddr(layer)) layer = layerFb;
                if (IsCanonAddr(layer) &&
                    *reinterpret_cast<const uint32_t*>(static_cast<const char*>(layer) + OFF_UILAYER_VISIBLE) != 0u) {
                    menuFlags |= 2u;
                    break;
                }
            }
            void* classicDlg = *reinterpret_cast<void* const*>(mB + OFF_MENUS_CLASSIC_DIALOG);
            if (IsCanonAddr(classicDlg)) {
                const char* dB = static_cast<const char*>(classicDlg);
                void* dLayer = *reinterpret_cast<void* const*>(dB + OFF_CLASSIC_DLG_LAYER);
                const bool layerVis = IsCanonAddr(dLayer) &&
                    (*reinterpret_cast<const uint32_t*>(static_cast<const char*>(dLayer) + OFF_UILAYER_VISIBLE) != 0u);
                const bool dlgActive = (*reinterpret_cast<const uint32_t*>(dB + OFF_CLASSIC_DLG_ACTIVE) != 0u);
                if (layerVis || dlgActive) {
                    menuFlags |= 4u;
                }
            }
        }
        return menuFlags;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SafeReadRaceHudPtrs(void* app, uintptr_t exeBase, uintptr_t exeSize,
                         void** outPg, void** outRootMap, void** outPlayer,
                         uint32_t* outActiveMenus, uint32_t* outInGameMenuFlags) {
    if (outPg) *outPg = nullptr;
    if (outRootMap) *outRootMap = nullptr;
    if (outPlayer) *outPlayer = nullptr;
    if (outActiveMenus) *outActiveMenus = 0;
    if (outInGameMenuFlags) *outInGameMenuFlags = 0;
    if (!IsCanonAddr(app) || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;

    const uint32_t menuFlags = SafeReadInGameMenuFlags(app, exeBase, exeSize);

    __try {
        const char* appB = static_cast<const char*>(app);
        uint32_t activeMenus = *reinterpret_cast<const uint32_t*>(appB + OFF_APP_ACTIVE_MENUS_COUNT);
        void* rootMap = *reinterpret_cast<void* const*>(appB + OFF_APP_ROOT_MAP);
        g_currentRootMapPtr.store(reinterpret_cast<uintptr_t>(rootMap), std::memory_order_relaxed);
        void* pg = *reinterpret_cast<void* const*>(appB + OFF_APP_CURRENT_PLAYGROUND);
        if (!HasExeVtable(pg, exeBase, exeEnd)) return false;

        void* player = nullptr;
        const char* pgB = static_cast<const char*>(pg);
        void* const* termsPtr = *reinterpret_cast<void* const* const*>(pgB + OFF_PG_TERMINALS_PTR);
        uint32_t termsCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_TERMINALS_CNT);
        if (IsCanonAddr(termsPtr) && termsCnt >= 1 && termsCnt < 64) {
            void* term = termsPtr[0];
            if (HasExeVtable(term, exeBase, exeEnd)) {
                const char* termB = static_cast<const char*>(term);
                void* ctrlP = *reinterpret_cast<void* const*>(termB + OFF_TERM_CTRL_PLAYER);
                void* guiP  = *reinterpret_cast<void* const*>(termB + OFF_TERM_GUI_PLAYER);
                if (IsCanonAddr(ctrlP)) player = ctrlP;
                else if (IsCanonAddr(guiP)) player = guiP;
            }
        }

        if (outActiveMenus) *outActiveMenus = activeMenus;
        if (outInGameMenuFlags) *outInGameMenuFlags = menuFlags;
        if (outRootMap) *outRootMap = rootMap;
        if (outPg) *outPg = pg;
        if (outPlayer) *outPlayer = player;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadRaceResultCp(void* rrObj, uintptr_t exeBase, uintptr_t exeEnd,
                          uint32_t cpIndex, int32_t* outTotalTime, int32_t* outCpTime) {
    if (outTotalTime) *outTotalTime = -1;
    if (outCpTime) *outCpTime = -1;
    if (!HasExeVtable(rrObj, exeBase, exeEnd)) return false;
    void* inner = *reinterpret_cast<void* const*>(static_cast<const char*>(rrObj) + OFF_RR_INNER);
    if (!IsCanonAddr(inner)) return false;
    const char* rB = static_cast<const char*>(inner);
    int32_t t = *reinterpret_cast<const int32_t*>(rB + OFF_RR_TIME);
    if (t > 0 && t < 86400000 && outTotalTime) {
        *outTotalTime = t;
    }
    const int32_t* cpArr = *reinterpret_cast<const int32_t* const*>(rB + OFF_RR_CP_PTR);
    uint32_t cpCnt = *reinterpret_cast<const uint32_t*>(rB + OFF_RR_CP_CNT);
    if (cpIndex < cpCnt && cpCnt < 1024u && IsCanonAddr(cpArr)) {
        int32_t v = cpArr[cpIndex];
        if (v > 0 && v < 86400000 && outCpTime) {
            *outCpTime = v;
        }
    }
    return true;
}

bool SafeReadRaceHudSnapshot(void* pg, void* rootMap, void* tmPlayer,
                             uint32_t activeMenus, uint32_t inGameMenuFlags,
                             uintptr_t exeBase, uintptr_t exeSize,
                             void*& ioCachedCpMap, uint32_t& ioCachedCpBlocksCnt, int32_t& ioCachedCpCount,
                             RaceHudData* out) {
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));
    out->curLap = 1;
    out->totalLaps = 1;
    out->lastCpTimeMs = -1;
    out->bestRaceTimeMs = -1;
    out->prevRaceTimeMs = -1;
    out->authorTimeMs = -1;
    out->goldTimeMs = -1;
    out->silverTimeMs = -1;
    out->bronzeTimeMs = -1;

    if (!IsCanonAddr(pg) || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;

    __try {
        const char* pgB = static_cast<const char*>(pg);
        out->arenaNowMs = *reinterpret_cast<const int32_t*>(exeBase + RVA_ArenaNow);

        uint32_t playersCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_PLAYERS_CNT);
        out->playerCount = (playersCnt <= 256u) ? static_cast<int32_t>(playersCnt) : 0;
        out->inGameMenuFlags = inGameMenuFlags;

        // 1) Active local UIConfig (matches CGamePlayground::GetActiveUIConfig at 0x140A47370)
        bool hasUiConfig = false;
        uint32_t uiCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_UICONFIGS_CNT);
        void* const* uiArr = *reinterpret_cast<void* const* const*>(pgB + OFF_PG_UICONFIGS_PTR);
        void* uiDef = *reinterpret_cast<void* const*>(pgB + OFF_PG_UICONFIG_DEF);
        void* uiCfg = nullptr;
        if (uiCnt >= 1u && IsCanonAddr(uiArr) && HasExeVtable(uiArr[0], exeBase, exeEnd)) {
            uiCfg = uiArr[0];
        } else if (HasExeVtable(uiDef, exeBase, exeEnd)) {
            uiCfg = uiDef;
        }
        if (HasExeVtable(uiCfg, exeBase, exeEnd)) {
            const char* uiB = static_cast<const char*>(uiCfg);
            out->uiSequence = *reinterpret_cast<const int32_t*>(uiB + OFF_UICFG_SEQUENCE);
            out->scoreTableVis = *reinterpret_cast<const int32_t*>(uiB + OFF_UICFG_SCORETABLE_VIS);
            hasUiConfig = true;
        }

        // 2) RootMap metadata, medals, and cached checkpoint block count
        if (HasExeVtable(rootMap, exeBase, exeEnd)) {
            const char* mapB = static_cast<const char*>(rootMap);
            out->isLapRace = (*reinterpret_cast<const uint32_t*>(mapB + OFF_MAP_IS_LAP)) != 0;
            int32_t nbLaps = *reinterpret_cast<const int32_t*>(mapB + OFF_MAP_NB_LAPS);
            out->totalLaps = out->isLapRace ? ((nbLaps >= 1 && nbLaps <= 999) ? nbLaps : 1) : 1;

            void* cparams = *reinterpret_cast<void* const*>(mapB + OFF_MAP_CHALLENGE_PARAMS);
            if (HasExeVtable(cparams, exeBase, exeEnd)) {
                const char* cpB = static_cast<const char*>(cparams);
                out->bronzeTimeMs = *reinterpret_cast<const int32_t*>(cpB + OFF_CPARAMS_BRONZE);
                out->silverTimeMs = *reinterpret_cast<const int32_t*>(cpB + OFF_CPARAMS_SILVER);
                out->goldTimeMs   = *reinterpret_cast<const int32_t*>(cpB + OFF_CPARAMS_GOLD);
                out->authorTimeMs = *reinterpret_cast<const int32_t*>(cpB + OFF_CPARAMS_AUTHOR);
            }

            void* const* blocksPtr = *reinterpret_cast<void* const* const*>(mapB + OFF_MAP_BLOCKS_PTR);
            uint32_t blocksCnt = *reinterpret_cast<const uint32_t*>(mapB + OFF_MAP_BLOCKS_CNT);
            if (rootMap != ioCachedCpMap || blocksCnt != ioCachedCpBlocksCnt) {
                int32_t cpCount = 0;
                if (IsCanonAddr(blocksPtr) && blocksCnt > 0u) {
                    const uint32_t safeCnt = (blocksCnt < 20000u) ? blocksCnt : 20000u;
                    for (uint32_t i = 0; i < safeCnt; ++i) {
                        void* blk = blocksPtr[i];
                        if (!IsCanonAddr(blk)) continue;
                        void* bInfo = *reinterpret_cast<void* const*>(static_cast<const char*>(blk) + OFF_BLOCK_INFO);
                        if (!IsCanonAddr(bInfo)) continue;
                        if (*reinterpret_cast<const uint32_t*>(static_cast<const char*>(bInfo) + OFF_BLOCKINFO_WAYPOINT_TYPE) == 2u) {
                            ++cpCount;
                        }
                    }
                }
                ioCachedCpMap = rootMap;
                ioCachedCpBlocksCnt = blocksCnt;
                ioCachedCpCount = cpCount;
            }
            out->totalCheckpoints = ioCachedCpCount;
        }

        // 4) Live CTrackManiaPlayer race state, timers, checkpoints & splits
        if (IsCanonAddr(tmPlayer)) {
            const char* plB = static_cast<const char*>(tmPlayer);
            out->raceState = *reinterpret_cast<const int32_t*>(plB + OFF_PL_RACE_STATE);
            out->raceStartTimeMs = *reinterpret_cast<const int32_t*>(plB + OFF_PL_RACE_START);
            out->lapStartTimeMs = *reinterpret_cast<const int32_t*>(plB + OFF_PL_LAP_START);
            int32_t rk = *reinterpret_cast<const int32_t*>(plB + OFF_PL_RANK);
            out->rank = (rk >= 1 && rk <= 256) ? rk : 0;
            int32_t resp = *reinterpret_cast<const int32_t*>(plB + OFF_PL_RESPAWNS);
            out->nbRespawns = (resp >= 0 && resp < 10000) ? resp : 0;
            uint16_t nbLapsDone = *reinterpret_cast<const uint16_t*>(plB + OFF_PL_CUR_NB_LAPS);
            out->curLap = out->isLapRace ? (static_cast<int32_t>(nbLapsDone) + 1) : 1;

            if (out->raceStartTimeMs >= 0 && out->arenaNowMs > 0) {
                int32_t dtRace = out->arenaNowMs - out->raceStartTimeMs;
                if (dtRace >= -60000 && dtRace < 86400000) {
                    out->curRaceTimeMs = dtRace;
                }
            }
            if (out->lapStartTimeMs >= 0 && out->arenaNowMs > 0) {
                int32_t dtLap = out->arenaNowMs - out->lapStartTimeMs;
                if (dtLap >= -60000 && dtLap < 86400000) {
                    out->curLapTimeMs = dtLap;
                }
            } else {
                out->curLapTimeMs = out->curRaceTimeMs;
            }

            const int32_t* cpRacePtr = *reinterpret_cast<const int32_t* const*>(plB + OFF_PL_CP_RACE_PTR);
            uint32_t cpRaceCnt = *reinterpret_cast<const uint32_t*>(plB + OFF_PL_CP_RACE_CNT);
            if (cpRaceCnt > 1024u) cpRaceCnt = 0;

            uint32_t cpLapCnt = *reinterpret_cast<const uint32_t*>(plB + OFF_PL_CP_LAP_CNT);
            if (cpLapCnt > 1024u) cpLapCnt = 0;

            out->curCpIndex = (out->isLapRace && cpLapCnt <= cpRaceCnt)
                ? static_cast<int32_t>(cpLapCnt)
                : static_cast<int32_t>(cpRaceCnt);

            if (cpRaceCnt > 0u && IsCanonAddr(cpRacePtr)) {
                int32_t lastCp = cpRacePtr[cpRaceCnt - 1u];
                if (lastCp >= 0 && lastCp < 86400000) {
                    out->lastCpTimeMs = lastCp;
                }
            }

            // Score / PB / Split Reference
            void* innerA = *reinterpret_cast<void* const*>(plB + OFF_PL_INNER_A);
            if (IsCanonAddr(innerA)) {
                void* score = *reinterpret_cast<void* const*>(static_cast<const char*>(innerA) + OFF_PL_INNER_SCORE);
                if (IsCanonAddr(score) && *reinterpret_cast<const uint32_t*>(static_cast<const char*>(score) + OFF_SCORE_VALID) != 0) {
                    const char* scB = static_cast<const char*>(score);
                    int32_t bestT = *reinterpret_cast<const int32_t*>(scB + OFF_SCORE_BEST_TIME);
                    int32_t lastT = *reinterpret_cast<const int32_t*>(scB + OFF_SCORE_LAST_RACE_TIME);
                    int32_t lapsNbCp = *reinterpret_cast<const int32_t*>(scB + OFF_SCORE_LAPS_NB_CP);
                    if (out->totalCheckpoints <= 0 && lapsNbCp > 0 && lapsNbCp < 512) {
                        out->totalCheckpoints = lapsNbCp;
                    }

                    void* bestRaceObj = *reinterpret_cast<void* const*>(scB + OFF_SCORE_BEST_RACE);
                    void* prevRaceObj = *reinterpret_cast<void* const*>(scB + OFF_SCORE_PREV_RACE);

                    int32_t bestRefTime = -1;
                    int32_t bestCpRef = -1;
                    if (cpRaceCnt > 0u) {
                        SafeReadRaceResultCp(bestRaceObj, exeBase, exeEnd, cpRaceCnt - 1u, &bestRefTime, &bestCpRef);
                    } else {
                        SafeReadRaceResultCp(bestRaceObj, exeBase, exeEnd, 0u, &bestRefTime, nullptr);
                    }
                    out->bestRaceTimeMs = (bestRefTime > 0) ? bestRefTime : ((bestT > 0 && bestT < 86400000) ? bestT : -1);

                    int32_t prevRefTime = -1;
                    int32_t prevCpRef = -1;
                    if (cpRaceCnt > 0u) {
                        SafeReadRaceResultCp(prevRaceObj, exeBase, exeEnd, cpRaceCnt - 1u, &prevRefTime, &prevCpRef);
                    } else {
                        SafeReadRaceResultCp(prevRaceObj, exeBase, exeEnd, 0u, &prevRefTime, nullptr);
                    }
                    out->prevRaceTimeMs = (prevRefTime > 0) ? prevRefTime : ((lastT > 0 && lastT < 86400000) ? lastT : -1);

                    if (out->lastCpTimeMs >= 0) {
                        int32_t refCp = (bestCpRef > 0) ? bestCpRef : prevCpRef;
                        if (refCp > 0) {
                            out->hasSplitDelta = true;
                            out->lastCpDeltaMs = out->lastCpTimeMs - refCp;
                        }
                    }
                }
            }
        }

        const bool hasPlayer = IsCanonAddr(tmPlayer);
        out->valid = hasUiConfig || hasPlayer;
        const bool uiSeqPlaying = !hasUiConfig || (out->uiSequence == 0 || out->uiSequence == 1);
        const bool scoreNotForced = !hasUiConfig || (out->scoreTableVis != 4);
        const bool raceActive = !hasPlayer || (out->raceState == 0 || out->raceState == 1);
        out->isCleanRacing = out->valid &&
            (activeMenus == 0u) &&
            (inGameMenuFlags == 0u) &&
            uiSeqPlaying &&
            scoreNotForced &&
            raceActive;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::memset(out, 0, sizeof(*out));
        out->curLap = 1;
        out->totalLaps = 1;
        out->lastCpTimeMs = -1;
        out->bestRaceTimeMs = -1;
        out->prevRaceTimeMs = -1;
        out->authorTimeMs = -1;
        out->goldTimeMs = -1;
        out->silverTimeMs = -1;
        out->bronzeTimeMs = -1;
        return false;
    }
}

bool CheckPrologue(const char* name, uintptr_t addr, const uint8_t* expected, size_t len) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT) {
        LOG("Prologue check failed for %s: unreadable address 0x%llX", name, static_cast<unsigned long long>(addr));
        return false;
    }
    if (memcmp(reinterpret_cast<const void*>(addr), expected, len) != 0) {
        const uint8_t* actual = reinterpret_cast<const uint8_t*>(addr);
        LOG("Prologue mismatch for %s at 0x%llX: got %02X %02X %02X %02X %02X %02X %02X %02X",
            name, static_cast<unsigned long long>(addr),
            actual[0], actual[1], actual[2], actual[3], actual[4], actual[5], actual[6], actual[7]);
        return false;
    }
    return true;
}

float Dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x
    };
}

float LenSq(const Vec3& v) {
    return v.x * v.x + v.y * v.y + v.z * v.z;
}

Vec3 Normalize(const Vec3& v, const Vec3& fallback = { 0.0f, 0.0f, 1.0f }) {
    float l2 = LenSq(v);
    if (l2 < 1e-8f) return fallback;
    float inv = 1.0f / std::sqrt(l2);
    return { v.x * inv, v.y * inv, v.z * inv };
}

Vec3 LerpVec(const Vec3& a, const Vec3& b, float t) {
    return {
        a.x + (b.x - a.x) * t,
        a.y + (b.y - a.y) * t,
        a.z + (b.z - a.z) * t
    };
}

struct Quat {
    float x, y, z, w;
};

Quat NormalizeQuat(const Quat& q) {
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-8f) return { 0.0f, 0.0f, 0.0f, 1.0f };
    float inv = 1.0f / std::sqrt(n2);
    return { q.x * inv, q.y * inv, q.z * inv, q.w * inv };
}

Quat MulQuat(const Quat& a, const Quat& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

Vec3 RotateVec(const Quat& q, const Vec3& v) {
    Vec3 u{ q.x, q.y, q.z };
    Vec3 t = Cross(u, v) * 2.0f;
    return v + (t * q.w) + Cross(u, t);
}

std::mutex g_editorCamMutex;
bool       g_hasEditorCamFrame = false;
Vec3       g_lastEdCamLeft{ 1.0f, 0.0f, 0.0f };
Vec3       g_lastEdCamFwd{ 0.0f, 0.0f, 1.0f };

struct CamOverrideEntry {
    void* vp;
    void* cam;
    void* backup;
    GmIso4 origLoc;
    GmFrustum rawFrustum;
    uint32_t origFovRectEnable;
    GmFrustum effFrustum;
    GmFrustum vrFrustum;
    Vec3 anchorLeft;
    Vec3 anchorUp;
    Vec3 anchorDir;
    Vec3 anchorPos;
    Vec3 vrLeft;
    Vec3 vrUp;
    Vec3 vrDir;
    Vec3 vrPos;
    bool isMenuOverride;
    bool isEditorOverride;
    float editorScale;
    Vec3 recenterPos;
    float recenterYaw;
    bool hasSavedOrigPickRay;
    float origPickNdcX;
    float origPickNdcY;
    float origPickTanX;
    float origPickTanY;
    bool hasEditorWorldPick;
    Vec3 edOrigInOrig;
    Vec3 edDirInOrig;
    Vec3 edCtrlPosW;
    Vec3 edCtrlDirW;
};

constexpr int kMaxOverrideDepth = 32;
thread_local CamOverrideEntry t_stack[kMaxOverrideDepth];
thread_local int t_depth = 0;
thread_local int t_overlayDepth = 0;

void RestoreCamPickerOrigRay(void* cam, float ndcX, float ndcY, float tanX, float tanY) {
    if (!cam) return;
    void* camPicker = nullptr;
    if (SafeReadPtr(static_cast<const char*>(cam) + OFF_CAM_PICKER, &camPicker) && camPicker) {
        char* camPickerBase = static_cast<char*>(camPicker);
        SafeWriteFloat2(camPickerBase + OFF_PICKER_NDC,    ndcX, ndcY);
        SafeWriteFloat3(camPickerBase + OFF_PICKER_DIR,    tanX, tanY, 1.0f);
        SafeWriteFloat3(camPickerBase + OFF_PICKER_ORIGIN, 0.0f, 0.0f, 0.0f);
    }
}

void RestoreCameraEntryState(const CamOverrideEntry& e) {
    g_fnCamSetLoc(e.cam, &e.origLoc, 0);
    g_fnCamSetFrustum(e.cam, &e.rawFrustum);
    SafeWriteU32(static_cast<char*>(e.cam) + OFF_CAM_FOV_RECT_ENABLE, e.origFovRectEnable);
    if (e.hasSavedOrigPickRay) {
        RestoreCamPickerOrigRay(e.cam, e.origPickNdcX, e.origPickNdcY, e.origPickTanX, e.origPickTanY);
        if (e.isMenuOverride && !g_loggedCamPickerRestore.exchange(true, std::memory_order_relaxed)) {
            LOG("Restoring menu camPicker to origLoc ray on EndCamRender/Overlay boundaries");
        }
    } else if (e.isEditorOverride && e.hasEditorWorldPick) {
        void* camPicker = nullptr;
        if (SafeReadPtr(static_cast<const char*>(e.cam) + OFF_CAM_PICKER, &camPicker) && camPicker) {
            char* camPickerBase = static_cast<char*>(camPicker);
            SafeWriteFloat2(camPickerBase + OFF_PICKER_NDC,    0.0f, 0.0f);
            SafeWriteFloat3(camPickerBase + OFF_PICKER_ORIGIN, e.edOrigInOrig.x, e.edOrigInOrig.y, e.edOrigInOrig.z);
            SafeWriteFloat3(camPickerBase + OFF_PICKER_DIR,    e.edDirInOrig.x,  e.edDirInOrig.y,  e.edDirInOrig.z);
        }
    }
}

bool ComputeEditorCtrlWorldFrame(const CamOverrideEntry& entry,
                                 Vec3& outCtrlPosW, Vec3& outCtrlDirW, GmIso4& outCtrlLoc) {
    XrPosef aimPoseXR{};
    if (!OpenXRManager::Get().GetEditorWorldPickRay(aimPoseXR)) {
        return false;
    }

    Quat unyaw{ 0.0f, std::sin(-0.5f * entry.recenterYaw), 0.0f, std::cos(-0.5f * entry.recenterYaw) };
    Quat aimQ = NormalizeQuat({
        aimPoseXR.orientation.x, aimPoseXR.orientation.y,
        aimPoseXR.orientation.z, aimPoseXR.orientation.w
    });

    Vec3 relOrigXR = RotateVec(unyaw, {
        aimPoseXR.position.x - entry.recenterPos.x,
        aimPoseXR.position.y - entry.recenterPos.y,
        aimPoseXR.position.z - entry.recenterPos.z
    });
    Vec3 aimFwdXR  = RotateVec(aimQ, { 0.0f,  0.0f, -1.0f });
    Vec3 aimLeftXR = RotateVec(aimQ, { -1.0f, 0.0f,  0.0f });
    Vec3 aimUpXR   = RotateVec(aimQ, { 0.0f,  1.0f,  0.0f });

    Vec3 relFwdXR  = RotateVec(unyaw, aimFwdXR);
    Vec3 relLeftXR = RotateVec(unyaw, aimLeftXR);
    Vec3 relUpXR   = RotateVec(unyaw, aimUpXR);

    // OpenXR (+X Right, +Y Up, -Z Fwd) -> GameBox (+X Left, +Y Up, +Z Fwd)
    Vec3 pTM    = Vec3{ -relOrigXR.x, relOrigXR.y, -relOrigXR.z } * entry.editorScale;
    Vec3 fwdTM  = { -relFwdXR.x,  relFwdXR.y,  -relFwdXR.z };
    Vec3 leftTM = { -relLeftXR.x, relLeftXR.y, -relLeftXR.z };
    Vec3 upTM   = { -relUpXR.x,   relUpXR.y,   -relUpXR.z };

    auto toWorld = [&](const Vec3& vTM) -> Vec3 {
        return (entry.anchorLeft * vTM.x) + (entry.anchorUp * vTM.y) + (entry.anchorDir * vTM.z);
    };

    outCtrlPosW    = entry.anchorPos + toWorld(pTM);
    outCtrlDirW    = Normalize(toWorld(fwdTM),  entry.vrDir);
    Vec3 ctrlLeftW = Normalize(toWorld(leftTM), entry.vrLeft);
    Vec3 ctrlUpW   = Normalize(Cross(outCtrlDirW, ctrlLeftW), entry.vrUp);
    ctrlLeftW      = Normalize(Cross(ctrlUpW, outCtrlDirW), ctrlLeftW);

    // Store backed-up controller camera pose for Car Painter (0xA201B0) and direct tip/dir for Mesh Modeler (0xB502C0)
    Vec3 camPosW = outCtrlPosW - (outCtrlDirW * (0.05f * std::max(entry.editorScale, 0.05f)));
    outCtrlLoc.xx = ctrlLeftW.x; outCtrlLoc.xy = ctrlUpW.x; outCtrlLoc.xz = outCtrlDirW.x;
    outCtrlLoc.yx = ctrlLeftW.y; outCtrlLoc.yy = ctrlUpW.y; outCtrlLoc.yz = outCtrlDirW.y;
    outCtrlLoc.zx = ctrlLeftW.z; outCtrlLoc.zy = ctrlUpW.z; outCtrlLoc.zz = outCtrlDirW.z;
    outCtrlLoc.tx = camPosW.x;   outCtrlLoc.ty = camPosW.y;   outCtrlLoc.tz = camPosW.z;

    {
        std::lock_guard<std::mutex> lock(g_editorCtrlMutex);
        g_editorCtrlLoc = outCtrlLoc;
        g_editorCtrlPosW[0] = outCtrlPosW.x;
        g_editorCtrlPosW[1] = outCtrlPosW.y;
        g_editorCtrlPosW[2] = outCtrlPosW.z;
        g_hasEditorCtrlLoc = true;
        g_editorCtrlLocMs = GetTickCount64();
    }
    return true;
}

void SuppressVehicleHideInVR(void* camCtrl, void* outResult) {
    if (!OpenXRManager::Get().IsStereoOverrideActive() || !GameHooks::IsInRace()) {
        return;
    }

    if (camCtrl) {
        uint32_t hideEnt = INVALID_ENTITY_ID;
        void* pEnt = static_cast<char*>(camCtrl) + OFF_CAMCTRL_HIDE_ENT;
        if (SafeReadU32(pEnt, &hideEnt) && hideEnt != INVALID_ENTITY_ID) {
            SafeWriteU32(pEnt, INVALID_ENTITY_ID);
            SafeWriteFloat(static_cast<char*>(camCtrl) + OFF_CAMCTRL_HIDE_DIST, -1.0f);
            if (!g_loggedPreventCarHide.exchange(true, std::memory_order_relaxed)) {
                LOG("Prevented VR car hiding on stunt/internal camera (camCtrl cleared entity 0x%08X)", hideEnt);
            }
        }
    }

    if (outResult) {
        uint32_t hideEnt = INVALID_ENTITY_ID;
        void* pEnt = static_cast<char*>(outResult) + OFF_CAMRES_HIDE_ENT;
        if (SafeReadU32(pEnt, &hideEnt) && hideEnt != INVALID_ENTITY_ID) {
            SafeWriteU32(pEnt, INVALID_ENTITY_ID);
            SafeWriteFloat(static_cast<char*>(outResult) + OFF_CAMRES_HIDE_DIST, -1.0f);
            if (!g_loggedPreventCarHide.exchange(true, std::memory_order_relaxed)) {
                LOG("Prevented VR car hiding on stunt/internal camera (camResult cleared entity 0x%08X)", hideEnt);
            }
        }
    }
}

void CaptureVehicleTelemetryFromCamCtrl(void* camCtrl, const GmIso4& loc) {
    RawVehicleVisData raw{};
    void* visModel = nullptr;
    void* solidModel = nullptr;
    if (!SafeReadVehicleVisSnapshot(camCtrl, &raw, &visModel, &solidModel)) {
        return;
    }

    char modelStem[64] = {};
    const char* modelSource = "none";
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    ResolveLiveCarModelName(g_app.load(std::memory_order_relaxed),
                            visModel, solidModel, exeBase, exeSize,
                            modelStem, sizeof(modelStem), &modelSource);

    const ULONGLONG nowMs = GetTickCount64();
    LARGE_INTEGER nowQpc{}, freqQpc{};
    QueryPerformanceCounter(&nowQpc);
    QueryPerformanceFrequency(&freqQpc);

    float spd = std::isfinite(raw.speedMs) ? raw.speedMs : 0.0f;
    if (std::fabs(spd) < 0.01f) spd = 0.0f;
    const int dispKmh = static_cast<int>(std::lround(std::fabs(spd) * 3.6f));
    const int gear = std::clamp(static_cast<int>(raw.engineGear), 0, 8);
    const float rpm = std::isfinite(raw.engineRpm) ? std::clamp(raw.engineRpm, 0.0f, 25000.0f) : 0.0f;
    const float steer = std::isfinite(raw.inputSteer) ? std::clamp(raw.inputSteer, -1.0f, 1.0f) : 0.0f;
    const float gas = std::isfinite(raw.inputGas) ? std::clamp(raw.inputGas, 0.0f, 1.0f) : 0.0f;
    const float turboRatio = std::isfinite(raw.turboRatio) ? std::clamp(raw.turboRatio, 0.0f, 1.0f) : 0.0f;
    const float maxSlip = std::isfinite(raw.maxWheelSlip) ? std::clamp(raw.maxWheelSlip, 0.0f, 5.0f) : 0.0f;

    float cfgGForceStr = 0.0f;
    float cfgLookApexStr = 0.0f;
    {
        std::lock_guard<std::mutex> cfgLock(GetVRConfigMutex());
        const VRConfig& expCfg = GetVRConfig();
        cfgGForceStr = expCfg.gForceHeadStrength;
        cfgLookApexStr = expCfg.lookToApexStrength;
    }

    bool logNewModel = false;
    {
        std::lock_guard<std::mutex> lock(g_telemetryMutex);

        const Vec3 carLeftW = Normalize({ loc.xx, loc.yx, loc.zx }, { 1.0f, 0.0f, 0.0f });
        const Vec3 carUpW   = Normalize({ loc.xy, loc.yy, loc.zy }, { 0.0f, 1.0f, 0.0f });
        const Vec3 carDirW  = Normalize({ loc.xz, loc.yz, loc.zz }, { 0.0f, 0.0f, 1.0f });

        float angVel = g_vehicleTelemetry.carAngVelMag;
        float impactG = 0.0f;
        if (g_hasPrevDerivChassis && freqQpc.QuadPart > 0) {
            double dt = static_cast<double>(nowQpc.QuadPart - g_prevDerivQpc.QuadPart) / static_cast<double>(freqQpc.QuadPart);
            if (dt >= 0.005) {
                double effDt = (std::min)(dt, 0.10);
                // trace(R_prev^T * R_cur)
                float dotX = g_prevDerivChassis.xx * loc.xx + g_prevDerivChassis.yx * loc.yx + g_prevDerivChassis.zx * loc.zx;
                float dotY = g_prevDerivChassis.xy * loc.xy + g_prevDerivChassis.yy * loc.yy + g_prevDerivChassis.zy * loc.zy;
                float dotZ = g_prevDerivChassis.xz * loc.xz + g_prevDerivChassis.yz * loc.yz + g_prevDerivChassis.zz * loc.zz;
                float cosAngle = std::clamp(0.5f * (dotX + dotY + dotZ - 1.0f), -1.0f, 1.0f);
                float dAngle = std::acos(cosAngle);
                angVel = static_cast<float>(dAngle / effDt);
                if (!std::isfinite(angVel)) angVel = 0.0f;

                float decel = static_cast<float>((std::fabs(g_prevDerivSpeedMs) - std::fabs(spd)) / effDt);
                if (decel > 22.0f && std::fabs(g_prevDerivSpeedMs) > 6.0f) {
                    impactG = std::clamp((decel - 22.0f) / 60.0f, 0.0f, 1.0f);
                }

                // [EXP] Stereo-locked G-Force head motion & Look-to-Apex (computed once per telemetry update)
                const float invDt = static_cast<float>(1.0 / effDt);
                const Vec3 posVel{
                    (loc.tx - g_prevDerivChassis.tx) * invDt,
                    (loc.ty - g_prevDerivChassis.ty) * invDt,
                    (loc.tz - g_prevDerivChassis.tz) * invDt
                };
                const float velSq = LenSq(posVel);
                const bool velSane = std::isfinite(velSq) && velSq < (420.0f * 420.0f);

                float gLatTarget = 0.0f, gVertTarget = 0.0f, gLonTarget = 0.0f;
                if (velSane && g_hasPrevVelWorld && cfgGForceStr > 0.001f) {
                    const Vec3 dv{
                        posVel.x - g_prevVelWorld.x,
                        posVel.y - g_prevVelWorld.y,
                        posVel.z - g_prevVelWorld.z
                    };
                    if (LenSq(dv) < (45.0f * 45.0f)) {
                        const Vec3 accW{ dv.x * invDt, dv.y * invDt, dv.z * invDt };
                        const float accLat  = std::clamp(Dot(accW, carLeftW), -60.0f, 60.0f);
                        const float accVert = std::clamp(Dot(accW, carUpW),   -60.0f, 60.0f);
                        const float accLon  = std::clamp(Dot(accW, carDirW),  -60.0f, 60.0f);
                        const float gStr = std::clamp(cfgGForceStr, 0.0f, 1.0f);
                        gLatTarget  = std::clamp(-accLat  * 0.0016f * gStr, -0.055f, 0.055f);
                        gVertTarget = std::clamp(-accVert * 0.0012f * gStr, -0.035f, 0.035f);
                        gLonTarget  = std::clamp(-accLon  * 0.0014f * gStr, -0.045f, 0.045f);
                    }
                }
                if (velSane) {
                    g_prevVelWorld = posVel;
                    g_hasPrevVelWorld = true;
                } else {
                    g_hasPrevVelWorld = false;
                }

                float apexTarget = 0.0f;
                if (cfgLookApexStr > 0.001f) {
                    const float dotLeftDir = g_prevDerivChassis.xx * loc.xz +
                                             g_prevDerivChassis.yx * loc.yz +
                                             g_prevDerivChassis.zx * loc.zz;
                    const float turnLeftRate = std::clamp(dotLeftDir * invDt, -5.0f, 5.0f);
                    const float steerLeft = -steer;
                    const float speedKmhAbs = std::fabs(spd) * 3.6f;
                    const float speedFactor = std::clamp((speedKmhAbs - 15.0f) / 110.0f, 0.0f, 1.0f);
                    const float aStr = std::clamp(cfgLookApexStr, 0.0f, 1.0f);
                    apexTarget = std::clamp(
                        (0.45f * turnLeftRate * 0.18f + 0.55f * steerLeft * 0.24f) * speedFactor * aStr,
                        -0.26f, 0.26f);
                }

                const float gAlpha = 1.0f - std::exp(-static_cast<float>(effDt) * 12.0f);
                const float aAlpha = 1.0f - std::exp(-static_cast<float>(effDt) * 9.0f);
                g_smoothGForceLatM  += (gLatTarget  - g_smoothGForceLatM)  * gAlpha;
                g_smoothGForceVertM += (gVertTarget - g_smoothGForceVertM) * gAlpha;
                g_smoothGForceLonM  += (gLonTarget  - g_smoothGForceLonM)  * gAlpha;
                g_smoothLookToApexYaw += (apexTarget - g_smoothLookToApexYaw) * aAlpha;

                g_prevDerivChassis = loc;
                g_prevDerivSpeedMs = spd;
                g_prevDerivQpc = nowQpc;
            }
        } else {
            g_prevDerivChassis = loc;
            g_prevDerivSpeedMs = spd;
            g_prevDerivQpc = nowQpc;
            g_hasPrevDerivChassis = true;
            g_hasPrevVelWorld = false;
        }

        bool landedEdge = (g_prevWheelsContact == 0 && raw.wheelsContact > 0 && std::fabs(spd) > 3.0f);
        bool shiftedEdge = (g_prevEngineGear >= 0 && gear != g_prevEngineGear && std::fabs(spd) > 5.0f &&
                            (raw.wheelsContact > 0 || g_prevWheelsContact > 0));
        g_prevWheelsContact = raw.wheelsContact;
        g_prevEngineGear = gear;

        g_vehicleTelemetry.valid = true;
        g_vehicleTelemetry.speedMs = spd;
        g_vehicleTelemetry.displaySpeedKmh = dispKmh;
        g_vehicleTelemetry.inputSteer = steer;
        g_vehicleTelemetry.inputGas = gas;
        g_vehicleTelemetry.isBraking = raw.isBraking;
        g_vehicleTelemetry.engineRpm = rpm;
        g_vehicleTelemetry.engineGear = gear;
        g_vehicleTelemetry.isTurbo = raw.isTurbo;
        g_vehicleTelemetry.turboRatio = turboRatio;
        g_vehicleTelemetry.isSliding = raw.isSliding;
        g_vehicleTelemetry.wheelsContact = raw.wheelsContact;
        g_vehicleTelemetry.wheelsSkidding = raw.wheelsSkidding;
        g_vehicleTelemetry.maxWheelSlip = maxSlip;
        g_vehicleTelemetry.offRoadSurface = raw.offRoadSurface;
        g_vehicleTelemetry.primarySurfaceMat = raw.primarySurfaceMat;
        for (int wi = 0; wi < 4; ++wi) {
            g_vehicleTelemetry.wheels[wi] = raw.wheels[wi];
        }
        g_vehicleTelemetry.carAngVelMag = angVel;
        g_vehicleTelemetry.carImpactG = impactG;
        g_vehicleTelemetry.gForceLatM = g_smoothGForceLatM;
        g_vehicleTelemetry.gForceVertM = g_smoothGForceVertM;
        g_vehicleTelemetry.gForceLonM = g_smoothGForceLonM;
        g_vehicleTelemetry.lookToApexYawRad = g_smoothLookToApexYaw;
        g_vehicleTelemetry.justLanded = landedEdge;
        g_vehicleTelemetry.justShiftedGear = shiftedEdge;
        if (landedEdge) {
            g_vehicleTelemetry.lastLandMs = nowMs;
        }
        if (shiftedEdge) {
            g_vehicleTelemetry.lastShiftMs = nowMs;
        }
        if (impactG > 0.05f) {
            g_vehicleTelemetry.lastImpactMs = nowMs;
            g_vehicleTelemetry.lastImpactStrength = impactG;
        }
        if (_stricmp(g_vehicleTelemetry.carModelName, modelStem) != 0) {
            g_carModelVersion.fetch_add(1, std::memory_order_release);
        }
        snprintf(g_vehicleTelemetry.carModelName, sizeof(g_vehicleTelemetry.carModelName), "%s", modelStem);
        if (modelStem[0] != '\0' && _stricmp(g_lastLoggedCarModel, modelStem) != 0) {
            snprintf(g_lastLoggedCarModel, sizeof(g_lastLoggedCarModel), "%s", modelStem);
            logNewModel = true;
        }
        g_vehicleTelemetryMs = nowMs;
    }

    if (!g_loggedFirstTelemetry.exchange(true, std::memory_order_relaxed)) {
        LOG("Vehicle telemetry active (speed=%d km/h, rpm=%.0f, gear=%d, wheels=%d, model=%s, src=%s)",
            dispKmh, rpm, gear, raw.wheelsContact, modelStem[0] ? modelStem : "(default)", modelSource);
    } else if (logNewModel) {
        LOG("Detected live 3D car model: %s (src=%s)", modelStem, modelSource);
    }
}

void CaptureCarChassisFromCamCtrl(void* camCtrl) {
    GmIso4 loc{};
    if (!SafeReadTargetChassis(camCtrl, &loc)) return;

    const float* f = &loc.xx;
    for (int i = 0; i < 12; ++i) {
        if (!std::isfinite(f[i])) return;
    }

    const float lenL2 = loc.xx * loc.xx + loc.yx * loc.yx + loc.zx * loc.zx;
    const float lenU2 = loc.xy * loc.xy + loc.yy * loc.yy + loc.zy * loc.zy;
    const float lenD2 = loc.xz * loc.xz + loc.yz * loc.yz + loc.zz * loc.zz;
    if (lenL2 < 0.25f || lenL2 > 4.0f ||
        lenU2 < 0.25f || lenU2 > 4.0f ||
        lenD2 < 0.25f || lenD2 > 4.0f) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_chassisMutex);
        g_carChassis = loc;
        g_carChassisMs = GetTickCount64();
    }

    if (GameHooks::IsInRace()) {
        CaptureVehicleTelemetryFromCamCtrl(camCtrl, loc);
    }

    if (!g_loggedFirstChassis.exchange(true, std::memory_order_relaxed)) {
        LOG("Captured car chassis transform (TargetInfo+0x30): pos=(%.2f, %.2f, %.2f)",
            loc.tx, loc.ty, loc.tz);
    }
}

bool IsEditorTestDriveActive(void* pg, void* ed) {
    if (!pg || !ed) return false;
    const uint64_t fpSeq = g_smLastFpSeq.load(std::memory_order_relaxed);
    const uint64_t tpSeq = g_smLastTpSeq.load(std::memory_order_relaxed);
    const uint64_t rSeq  = g_lastRaceCamSeq.load(std::memory_order_relaxed);
    const uint64_t smSeq = (fpSeq > tpSeq) ? fpSeq : tpSeq;
    const uint64_t raceOrSmSeq = (rSeq > smSeq) ? rSeq : smSeq;
    return raceOrSmSeq > g_lastEditorCamSeq.load(std::memory_order_relaxed);
}

void __fastcall Hooked_VehicleInternalUpdate(void* camCtrl, void* timeCtx) {
    g_lastRaceCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g_origVehicleInternalUpdate(camCtrl, timeCtx);
    CaptureCarChassisFromCamCtrl(camCtrl);
    SuppressVehicleHideInVR(camCtrl, nullptr);
}

void __fastcall Hooked_TrackManiaRaceUpdate(void* camCtrl, void* timeCtx) {
    g_lastRaceCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g_origTrackManiaRaceUpdate(camCtrl, timeCtx);
    CaptureCarChassisFromCamCtrl(camCtrl);
    SuppressVehicleHideInVR(camCtrl, nullptr);
}

void __fastcall Hooked_TrackManiaRace2Update(void* camCtrl, void* timeCtx) {
    g_lastRaceCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g_origTrackManiaRace2Update(camCtrl, timeCtx);
    CaptureCarChassisFromCamCtrl(camCtrl);
    SuppressVehicleHideInVR(camCtrl, nullptr);
}

void __fastcall Hooked_TrackManiaRace3Update(void* camCtrl, void* timeCtx) {
    g_lastRaceCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g_origTrackManiaRace3Update(camCtrl, timeCtx);
    CaptureCarChassisFromCamCtrl(camCtrl);
    SuppressVehicleHideInVR(camCtrl, nullptr);
}

struct Mat3 {
    float m[3][3]; // Row-major acting on column vectors: col0=+X(Left), col1=+Y(Up), col2=+Z(Fwd)
};

Mat3 Mat3Identity() {
    return { { {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f} } };
}

Mat3 Mat3FromIso(const GmIso4& iso) {
    return { { {iso.xx, iso.xy, iso.xz}, {iso.yx, iso.yy, iso.yz}, {iso.zx, iso.zy, iso.zz} } };
}

Mat3 Mat3FromColumns(const Vec3& c0, const Vec3& c1, const Vec3& c2) {
    return { { {c0.x, c1.x, c2.x}, {c0.y, c1.y, c2.y}, {c0.z, c1.z, c2.z} } };
}

Mat3 Mat3FromQuat(const Quat& qIn) {
    const Quat q = NormalizeQuat(qIn);
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    return { {
        { 1.0f - 2.0f * (yy + zz), 2.0f * (xy - wz),        2.0f * (xz + wy) },
        { 2.0f * (xy + wz),        1.0f - 2.0f * (xx + zz), 2.0f * (yz - wx) },
        { 2.0f * (xz - wy),        2.0f * (yz + wx),        1.0f - 2.0f * (xx + yy) }
    } };
}

Mat3 Mat3Transpose(const Mat3& a) {
    return { {
        { a.m[0][0], a.m[1][0], a.m[2][0] },
        { a.m[0][1], a.m[1][1], a.m[2][1] },
        { a.m[0][2], a.m[1][2], a.m[2][2] }
    } };
}

Mat3 MulMat3(const Mat3& a, const Mat3& b) {
    Mat3 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
    }
    return r;
}

Vec3 MulMat3Vec(const Mat3& a, const Vec3& v) {
    return {
        a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z,
        a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
        a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z
    };
}

GmIso4 MakeIso(const Mat3& r, const Vec3& t) {
    return {
        r.m[0][0], r.m[0][1], r.m[0][2],
        r.m[1][0], r.m[1][1], r.m[1][2],
        r.m[2][0], r.m[2][1], r.m[2][2],
        t.x, t.y, t.z
    };
}

GmIso4 MulIso(const GmIso4& a, const GmIso4& b) {
    const Mat3 ra = Mat3FromIso(a);
    const Mat3 rb = Mat3FromIso(b);
    const Vec3 ta{ a.tx, a.ty, a.tz };
    const Vec3 tb{ b.tx, b.ty, b.tz };
    return MakeIso(MulMat3(ra, rb), MulMat3Vec(ra, tb) + ta);
}

GmIso4 InverseRigidIso(const GmIso4& a) {
    const Mat3 rt = Mat3Transpose(Mat3FromIso(a));
    const Vec3 t{ -a.tx, -a.ty, -a.tz };
    return MakeIso(rt, MulMat3Vec(rt, t));
}

bool IsIsoFinite(const GmIso4& a) {
    const float* p = &a.xx;
    for (int i = 0; i < 12; ++i) {
        if (!std::isfinite(p[i])) return false;
    }
    return true;
}

Quat ShortestArcQuat(const Vec3& fromIn, const Vec3& toIn) {
    const Vec3 f = Normalize(fromIn, { 0.0f, 0.0f, 1.0f });
    const Vec3 t = Normalize(toIn, { 0.0f, 0.0f, 1.0f });
    const float d = std::clamp(Dot(f, t), -1.0f, 1.0f);
    if (d > 0.99995f) return { 0.0f, 0.0f, 0.0f, 1.0f };
    if (d < -0.99995f) {
        Vec3 ortho = Cross({ 1.0f, 0.0f, 0.0f }, f);
        if (LenSq(ortho) < 1e-4f) ortho = Cross({ 0.0f, 1.0f, 0.0f }, f);
        ortho = Normalize(ortho, { 0.0f, 1.0f, 0.0f });
        return { ortho.x, ortho.y, ortho.z, 0.0f };
    }
    const Vec3 c = Cross(f, t);
    return NormalizeQuat({ c.x, c.y, c.z, 1.0f + d });
}

constexpr int kSmBoneSlotCount = 11;
struct SmBoneIdsCache {
    bool initialized = false;
    uint32_t pelvis[3]    = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t head[2]      = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t neck[2]      = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t spine[2]     = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t spine1[2]    = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t spine2[2]    = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rClavicle[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rUpperArm[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rForearm[3]  = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rHand[3]     = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rFinger0[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rFinger1[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rFinger2[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t rFinger4[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lClavicle[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lUpperArm[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lForearm[3]  = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lHand[3]     = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lFinger0[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lFinger1[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lFinger2[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t lFinger4[2]  = { 0xFFFFFFFFu, 0xFFFFFFFFu };
};
SmBoneIdsCache g_smBoneIds{};

uint32_t SafeResolveMwId(PFN_MwIdFromStr fn, const char* name) {
    if (!fn || !name) return 0xFFFFFFFFu;
    alignas(16) MwStrView sv{ name, static_cast<uint32_t>(std::strlen(name)), 0u };
    uint32_t outId = 0xFFFFFFFFu;
    __try {
        fn(&outId, &sv);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outId = 0xFFFFFFFFu;
    }
    return outId;
}

void EnsureShootManiaBoneIdsInitialized() {
    if (g_smBoneIds.initialized || !g_fnMwIdFromStr) return;
    g_smBoneIds.pelvis[0]    = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Pelvis");
    g_smBoneIds.pelvis[1]    = SafeResolveMwId(g_fnMwIdFromStr, "Pelvis");
    g_smBoneIds.pelvis[2]    = SafeResolveMwId(g_fnMwIdFromStr, "Hips");
    g_smBoneIds.head[0]      = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Head");
    g_smBoneIds.head[1]      = SafeResolveMwId(g_fnMwIdFromStr, "Head");
    g_smBoneIds.neck[0]      = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Neck");
    g_smBoneIds.neck[1]      = SafeResolveMwId(g_fnMwIdFromStr, "Neck");
    g_smBoneIds.spine[0]     = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Spine");
    g_smBoneIds.spine[1]     = SafeResolveMwId(g_fnMwIdFromStr, "Spine");
    g_smBoneIds.spine1[0]    = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Spine1");
    g_smBoneIds.spine1[1]    = SafeResolveMwId(g_fnMwIdFromStr, "Spine1");
    g_smBoneIds.spine2[0]    = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 Spine2");
    g_smBoneIds.spine2[1]    = SafeResolveMwId(g_fnMwIdFromStr, "Spine2");
    g_smBoneIds.rClavicle[0] = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Clavicle");
    g_smBoneIds.rClavicle[1] = SafeResolveMwId(g_fnMwIdFromStr, "RightShoulder");
    g_smBoneIds.rClavicle[2] = SafeResolveMwId(g_fnMwIdFromStr, "R_Clavicle");
    g_smBoneIds.rUpperArm[0] = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R UpperArm");
    g_smBoneIds.rUpperArm[1] = SafeResolveMwId(g_fnMwIdFromStr, "RightArm");
    g_smBoneIds.rUpperArm[2] = SafeResolveMwId(g_fnMwIdFromStr, "R_UpperArm");
    g_smBoneIds.rForearm[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Forearm");
    g_smBoneIds.rForearm[1]  = SafeResolveMwId(g_fnMwIdFromStr, "RightForeArm");
    g_smBoneIds.rForearm[2]  = SafeResolveMwId(g_fnMwIdFromStr, "R_Forearm");
    g_smBoneIds.rHand[0]     = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Hand");
    g_smBoneIds.rHand[1]     = SafeResolveMwId(g_fnMwIdFromStr, "RightHand");
    g_smBoneIds.rHand[2]     = SafeResolveMwId(g_fnMwIdFromStr, "R_Hand");
    g_smBoneIds.rFinger0[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Finger0");
    g_smBoneIds.rFinger0[1]  = SafeResolveMwId(g_fnMwIdFromStr, "RightHandThumb1");
    g_smBoneIds.rFinger1[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Finger1");
    g_smBoneIds.rFinger1[1]  = SafeResolveMwId(g_fnMwIdFromStr, "RightHandIndex1");
    g_smBoneIds.rFinger2[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Finger2");
    g_smBoneIds.rFinger2[1]  = SafeResolveMwId(g_fnMwIdFromStr, "RightHandMiddle1");
    g_smBoneIds.rFinger4[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 R Finger4");
    g_smBoneIds.rFinger4[1]  = SafeResolveMwId(g_fnMwIdFromStr, "RightHandPinky1");
    g_smBoneIds.lClavicle[0] = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Clavicle");
    g_smBoneIds.lClavicle[1] = SafeResolveMwId(g_fnMwIdFromStr, "LeftShoulder");
    g_smBoneIds.lClavicle[2] = SafeResolveMwId(g_fnMwIdFromStr, "L_Clavicle");
    g_smBoneIds.lUpperArm[0] = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L UpperArm");
    g_smBoneIds.lUpperArm[1] = SafeResolveMwId(g_fnMwIdFromStr, "LeftArm");
    g_smBoneIds.lUpperArm[2] = SafeResolveMwId(g_fnMwIdFromStr, "L_UpperArm");
    g_smBoneIds.lForearm[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Forearm");
    g_smBoneIds.lForearm[1]  = SafeResolveMwId(g_fnMwIdFromStr, "LeftForeArm");
    g_smBoneIds.lForearm[2]  = SafeResolveMwId(g_fnMwIdFromStr, "L_Forearm");
    g_smBoneIds.lHand[0]     = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Hand");
    g_smBoneIds.lHand[1]     = SafeResolveMwId(g_fnMwIdFromStr, "LeftHand");
    g_smBoneIds.lHand[2]     = SafeResolveMwId(g_fnMwIdFromStr, "L_Hand");
    g_smBoneIds.lFinger0[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Finger0");
    g_smBoneIds.lFinger0[1]  = SafeResolveMwId(g_fnMwIdFromStr, "LeftHandThumb1");
    g_smBoneIds.lFinger1[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Finger1");
    g_smBoneIds.lFinger1[1]  = SafeResolveMwId(g_fnMwIdFromStr, "LeftHandIndex1");
    g_smBoneIds.lFinger2[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Finger2");
    g_smBoneIds.lFinger2[1]  = SafeResolveMwId(g_fnMwIdFromStr, "LeftHandMiddle1");
    g_smBoneIds.lFinger4[0]  = SafeResolveMwId(g_fnMwIdFromStr, "Bip01 L Finger4");
    g_smBoneIds.lFinger4[1]  = SafeResolveMwId(g_fnMwIdFromStr, "LeftHandPinky1");
    g_smBoneIds.initialized = true;
}

struct CharVisSkelMap {
    void* plugSkel = nullptr;
    uint32_t jointCount = 0;
    int pelvis = -1;
    int head = -1;
    int neck = -1;
    int spine = -1;
    int spine1 = -1;
    int spine2 = -1;
    int rClavicle = -1;
    int rUpperArm = -1;
    int rForearm = -1;
    int rHand = -1;
    int rFinger0 = -1;
    int rFinger1 = -1;
    int rFinger2 = -1;
    int rFinger4 = -1;
    int lClavicle = -1;
    int lUpperArm = -1;
    int lForearm = -1;
    int lHand = -1;
    int lFinger0 = -1;
    int lFinger1 = -1;
    int lFinger2 = -1;
    int lFinger4 = -1;
    uint16_t parents[256] = {};
    bool isUpperBody[256] = {};
    bool isRightArm[256] = {};
    bool isLeftArm[256] = {};
    bool hasRestPose = false;
    GmIso4 restPose[256] = {};
    Mat3 restBodyFrame = Mat3Identity();
    Vec3 restBodyRootXZ{};
    float restEyeY = 1.62f;
    bool hasRestRForeFrame = false;
    Mat3 restRForeGrip = Mat3Identity();
    GmIso4 restRHandInForearm{};
    bool hasRestLFrame = false;
    Mat3 restLGrip = Mat3Identity();
    bool hasRestHeadFrame = false;
    Mat3 restHeadGrip = Mat3Identity();
    std::vector<uint16_t> headDescendants;
    std::vector<uint16_t> rHandDescendants;
    std::vector<uint16_t> lHandDescendants;
};

struct RawCharVisSnap {
    void* skelInst;
    void* plugSkel;
    GmIso4* joints;
    uint32_t jointCount;
    Vec3 pos;
    float eyeHeight;
    float aimPitch;
    float aimYaw;
    Quat bodyQuat;
};

bool SafeReadCharVisSnap(const void* charVis, RawCharVisSnap* out) {
    if (!IsCanonAddr(charVis) || !out) return false;
    __try {
        const char* cv = static_cast<const char*>(charVis);
        void* skelInst = *reinterpret_cast<void* const*>(cv + OFF_CHARVIS_SKEL_INST);
        if (!IsCanonAddr(skelInst)) return false;
        const char* si = static_cast<const char*>(skelInst);
        void* setup = *reinterpret_cast<void* const*>(si + OFF_SKELINST_SETUP);
        if (!IsCanonAddr(setup)) return false;
        void* plugSkel = *reinterpret_cast<void* const*>(static_cast<const char*>(setup) + 0x18);
        if (!IsCanonAddr(plugSkel)) return false;
        GmIso4* joints = *reinterpret_cast<GmIso4* const*>(si + OFF_SKELINST_JOINTS);
        const uint32_t jCount = *reinterpret_cast<const uint32_t*>(si + OFF_SKELINST_JCOUNT);
        if (!IsCanonAddr(joints) || jCount < 4u || jCount > 256u) return false;
        const float* pPos = reinterpret_cast<const float*>(cv + OFF_CHARVIS_POS);
        const float eyeH = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_EYE_HEIGHT);
        const float aimP = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_AIM_PITCH);
        const float aimY = *reinterpret_cast<const float*>(cv + OFF_CHARVIS_AIM_YAW);
        const float* pQ = reinterpret_cast<const float*>(cv + OFF_CHARVIS_BODY_QUAT); // w, x, y, z
        for (int i = 0; i < 3; ++i) if (!std::isfinite(pPos[i])) return false;
        for (int i = 0; i < 4; ++i) if (!std::isfinite(pQ[i])) return false;
        if (!std::isfinite(aimP) || !std::isfinite(aimY)) return false;

        out->skelInst = skelInst;
        out->plugSkel = plugSkel;
        out->joints = joints;
        out->jointCount = jCount;
        out->pos = { pPos[0], pPos[1], pPos[2] };
        out->eyeHeight = (std::isfinite(eyeH) && eyeH > 0.3f && eyeH < 3.0f) ? eyeH : 1.62f;
        out->aimPitch = aimP;
        out->aimYaw = aimY;
        out->bodyQuat = { pQ[1], pQ[2], pQ[3], pQ[0] }; // x, y, z, w
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct RawPlugSkelHeader {
    uint32_t nameCount;
    const uint32_t* nameIds;
    uint16_t jointCount;
    const uint16_t* parents;
    const GmIso4* restPose;
};

bool SafeReadPlugSkelHeader(const void* plugSkel, RawPlugSkelHeader* out) {
    if (!IsCanonAddr(plugSkel) || !out) return false;
    __try {
        const char* ps = static_cast<const char*>(plugSkel);
        const uint16_t jc = *reinterpret_cast<const uint16_t*>(ps + OFF_PLUGSKEL_JCOUNT);
        const uint32_t nc = *reinterpret_cast<const uint32_t*>(ps + OFF_PLUGSKEL_NAMECNT);
        const uint32_t* nids = *reinterpret_cast<const uint32_t* const*>(ps + OFF_PLUGSKEL_NAMEIDS);
        const uint16_t* pars = *reinterpret_cast<const uint16_t* const*>(ps + OFF_PLUGSKEL_PARENTS);
        const GmIso4* rest = *reinterpret_cast<const GmIso4* const*>(ps + OFF_PLUGSKEL_RESTPOSE);
        if (jc == 0 || jc > 256 || !IsCanonAddr(nids) || !IsCanonAddr(pars)) return false;
        out->jointCount = jc;
        out->nameCount = (std::min)(nc, static_cast<uint32_t>(256));
        out->nameIds = nids;
        out->parents = pars;
        out->restPose = IsCanonAddr(rest) ? rest : nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCopyMemory(void* dst, const void* src, size_t bytes) {
    if (!dst || !src || bytes == 0) return false;
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeCharVisArrayContains(const void* mgr, const void* targetCharVis,
                              const void** outListPtr, uint32_t* outListCnt) {
    if (!IsCanonAddr(mgr) || !IsCanonAddr(targetCharVis)) return false;
    __try {
        const char* m = static_cast<const char*>(mgr);
        const uint32_t cnt = *reinterpret_cast<const uint32_t*>(m + OFF_CHARMGR_LIST_CNT);
        if (cnt == 0 || cnt > 256) return false;
        void* const* arr = *reinterpret_cast<void* const* const*>(m + OFF_CHARMGR_LIST_PTR);
        if (!IsCanonAddr(arr)) return false;
        if (outListPtr) *outListPtr = arr;
        if (outListCnt) *outListCnt = cnt;
        for (uint32_t i = 0; i < cnt; ++i) {
            if (arr[i] == targetCharVis) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int SafeSnapshotOtherCharVis(const void* cvListPtr, uint32_t cvListCnt, const void* localCharVis,
                             SmEnemySnap* outEnemies, int maxOut) {
    if (!cvListPtr || cvListCnt <= 1 || !outEnemies || maxOut <= 0) return 0;
    int eCnt = 0;
    void* const* arr = reinterpret_cast<void* const*>(cvListPtr);
    __try {
        for (uint32_t ei = 0; ei < cvListCnt && eCnt < maxOut; ++ei) {
            void* ent = arr[ei];
            if (!ent || ent == localCharVis || !IsCanonAddr(ent)) continue;
            const char* eb = static_cast<const char*>(ent);
            const float* ep = reinterpret_cast<const float*>(eb + OFF_CHARVIS_POS);
            const float yaw = *reinterpret_cast<const float*>(eb + OFF_CHARVIS_AIM_YAW);
            const float pitch = *reinterpret_cast<const float*>(eb + OFF_CHARVIS_AIM_PITCH);
            if (!std::isfinite(ep[0]) || !std::isfinite(ep[1]) || !std::isfinite(ep[2]) ||
                !std::isfinite(yaw) || !std::isfinite(pitch)) continue;
            outEnemies[eCnt].pos[0] = ep[0];
            outEnemies[eCnt].pos[1] = ep[1];
            outEnemies[eCnt].pos[2] = ep[2];
            outEnemies[eCnt].aimYaw = yaw;
            outEnemies[eCnt].aimPitch = pitch;
            ++eCnt;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return eCnt;
}

std::vector<CharVisSkelMap> g_smSkelMaps;

int FindFirstMatchingId(const uint32_t* nameIds, uint32_t count, const uint32_t* cand, size_t candCnt) {
    for (size_t c = 0; c < candCnt; ++c) {
        if (cand[c] == 0xFFFFFFFFu) continue;
        for (uint32_t i = 0; i < count; ++i) {
            if (nameIds[i] == cand[c]) return static_cast<int>(i);
        }
    }
    return -1;
}

const CharVisSkelMap* GetOrBuildSkelMapLocked(void* plugSkel) {
    if (!plugSkel) return nullptr;
    for (const auto& entry : g_smSkelMaps) {
        if (entry.plugSkel == plugSkel) return &entry;
    }
    EnsureShootManiaBoneIdsInitialized();

    RawPlugSkelHeader hdr{};
    if (!SafeReadPlugSkelHeader(plugSkel, &hdr)) return nullptr;

    uint32_t nameIds[256] = {};
    uint16_t parents[256] = {};
    if (hdr.nameCount > 0 && !SafeCopyMemory(nameIds, hdr.nameIds, hdr.nameCount * sizeof(uint32_t))) {
        return nullptr;
    }
    if (!SafeCopyMemory(parents, hdr.parents, hdr.jointCount * sizeof(uint16_t))) {
        return nullptr;
    }

    const uint32_t n = (std::min)(hdr.nameCount, static_cast<uint32_t>(hdr.jointCount));
    CharVisSkelMap sm{};
    sm.plugSkel   = plugSkel;
    sm.jointCount = hdr.jointCount;
    std::memcpy(sm.parents, parents, hdr.jointCount * sizeof(uint16_t));
    sm.pelvis     = FindFirstMatchingId(nameIds, n, g_smBoneIds.pelvis, 3);
    sm.head       = FindFirstMatchingId(nameIds, n, g_smBoneIds.head, 2);
    sm.neck       = FindFirstMatchingId(nameIds, n, g_smBoneIds.neck, 2);
    sm.spine      = FindFirstMatchingId(nameIds, n, g_smBoneIds.spine, 2);
    sm.spine1     = FindFirstMatchingId(nameIds, n, g_smBoneIds.spine1, 2);
    sm.spine2     = FindFirstMatchingId(nameIds, n, g_smBoneIds.spine2, 2);
    sm.rClavicle  = FindFirstMatchingId(nameIds, n, g_smBoneIds.rClavicle, 3);
    sm.rUpperArm  = FindFirstMatchingId(nameIds, n, g_smBoneIds.rUpperArm, 3);
    sm.rForearm   = FindFirstMatchingId(nameIds, n, g_smBoneIds.rForearm, 3);
    sm.rHand      = FindFirstMatchingId(nameIds, n, g_smBoneIds.rHand, 3);
    sm.rFinger0   = FindFirstMatchingId(nameIds, n, g_smBoneIds.rFinger0, 2);
    sm.rFinger1   = FindFirstMatchingId(nameIds, n, g_smBoneIds.rFinger1, 2);
    sm.rFinger2   = FindFirstMatchingId(nameIds, n, g_smBoneIds.rFinger2, 2);
    sm.rFinger4   = FindFirstMatchingId(nameIds, n, g_smBoneIds.rFinger4, 2);
    sm.lClavicle  = FindFirstMatchingId(nameIds, n, g_smBoneIds.lClavicle, 3);
    sm.lUpperArm  = FindFirstMatchingId(nameIds, n, g_smBoneIds.lUpperArm, 3);
    sm.lForearm   = FindFirstMatchingId(nameIds, n, g_smBoneIds.lForearm, 3);
    sm.lHand      = FindFirstMatchingId(nameIds, n, g_smBoneIds.lHand, 3);
    sm.lFinger0   = FindFirstMatchingId(nameIds, n, g_smBoneIds.lFinger0, 2);
    sm.lFinger1   = FindFirstMatchingId(nameIds, n, g_smBoneIds.lFinger1, 2);
    sm.lFinger2   = FindFirstMatchingId(nameIds, n, g_smBoneIds.lFinger2, 2);
    sm.lFinger4   = FindFirstMatchingId(nameIds, n, g_smBoneIds.lFinger4, 2);

    if (sm.rClavicle < 0 && sm.rUpperArm >= 0) {
        const uint16_t p = sm.parents[sm.rUpperArm];
        if (p < hdr.jointCount &&
            static_cast<int>(p) != sm.spine &&
            static_cast<int>(p) != sm.spine1 &&
            static_cast<int>(p) != sm.spine2 &&
            static_cast<int>(p) != sm.pelvis) {
            sm.rClavicle = static_cast<int>(p);
        }
    }
    if (sm.lClavicle < 0 && sm.lUpperArm >= 0) {
        const uint16_t p = sm.parents[sm.lUpperArm];
        if (p < hdr.jointCount &&
            static_cast<int>(p) != sm.spine &&
            static_cast<int>(p) != sm.spine1 &&
            static_cast<int>(p) != sm.spine2 &&
            static_cast<int>(p) != sm.pelvis) {
            sm.lClavicle = static_cast<int>(p);
        }
    }

    auto markMaskFromAncestor = [&](int ancestor, bool* maskArr) {
        if (ancestor < 0 || ancestor >= static_cast<int>(hdr.jointCount)) return;
        for (uint16_t j = 0; j < hdr.jointCount; ++j) {
            if (j == static_cast<uint16_t>(ancestor)) {
                maskArr[j] = true;
                continue;
            }
            uint16_t cur = sm.parents[j];
            for (int hop = 0; hop < 32 && cur < hdr.jointCount; ++hop) {
                if (cur == static_cast<uint16_t>(ancestor)) {
                    maskArr[j] = true;
                    break;
                }
                if (sm.parents[cur] == cur) break;
                cur = sm.parents[cur];
            }
        }
    };
    if (sm.spine >= 0) {
        markMaskFromAncestor(sm.spine, sm.isUpperBody);
    } else {
        markMaskFromAncestor(sm.spine1, sm.isUpperBody);
        markMaskFromAncestor(sm.spine2, sm.isUpperBody);
        markMaskFromAncestor(sm.rClavicle, sm.isUpperBody);
        markMaskFromAncestor(sm.lClavicle, sm.isUpperBody);
        markMaskFromAncestor(sm.rUpperArm, sm.isUpperBody);
        markMaskFromAncestor(sm.lUpperArm, sm.isUpperBody);
        markMaskFromAncestor(sm.neck, sm.isUpperBody);
        markMaskFromAncestor(sm.head, sm.isUpperBody);
    }
    markMaskFromAncestor(sm.rUpperArm, sm.isRightArm);
    markMaskFromAncestor(sm.lUpperArm, sm.isLeftArm);

    auto collectDescendants = [&](int ancestor, bool includeSelf, std::vector<uint16_t>& outList) {
        if (ancestor < 0 || ancestor >= static_cast<int>(hdr.jointCount)) return;
        for (uint16_t j = 0; j < hdr.jointCount; ++j) {
            if (j == static_cast<uint16_t>(ancestor)) {
                if (includeSelf) outList.push_back(j);
                continue;
            }
            uint16_t cur = sm.parents[j];
            for (int hop = 0; hop < 32 && cur < hdr.jointCount; ++hop) {
                if (cur == static_cast<uint16_t>(ancestor)) {
                    outList.push_back(j);
                    break;
                }
                if (sm.parents[cur] == cur) break;
                cur = sm.parents[cur];
            }
        }
    };
    collectDescendants(sm.head, true, sm.headDescendants);
    collectDescendants(sm.rHand, false, sm.rHandDescendants);
    collectDescendants(sm.lHand, false, sm.lHandDescendants);

    Vec3 diagRBindC1{}, diagRBindC2{}, diagLBindC1{}, diagLBindC2{};
    if (hdr.restPose &&
        SafeCopyMemory(sm.restPose, hdr.restPose, hdr.jointCount * sizeof(GmIso4))) {
        bool allFinite = true;
        for (uint32_t j = 0; j < hdr.jointCount; ++j) {
            if (!IsIsoFinite(sm.restPose[j])) {
                allFinite = false;
                break;
            }
        }
        auto jointLen = [&](int a, int b) -> float {
            if (a < 0 || b < 0) return 0.0f;
            const Vec3 pa{ sm.restPose[a].tx, sm.restPose[a].ty, sm.restPose[a].tz };
            const Vec3 pb{ sm.restPose[b].tx, sm.restPose[b].ty, sm.restPose[b].tz };
            return std::sqrt(LenSq(pb - pa));
        };
        const bool limbsOk = allFinite &&
            sm.head >= 0 && sm.neck >= 0 &&
            jointLen(sm.rUpperArm, sm.rForearm) > 0.05f &&
            jointLen(sm.rForearm, sm.rHand) > 0.05f &&
            jointLen(sm.lUpperArm, sm.lForearm) > 0.05f &&
            jointLen(sm.lForearm, sm.lHand) > 0.05f;

        if (limbsOk) {
            sm.hasRestPose = true;
            const Vec3 pShR{ sm.restPose[sm.rUpperArm].tx, sm.restPose[sm.rUpperArm].ty, sm.restPose[sm.rUpperArm].tz };
            const Vec3 pShL{ sm.restPose[sm.lUpperArm].tx, sm.restPose[sm.lUpperArm].ty, sm.restPose[sm.lUpperArm].tz };
            const Vec3 pNeck{ sm.restPose[sm.neck].tx, sm.restPose[sm.neck].ty, sm.restPose[sm.neck].tz };

            // Use pure vertical worldUp so natural spinal S-curve never pitches torso forward into VR eyes
            const Vec3 worldUp{ 0.0f, 1.0f, 0.0f };
            Vec3 restLeft = Normalize({ pShL.x - pShR.x, 0.0f, pShL.z - pShR.z }, { 1.0f, 0.0f, 0.0f });
            const Vec3 restFwd = Normalize(Cross(restLeft, worldUp), { 0.0f, 0.0f, 1.0f });
            const Vec3 restUp  = worldUp;
            restLeft = Normalize(Cross(restUp, restFwd), { 1.0f, 0.0f, 0.0f });
            sm.restBodyFrame = Mat3FromColumns(restLeft, restUp, restFwd);
            sm.restBodyRootXZ = { pNeck.x, 0.0f, pNeck.z };
            sm.restEyeY = (sm.head >= 0) ? (sm.restPose[sm.head].ty + 0.11f) : (pNeck.y + 0.21f);

            auto findKnuckleThumbRef = [&](int handIdx, const Vec3& c2, const Vec3& fallbackRef) -> Vec3 {
                if (handIdx < 0) return fallbackRef;
                uint16_t children[8] = {};
                int childCount = 0;
                for (uint16_t j = 0; j < hdr.jointCount && childCount < 8; ++j) {
                    if (j != static_cast<uint16_t>(handIdx) && sm.parents[j] == static_cast<uint16_t>(handIdx)) {
                        children[childCount++] = j;
                    }
                }
                if (childCount < 2) return fallbackRef;
                Vec3 bestPerp = fallbackRef;
                float maxLenSq = 1e-4f;
                for (int i = 0; i < childCount; ++i) {
                    const uint16_t a = children[i];
                    const Vec3 pa{ sm.restPose[a].tx, sm.restPose[a].ty, sm.restPose[a].tz };
                    for (int k = i + 1; k < childCount; ++k) {
                        const uint16_t b = children[k];
                        const Vec3 pb{ sm.restPose[b].tx, sm.restPose[b].ty, sm.restPose[b].tz };
                        const Vec3 diff = pa - pb;
                        const Vec3 perp = diff - c2 * Dot(diff, c2);
                        const float lsq = LenSq(perp);
                        if (lsq > maxLenSq) {
                            maxLenSq = lsq;
                            bestPerp = perp;
                        }
                    }
                }
                if (maxLenSq <= 1e-4f) return fallbackRef;
                const Vec3 frontUpBias = restFwd + (restUp * 0.4f);
                if (Dot(bestPerp, frontUpBias) < 0.0f) {
                    bestPerp = { -bestPerp.x, -bestPerp.y, -bestPerp.z };
                }
                return bestPerp;
            };

            // Right Forearm Blaster coaxial grip frame (weapon gauntlet mounted on Bip01 R Forearm)
            {
                const Vec3 pElR{ sm.restPose[sm.rForearm].tx, sm.restPose[sm.rForearm].ty, sm.restPose[sm.rForearm].tz };
                const Vec3 pHaR{ sm.restPose[sm.rHand].tx, sm.restPose[sm.rHand].ty, sm.restPose[sm.rHand].tz };
                const Vec3 c2 = Normalize(pHaR - pElR, { -1.0f, 0.0f, 0.0f });
                Vec3 thumbRef = restFwd;
                bool hasNamedFingerSpan = false;
                if (sm.rFinger0 >= 0 && sm.rFinger4 >= 0) {
                    const Vec3 pT{ sm.restPose[sm.rFinger0].tx, sm.restPose[sm.rFinger0].ty, sm.restPose[sm.rFinger0].tz };
                    const Vec3 pP{ sm.restPose[sm.rFinger4].tx, sm.restPose[sm.rFinger4].ty, sm.restPose[sm.rFinger4].tz };
                    if (LenSq(pT - pP) > 1e-4f) { thumbRef = pT - pP; hasNamedFingerSpan = true; }
                } else if (sm.rFinger1 >= 0 && sm.rFinger4 >= 0) {
                    const Vec3 pI{ sm.restPose[sm.rFinger1].tx, sm.restPose[sm.rFinger1].ty, sm.restPose[sm.rFinger1].tz };
                    const Vec3 pP{ sm.restPose[sm.rFinger4].tx, sm.restPose[sm.rFinger4].ty, sm.restPose[sm.rFinger4].tz };
                    if (LenSq(pI - pP) > 1e-4f) { thumbRef = pI - pP; hasNamedFingerSpan = true; }
                }
                if (!hasNamedFingerSpan) {
                    thumbRef = findKnuckleThumbRef(sm.rHand, c2, restFwd);
                }
                Vec3 c1 = thumbRef - c2 * Dot(thumbRef, c2);
                if (LenSq(c1) < 1e-5f) {
                    c1 = restFwd - c2 * Dot(restFwd, c2);
                }
                c1 = Normalize(c1, restFwd);
                const Vec3 c0 = Normalize(Cross(c1, c2), { 0.0f, -1.0f, 0.0f });
                c1 = Normalize(Cross(c2, c0), c1);
                const Mat3 bindRForeFrame = Mat3FromColumns(c0, c1, c2);
                sm.restRForeGrip = MulMat3(Mat3Transpose(bindRForeFrame), Mat3FromIso(sm.restPose[sm.rForearm]));
                sm.restRHandInForearm = MulIso(InverseRigidIso(sm.restPose[sm.rForearm]), sm.restPose[sm.rHand]);
                sm.hasRestRForeFrame = IsIsoFinite(sm.restRHandInForearm);
                diagRBindC1 = c1;
                diagRBindC2 = c2;
            }

            // Left Hand anatomical grip frame
            {
                const Vec3 pForeL{ sm.restPose[sm.lForearm].tx, sm.restPose[sm.lForearm].ty, sm.restPose[sm.lForearm].tz };
                const Vec3 pHaL{ sm.restPose[sm.lHand].tx, sm.restPose[sm.lHand].ty, sm.restPose[sm.lHand].tz };
                Vec3 c2 = Normalize(pHaL - pForeL, { 1.0f, 0.0f, 0.0f });
                if (sm.lFinger2 >= 0) {
                    const Vec3 pMid{ sm.restPose[sm.lFinger2].tx, sm.restPose[sm.lFinger2].ty, sm.restPose[sm.lFinger2].tz };
                    if (LenSq(pMid - pHaL) > 1e-4f) {
                        c2 = Normalize(pMid - pHaL, c2);
                    }
                } else if (sm.lHand >= 0) {
                    Vec3 sumChild{};
                    int childCount = 0;
                    for (uint16_t j = 0; j < hdr.jointCount; ++j) {
                        if (j != static_cast<uint16_t>(sm.lHand) && sm.parents[j] == static_cast<uint16_t>(sm.lHand)) {
                            sumChild = sumChild + Vec3{ sm.restPose[j].tx, sm.restPose[j].ty, sm.restPose[j].tz };
                            ++childCount;
                        }
                    }
                    if (childCount > 0) {
                        const Vec3 avgChild = sumChild * (1.0f / static_cast<float>(childCount));
                        if (LenSq(avgChild - pHaL) > 1e-4f) {
                            c2 = Normalize(avgChild - pHaL, c2);
                        }
                    }
                }
                Vec3 thumbRef = restFwd;
                bool hasNamedFingerSpan = false;
                if (sm.lFinger0 >= 0 && sm.lFinger4 >= 0) {
                    const Vec3 pT{ sm.restPose[sm.lFinger0].tx, sm.restPose[sm.lFinger0].ty, sm.restPose[sm.lFinger0].tz };
                    const Vec3 pP{ sm.restPose[sm.lFinger4].tx, sm.restPose[sm.lFinger4].ty, sm.restPose[sm.lFinger4].tz };
                    if (LenSq(pT - pP) > 1e-4f) { thumbRef = pT - pP; hasNamedFingerSpan = true; }
                } else if (sm.lFinger1 >= 0 && sm.lFinger4 >= 0) {
                    const Vec3 pI{ sm.restPose[sm.lFinger1].tx, sm.restPose[sm.lFinger1].ty, sm.restPose[sm.lFinger1].tz };
                    const Vec3 pP{ sm.restPose[sm.lFinger4].tx, sm.restPose[sm.lFinger4].ty, sm.restPose[sm.lFinger4].tz };
                    if (LenSq(pI - pP) > 1e-4f) { thumbRef = pI - pP; hasNamedFingerSpan = true; }
                }
                if (!hasNamedFingerSpan) {
                    thumbRef = findKnuckleThumbRef(sm.lHand, c2, restFwd);
                }
                Vec3 c1 = thumbRef - c2 * Dot(thumbRef, c2);
                if (LenSq(c1) < 1e-5f) {
                    c1 = restFwd - c2 * Dot(restFwd, c2);
                }
                c1 = Normalize(c1, restFwd);
                const Vec3 c0 = Normalize(Cross(c1, c2), { 0.0f, 1.0f, 0.0f });
                c1 = Normalize(Cross(c2, c0), c1);
                const Mat3 bindLFrame = Mat3FromColumns(c0, c1, c2);
                sm.restLGrip = MulMat3(Mat3Transpose(bindLFrame), Mat3FromIso(sm.restPose[sm.lHand]));
                sm.hasRestLFrame = true;
                diagLBindC1 = c1;
                diagLBindC2 = c2;
            }

            if (sm.head >= 0) {
                sm.restHeadGrip = MulMat3(Mat3Transpose(sm.restBodyFrame), Mat3FromIso(sm.restPose[sm.head]));
                sm.hasRestHeadFrame = true;
            }
        }
    }

    if (g_smSkelMaps.size() >= 16) g_smSkelMaps.erase(g_smSkelMaps.begin());
    g_smSkelMaps.push_back(sm);
    const CharVisSkelMap& stored = g_smSkelMaps.back();
    LOG("ShootMania SkelMap (%p, n=%u, restPose=%d): pelvis=%d head=%d(desc=%zu) neck=%d spine=%d/%d clav(R=%d L=%d) R=%d/%d/%d(desc=%zu,f=%d/%d/%d) L=%d/%d/%d(desc=%zu,f=%d/%d/%d)",
        plugSkel, stored.jointCount, stored.hasRestPose ? 1 : 0, stored.pelvis,
        stored.head, stored.headDescendants.size(), stored.neck, stored.spine, stored.spine1,
        stored.rClavicle, stored.lClavicle,
        stored.rUpperArm, stored.rForearm, stored.rHand, stored.rHandDescendants.size(),
        stored.rFinger0, stored.rFinger2, stored.rFinger4,
        stored.lUpperArm, stored.lForearm, stored.lHand, stored.lHandDescendants.size(),
        stored.lFinger0, stored.lFinger2, stored.lFinger4);
    if (stored.hasRestPose) {
        const auto& r = stored.restPose;
        const Vec3 pPv = (stored.pelvis >= 0) ? Vec3{ r[stored.pelvis].tx, r[stored.pelvis].ty, r[stored.pelvis].tz } : Vec3{};
        LOG("SM RestPose: eyeY=%.3f rootXZ=(%.3f,%.3f) pelvis=(%.3f,%.3f,%.3f) neck=(%.3f,%.3f,%.3f) head=(%.3f,%.3f,%.3f) shR=(%.3f,%.3f,%.3f) elR=(%.3f,%.3f,%.3f) haR=(%.3f,%.3f,%.3f) shL=(%.3f,%.3f,%.3f) elL=(%.3f,%.3f,%.3f) haL=(%.3f,%.3f,%.3f) bindR_c1=(%.2f,%.2f,%.2f) bindR_c2=(%.2f,%.2f,%.2f) bindL_c1=(%.2f,%.2f,%.2f) bindL_c2=(%.2f,%.2f,%.2f)",
            stored.restEyeY, stored.restBodyRootXZ.x, stored.restBodyRootXZ.z,
            pPv.x, pPv.y, pPv.z,
            r[stored.neck].tx, r[stored.neck].ty, r[stored.neck].tz,
            r[stored.head].tx, r[stored.head].ty, r[stored.head].tz,
            r[stored.rUpperArm].tx, r[stored.rUpperArm].ty, r[stored.rUpperArm].tz,
            r[stored.rForearm].tx, r[stored.rForearm].ty, r[stored.rForearm].tz,
            r[stored.rHand].tx, r[stored.rHand].ty, r[stored.rHand].tz,
            r[stored.lUpperArm].tx, r[stored.lUpperArm].ty, r[stored.lUpperArm].tz,
            r[stored.lForearm].tx, r[stored.lForearm].ty, r[stored.lForearm].tz,
            r[stored.lHand].tx, r[stored.lHand].ty, r[stored.lHand].tz,
            diagRBindC1.x, diagRBindC1.y, diagRBindC1.z,
            diagRBindC2.x, diagRBindC2.y, diagRBindC2.z,
            diagLBindC1.x, diagLBindC1.y, diagLBindC1.z,
            diagLBindC2.x, diagLBindC2.y, diagLBindC2.z);
    }
    return &g_smSkelMaps.back();
}

struct CharVisSavedPose {
    void* charVis = nullptr;
    uint32_t jointCount = 0;
    int checkJoint = -1;
    GmIso4 writtenSentinel{};
    GmIso4 savedJoints[256] = {};
    ULONGLONG lastUsedMs = 0;
};
std::vector<CharVisSavedPose> g_smSavedPoses;

CharVisSavedPose* FindOrAllocSavedPoseLocked(void* charVis) {
    for (auto& e : g_smSavedPoses) {
        if (e.charVis == charVis) return &e;
    }
    if (g_smSavedPoses.size() >= 16) {
        size_t oldestIdx = 0;
        for (size_t i = 1; i < g_smSavedPoses.size(); ++i) {
            if (g_smSavedPoses[i].lastUsedMs < g_smSavedPoses[oldestIdx].lastUsedMs) {
                oldestIdx = i;
            }
        }
        g_smSavedPoses.erase(g_smSavedPoses.begin() + static_cast<ptrdiff_t>(oldestIdx));
    }
    CharVisSavedPose blank{};
    blank.charVis = charVis;
    g_smSavedPoses.push_back(blank);
    return &g_smSavedPoses.back();
}

void RestoreSavedCharVisPoseLocked(void* charVis) {
    if (!charVis) return;
    for (auto it = g_smSavedPoses.begin(); it != g_smSavedPoses.end(); ++it) {
        if (it->charVis != charVis) continue;
        RawCharVisSnap snap{};
        if (it->checkJoint >= 0 && it->jointCount > 0 &&
            SafeReadCharVisSnap(charVis, &snap) &&
            snap.jointCount == it->jointCount &&
            static_cast<uint32_t>(it->checkJoint) < snap.jointCount) {
            GmIso4 curCheck{};
            if (SafeCopyMemory(&curCheck, &snap.joints[it->checkJoint], sizeof(GmIso4)) &&
                std::memcmp(&curCheck, &it->writtenSentinel, sizeof(GmIso4)) == 0) {
                SafeCopyMemory(snap.joints, it->savedJoints, snap.jointCount * sizeof(GmIso4));
            }
        }
        g_smSavedPoses.erase(it);
        return;
    }
}

struct CharVisVRPose {
    bool hasHmd = false;
    Vec3 hmdPosW{};
    Mat3 hmdRotW{};
    bool hasLeftHand = false;
    Vec3 leftPosW{};
    Mat3 leftRotW{};
    bool hasRightHand = false;
    Vec3 rightPosW{};
    Mat3 rightRotW{};
    Vec3 bodyLeftW{};
    Vec3 bodyUpW{};
    Vec3 bodyDirW{};
    int  aimMode = SM_AIM_HAND;
};

void ConvertXrPoseToGameWorld(const XrPosef& poseXR, const Vec3& recenterPos, float recenterYaw,
                              float effScale, const Vec3& anchorLeft, const Vec3& anchorUp,
                              const Vec3& anchorDir, const Vec3& seatPos,
                              Vec3& outWorldPos, Mat3& outWorldRot) {
    Quat unyaw{ 0.0f, std::sin(-0.5f * recenterYaw), 0.0f, std::cos(-0.5f * recenterYaw) };
    Vec3 relPosXR = RotateVec(unyaw, {
        poseXR.position.x - recenterPos.x,
        poseXR.position.y - recenterPos.y,
        poseXR.position.z - recenterPos.z
    });
    Quat oriXR = NormalizeQuat({
        poseXR.orientation.x, poseXR.orientation.y,
        poseXR.orientation.z, poseXR.orientation.w
    });
    Quat relQuatXR = NormalizeQuat(MulQuat(unyaw, oriXR));

    // OpenXR (+X Right, +Y Up, -Z Fwd) -> GameBox (+X Left, +Y Up, +Z Fwd)
    Vec3 pTM = Vec3{ -relPosXR.x, relPosXR.y, -relPosXR.z } * effScale;
    Quat qTM = NormalizeQuat({ -relQuatXR.x, relQuatXR.y, -relQuatXR.z, relQuatXR.w });

    outWorldPos = seatPos + (anchorLeft * pTM.x) + (anchorUp * pTM.y) + (anchorDir * pTM.z);

    Vec3 localLeft = RotateVec(qTM, { 1.0f, 0.0f, 0.0f });
    Vec3 localUp   = RotateVec(qTM, { 0.0f, 1.0f, 0.0f });
    Vec3 localDir  = RotateVec(qTM, { 0.0f, 0.0f, 1.0f });

    Vec3 wLeft = Normalize((anchorLeft * localLeft.x) + (anchorUp * localLeft.y) + (anchorDir * localLeft.z), anchorLeft);
    Vec3 wUp   = Normalize((anchorLeft * localUp.x)   + (anchorUp * localUp.y)   + (anchorDir * localUp.z),   anchorUp);
    Vec3 wDir  = Normalize((anchorLeft * localDir.x)  + (anchorUp * localDir.y)  + (anchorDir * localDir.z),  anchorDir);
    wLeft = Normalize(Cross(wUp, wDir), wLeft);
    wUp   = Normalize(Cross(wDir, wLeft), wUp);
    outWorldRot = Mat3FromColumns(wLeft, wUp, wDir);
}

void SolveTwoBoneArmIK(const GmIso4* origJoints, uint32_t jointCount,
                       int upperIdx, int foreIdx, int handIdx,
                       const std::vector<uint16_t>& handDesc,
                       const Vec3& targetHandM, const Mat3& targetHandRotM,
                       float sideSign, const Vec3& shoulderPosM,
                       GmIso4* outJoints) {
    if (upperIdx < 0 || foreIdx < 0 || handIdx < 0) return;
    if (static_cast<uint32_t>(upperIdx) >= jointCount ||
        static_cast<uint32_t>(foreIdx) >= jointCount ||
        static_cast<uint32_t>(handIdx) >= jointCount) return;

    const Vec3 pSh0{ origJoints[upperIdx].tx, origJoints[upperIdx].ty, origJoints[upperIdx].tz };
    const Vec3 pEl0{ origJoints[foreIdx].tx,  origJoints[foreIdx].ty,  origJoints[foreIdx].tz };
    const Vec3 pHa0{ origJoints[handIdx].tx,  origJoints[handIdx].ty,  origJoints[handIdx].tz };

    const Vec3 pSh = shoulderPosM;
    const Vec3 dUpper0 = pEl0 - pSh0;
    const Vec3 dFore0  = pHa0 - pEl0;
    const float l1 = std::sqrt(LenSq(dUpper0));
    const float l2 = std::sqrt(LenSq(dFore0));
    if (l1 < 0.05f || l2 < 0.05f) return;

    Vec3 toTarget = targetHandM - pSh;
    float dist = std::sqrt(LenSq(toTarget));
    const float minReach = std::fabs(l1 - l2) + 0.04f;
    const float maxReach = (l1 + l2) * 0.985f;
    Vec3 dir = Normalize(toTarget, { 0.0f, -0.3f, 0.95f });
    if (dist < minReach) {
        dist = minReach;
    } else if (dist > maxReach) {
        dist = maxReach;
    }
    const Vec3 pHa = pSh + dir * dist;

    const Vec3 animMid = (pSh0 + pHa0) * 0.5f;
    const Vec3 animPole = Normalize(pEl0 - animMid, { sideSign, -1.0f, -0.4f });
    const Vec3 anatPole = Normalize({ sideSign * 0.70f, -0.80f, -0.50f }, { sideSign, -1.0f, 0.0f });
    Vec3 pole = Normalize((anatPole * 0.65f) + (animPole * 0.35f), anatPole);
    Vec3 poleOrtho = pole - dir * Dot(pole, dir);
    if (LenSq(poleOrtho) < 1e-4f) {
        poleOrtho = Cross(dir, { 0.0f, 1.0f, 0.0f });
        if (LenSq(poleOrtho) < 1e-4f) poleOrtho = { sideSign, 0.0f, 0.0f };
    }
    poleOrtho = Normalize(poleOrtho, { sideSign, 0.0f, 0.0f });

    const float cosA = std::clamp((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f, 1.0f);
    const float sinA = std::sqrt((std::max)(0.0f, 1.0f - cosA * cosA));
    const Vec3 pEl = pSh + dir * (l1 * cosA) + poleOrtho * (l1 * sinA);

    const Quat qUpper = ShortestArcQuat(dUpper0, pEl - pSh);
    const Quat qFore  = ShortestArcQuat(dFore0,  pHa - pEl);

    const GmIso4 newUpper = MakeIso(MulMat3(Mat3FromQuat(qUpper), Mat3FromIso(origJoints[upperIdx])), pSh);
    const GmIso4 newFore  = MakeIso(MulMat3(Mat3FromQuat(qFore),  Mat3FromIso(origJoints[foreIdx])),  pEl);
    const GmIso4 newHand  = MakeIso(targetHandRotM, pHa);
    if (!IsIsoFinite(newUpper) || !IsIsoFinite(newFore) || !IsIsoFinite(newHand)) return;

    outJoints[upperIdx] = newUpper;
    outJoints[foreIdx]  = newFore;
    outJoints[handIdx]  = newHand;

    const GmIso4 handDelta = MulIso(newHand, InverseRigidIso(origJoints[handIdx]));
    for (uint16_t dIdx : handDesc) {
        if (dIdx >= jointCount) continue;
        const GmIso4 moved = MulIso(handDelta, origJoints[dIdx]);
        if (IsIsoFinite(moved)) {
            outJoints[dIdx] = moved;
        }
    }
}

void SolveCoaxialForearmBlasterIK(const CharVisSkelMap& sm, const GmIso4* origJoints, uint32_t jointCount,
                                  const Vec3& rightPosM, const Mat3& rightRotM,
                                  const Vec3& vrBodyFwdM, const Mat3& vrBodyRotM,
                                  GmIso4* outJoints) {
    if (!sm.hasRestPose || !sm.hasRestRForeFrame) return;
    if (sm.rUpperArm < 0 || sm.rForearm < 0 || sm.rHand < 0) return;
    if (static_cast<uint32_t>(sm.rUpperArm) >= jointCount ||
        static_cast<uint32_t>(sm.rForearm) >= jointCount ||
        static_cast<uint32_t>(sm.rHand) >= jointCount) return;

    const Vec3 pSh0{ outJoints[sm.rUpperArm].tx, outJoints[sm.rUpperArm].ty, outJoints[sm.rUpperArm].tz };
    const Vec3 pElBase{ outJoints[sm.rForearm].tx, outJoints[sm.rForearm].ty, outJoints[sm.rForearm].tz };
    const Vec3 dUpperBase = pElBase - pSh0;

    const Vec3 rUpperVec{
        sm.restPose[sm.rForearm].tx - sm.restPose[sm.rUpperArm].tx,
        sm.restPose[sm.rForearm].ty - sm.restPose[sm.rUpperArm].ty,
        sm.restPose[sm.rForearm].tz - sm.restPose[sm.rUpperArm].tz
    };
    const Vec3 rForeVec{
        sm.restPose[sm.rHand].tx - sm.restPose[sm.rForearm].tx,
        sm.restPose[sm.rHand].ty - sm.restPose[sm.rForearm].ty,
        sm.restPose[sm.rHand].tz - sm.restPose[sm.rForearm].tz
    };
    const float l1 = std::sqrt(LenSq(rUpperVec));
    const float l2 = std::sqrt(LenSq(rForeVec));
    if (l1 < 0.05f || l2 < 0.05f) return;

    const Vec3 aimFwdM = Normalize({ rightRotM.m[0][2], rightRotM.m[1][2], rightRotM.m[2][2] }, vrBodyFwdM);
    const Vec3 pHaTarget = rightPosM - aimFwdM * 0.045f;
    const Vec3 pElIdeal  = pHaTarget - aimFwdM * l2;

    Vec3 pSh = pSh0;
    const Vec3 toEl0 = pElIdeal - pSh0;
    const float dShEl0 = std::sqrt(LenSq(toEl0));
    if (dShEl0 > l1) {
        const float protract = (std::min)(0.06f, dShEl0 - l1);
        pSh = pSh0 + Normalize(toEl0, vrBodyFwdM) * protract;
        if (sm.rClavicle >= 0 && static_cast<uint32_t>(sm.rClavicle) < jointCount && protract > 1e-4f) {
            const Vec3 clavPos{ outJoints[sm.rClavicle].tx, outJoints[sm.rClavicle].ty, outJoints[sm.rClavicle].tz };
            if (LenSq(pSh0 - clavPos) > 1e-4f && LenSq(pSh - clavPos) > 1e-4f) {
                const Quat qClav = ShortestArcQuat(pSh0 - clavPos, pSh - clavPos);
                const GmIso4 newClav = MakeIso(MulMat3(Mat3FromQuat(qClav), Mat3FromIso(outJoints[sm.rClavicle])), clavPos);
                if (IsIsoFinite(newClav)) {
                    outJoints[sm.rClavicle] = newClav;
                }
            }
        }
    }

    const Vec3 toEl = pElIdeal - pSh;
    const float dShEl = std::sqrt(LenSq(toEl));
    Vec3 pEl = pElIdeal;
    Vec3 pHa = pHaTarget;
    if (dShEl > l1 * 0.995f) {
        pEl = pSh + Normalize(toEl, vrBodyFwdM) * (l1 * 0.995f);
        pHa = pEl + aimFwdM * l2;
    } else if (dShEl < 0.10f) {
        const Vec3 poleM = Normalize(MulMat3Vec(vrBodyRotM, { -0.70f, -0.80f, -0.45f }), { -1.0f, -1.0f, 0.0f });
        pEl = pSh + poleM * 0.10f;
        pHa = pEl + aimFwdM * l2;
    }
    (void)pHa;

    const Quat qUpper = ShortestArcQuat(dUpperBase, pEl - pSh);
    const GmIso4 newUpper = MakeIso(MulMat3(Mat3FromQuat(qUpper), Mat3FromIso(outJoints[sm.rUpperArm])), pSh);
    const GmIso4 newFore  = MakeIso(MulMat3(rightRotM, sm.restRForeGrip), pEl);
    const GmIso4 newHand  = MulIso(newFore, sm.restRHandInForearm);
    if (!IsIsoFinite(newUpper) || !IsIsoFinite(newFore) || !IsIsoFinite(newHand)) return;

    outJoints[sm.rUpperArm] = newUpper;
    outJoints[sm.rForearm]  = newFore;
    outJoints[sm.rHand]     = newHand;

    const GmIso4 handDelta = MulIso(newHand, InverseRigidIso(origJoints[sm.rHand]));
    for (uint16_t dIdx : sm.rHandDescendants) {
        if (dIdx >= jointCount) continue;
        const GmIso4 moved = MulIso(handDelta, origJoints[dIdx]);
        if (IsIsoFinite(moved)) {
            outJoints[dIdx] = moved;
        }
    }
}

void SolveRestPoseLeftArmIK(const CharVisSkelMap& sm, const GmIso4* origJoints, uint32_t jointCount,
                            const Vec3& leftPosM, const Mat3& leftRotM,
                            const Vec3& vrBodyFwdM, const Vec3& vrBodyUpM, const Mat3& vrBodyRotM,
                            GmIso4* outJoints) {
    if (!sm.hasRestPose || !sm.hasRestLFrame) return;
    if (sm.lUpperArm < 0 || sm.lForearm < 0 || sm.lHand < 0) return;
    if (static_cast<uint32_t>(sm.lUpperArm) >= jointCount ||
        static_cast<uint32_t>(sm.lForearm) >= jointCount ||
        static_cast<uint32_t>(sm.lHand) >= jointCount) return;

    const Vec3 pSh0{ outJoints[sm.lUpperArm].tx, outJoints[sm.lUpperArm].ty, outJoints[sm.lUpperArm].tz };
    const Vec3 pElBase{ outJoints[sm.lForearm].tx, outJoints[sm.lForearm].ty, outJoints[sm.lForearm].tz };
    const Vec3 pHaBase{ outJoints[sm.lHand].tx, outJoints[sm.lHand].ty, outJoints[sm.lHand].tz };
    const Vec3 dUpperBase = pElBase - pSh0;
    const Vec3 dForeBase  = pHaBase - pElBase;

    const Vec3 rUpperVec{
        sm.restPose[sm.lForearm].tx - sm.restPose[sm.lUpperArm].tx,
        sm.restPose[sm.lForearm].ty - sm.restPose[sm.lUpperArm].ty,
        sm.restPose[sm.lForearm].tz - sm.restPose[sm.lUpperArm].tz
    };
    const Vec3 rForeVec{
        sm.restPose[sm.lHand].tx - sm.restPose[sm.lForearm].tx,
        sm.restPose[sm.lHand].ty - sm.restPose[sm.lForearm].ty,
        sm.restPose[sm.lHand].tz - sm.restPose[sm.lForearm].tz
    };
    const float l1 = std::sqrt(LenSq(rUpperVec));
    const float l2 = std::sqrt(LenSq(rForeVec));
    if (l1 < 0.05f || l2 < 0.05f) return;

    const Vec3 leftFwdM = Normalize({ leftRotM.m[0][2], leftRotM.m[1][2], leftRotM.m[2][2] }, vrBodyFwdM);
    const Vec3 pHaTarget = leftPosM - leftFwdM * 0.050f;

    Vec3 pSh = pSh0;
    const Vec3 toTarget0 = pHaTarget - pSh0;
    const float dist0 = std::sqrt(LenSq(toTarget0));
    const float protractThresh = (l1 + l2) * 0.96f;
    if (dist0 > protractThresh) {
        const float protract = (std::min)(0.05f, dist0 - protractThresh);
        pSh = pSh0 + Normalize(toTarget0, vrBodyFwdM) * protract;
        if (sm.lClavicle >= 0 && static_cast<uint32_t>(sm.lClavicle) < jointCount && protract > 1e-4f) {
            const Vec3 clavPos{ outJoints[sm.lClavicle].tx, outJoints[sm.lClavicle].ty, outJoints[sm.lClavicle].tz };
            if (LenSq(pSh0 - clavPos) > 1e-4f && LenSq(pSh - clavPos) > 1e-4f) {
                const Quat qClav = ShortestArcQuat(pSh0 - clavPos, pSh - clavPos);
                const GmIso4 newClav = MakeIso(MulMat3(Mat3FromQuat(qClav), Mat3FromIso(outJoints[sm.lClavicle])), clavPos);
                if (IsIsoFinite(newClav)) {
                    outJoints[sm.lClavicle] = newClav;
                }
            }
        }
    }

    const Vec3 toTarget = pHaTarget - pSh;
    float dist = std::sqrt(LenSq(toTarget));
    const float minReach = std::fabs(l1 - l2) + 0.04f;
    const float maxReach = (l1 + l2) * 0.99f;
    const Vec3 dir = Normalize(toTarget, vrBodyFwdM);
    dist = std::clamp(dist, minReach, maxReach);
    const Vec3 pHa = pSh + dir * dist;

    const Vec3 poleM = Normalize(MulMat3Vec(vrBodyRotM, { 0.75f, -0.85f, -0.50f }), { 1.0f, -1.0f, 0.0f });
    Vec3 poleOrtho = poleM - dir * Dot(poleM, dir);
    if (LenSq(poleOrtho) < 1e-4f) {
        poleOrtho = Cross(dir, vrBodyUpM);
        if (LenSq(poleOrtho) < 1e-4f) {
            poleOrtho = MulMat3Vec(vrBodyRotM, { 1.0f, 0.0f, 0.0f });
        }
    }
    poleOrtho = Normalize(poleOrtho, { 1.0f, 0.0f, 0.0f });

    const float cosA = std::clamp((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f, 1.0f);
    const float sinA = std::sqrt((std::max)(0.0f, 1.0f - cosA * cosA));
    const Vec3 pEl = pSh + dir * (l1 * cosA) + poleOrtho * (l1 * sinA);

    const Mat3 upperRot = MulMat3(Mat3FromQuat(ShortestArcQuat(dUpperBase, pEl - pSh)),
                                  Mat3FromIso(outJoints[sm.lUpperArm]));
    const Vec3 foreAxis = Normalize(pHa - pEl, leftFwdM);
    Mat3 foreRot = MulMat3(Mat3FromQuat(ShortestArcQuat(dForeBase, pHa - pEl)),
                           Mat3FromIso(outJoints[sm.lForearm]));

    // Distribute 50% of wrist roll along the forearm to prevent wrist candy-wrapping
    const Mat3 restHandInForeR = MulMat3(Mat3Transpose(Mat3FromIso(sm.restPose[sm.lForearm])),
                                         Mat3FromIso(sm.restPose[sm.lHand]));
    const Mat3 expectedLBasis = MulMat3(MulMat3(foreRot, restHandInForeR), Mat3Transpose(sm.restLGrip));
    const Vec3 curThumb{ expectedLBasis.m[0][1], expectedLBasis.m[1][1], expectedLBasis.m[2][1] };
    const Vec3 tgtThumb{ leftRotM.m[0][1], leftRotM.m[1][1], leftRotM.m[2][1] };
    Vec3 curPerp = curThumb - foreAxis * Dot(curThumb, foreAxis);
    Vec3 tgtPerp = tgtThumb - foreAxis * Dot(tgtThumb, foreAxis);
    if (LenSq(curPerp) > 0.04f && LenSq(tgtPerp) > 0.04f) {
        curPerp = Normalize(curPerp, curPerp);
        tgtPerp = Normalize(tgtPerp, tgtPerp);
        const float cosT = std::clamp(Dot(curPerp, tgtPerp), -1.0f, 1.0f);
        const float sinT = Dot(foreAxis, Cross(curPerp, tgtPerp));
        const float halfAng = 0.5f * std::atan2(sinT, cosT);
        const float sh = std::sin(halfAng);
        const Quat qTwist{ foreAxis.x * sh, foreAxis.y * sh, foreAxis.z * sh, std::cos(halfAng) };
        foreRot = MulMat3(Mat3FromQuat(qTwist), foreRot);
    }

    const GmIso4 newUpper = MakeIso(upperRot, pSh);
    const GmIso4 newFore  = MakeIso(foreRot, pEl);
    const GmIso4 newHand  = MakeIso(MulMat3(leftRotM, sm.restLGrip), pHa);
    if (!IsIsoFinite(newUpper) || !IsIsoFinite(newFore) || !IsIsoFinite(newHand)) return;

    outJoints[sm.lUpperArm] = newUpper;
    outJoints[sm.lForearm]  = newFore;
    outJoints[sm.lHand]     = newHand;

    const GmIso4 handDelta = MulIso(newHand, InverseRigidIso(origJoints[sm.lHand]));
    for (uint16_t dIdx : sm.lHandDescendants) {
        if (dIdx >= jointCount) continue;
        const GmIso4 moved = MulIso(handDelta, origJoints[dIdx]);
        if (IsIsoFinite(moved)) {
            outJoints[dIdx] = moved;
        }
    }
}

void ApplyVRPoseToCharVisLocked(void* charVis, const CharVisVRPose& pose, bool hideHead, bool hideTorso) {
    if (!charVis) return;
    RawCharVisSnap snap{};
    if (!SafeReadCharVisSnap(charVis, &snap)) return;

    const CharVisSkelMap* sm = GetOrBuildSkelMapLocked(snap.plugSkel);
    if (!sm) return;

    CharVisSavedPose* sp = FindOrAllocSavedPoseLocked(charVis);
    sp->lastUsedMs = GetTickCount64();

    GmIso4 curJoints[256] = {};
    if (!SafeCopyMemory(curJoints, snap.joints, snap.jointCount * sizeof(GmIso4))) return;

    const bool sentinelMatch =
        (sp->jointCount == snap.jointCount) &&
        (sp->checkJoint >= 0) &&
        (static_cast<uint32_t>(sp->checkJoint) < snap.jointCount) &&
        (std::memcmp(&curJoints[sp->checkJoint], &sp->writtenSentinel, sizeof(GmIso4)) == 0);

    GmIso4 origJoints[256] = {};
    if (sentinelMatch) {
        std::memcpy(origJoints, sp->savedJoints, snap.jointCount * sizeof(GmIso4));
    } else {
        std::memcpy(sp->savedJoints, curJoints, snap.jointCount * sizeof(GmIso4));
        std::memcpy(origJoints, curJoints, snap.jointCount * sizeof(GmIso4));
        sp->jointCount = snap.jointCount;
    }

    GmIso4 outJoints[256] = {};
    std::memcpy(outJoints, origJoints, snap.jointCount * sizeof(GmIso4));

    const Mat3 charWorldR = Mat3FromQuat(snap.bodyQuat);
    const Mat3 charWorldRT = Mat3Transpose(charWorldR);
    auto worldToModelPt = [&](const Vec3& pw) -> Vec3 {
        return MulMat3Vec(charWorldRT, pw - snap.pos);
    };
    auto worldToModelRot = [&](const Mat3& rw) -> Mat3 {
        return MulMat3(charWorldRT, rw);
    };

    const bool useFullBodyRig = pose.hasHmd && sm->hasRestPose && (sm->jointCount == snap.jointCount);
    float diagVrEyeY = snap.eyeHeight;
    if (useFullBodyRig) {
        const Vec3 vrBodyUpW = Normalize(pose.bodyUpW, { 0.0f, 1.0f, 0.0f });
        const Vec3 hmdFwdW{ pose.hmdRotW.m[0][2], pose.hmdRotW.m[1][2], pose.hmdRotW.m[2][2] };
        const Vec3 hmdUpW{  pose.hmdRotW.m[0][1], pose.hmdRotW.m[1][1], pose.hmdRotW.m[2][1] };
        const Vec3 horiz = hmdFwdW - vrBodyUpW * Dot(hmdFwdW, vrBodyUpW);
        const float hLen = std::sqrt(LenSq(horiz));
        Vec3 vrBodyFwdW = pose.bodyDirW;
        if (hLen < 0.25f) {
            const Vec3 fbRawSrc = (Dot(hmdFwdW, vrBodyUpW) > 0.0f) ? (hmdUpW * -1.0f) : hmdUpW;
            const Vec3 fbRaw = fbRawSrc - vrBodyUpW * Dot(fbRawSrc, vrBodyUpW);
            const Vec3 fbDir = Normalize(fbRaw, pose.bodyDirW);
            const Vec3 hDir  = (hLen > 1e-4f) ? (horiz * (1.0f / hLen)) : fbDir;
            const float blend = std::clamp((0.25f - hLen) / 0.20f, 0.0f, 1.0f);
            vrBodyFwdW = Normalize(LerpVec(hDir, fbDir, blend), pose.bodyDirW);
        } else {
            vrBodyFwdW = Normalize(horiz, pose.bodyDirW);
        }
        const Vec3 vrBodyLeftW = Normalize(Cross(vrBodyUpW, vrBodyFwdW), pose.bodyLeftW);
        const Mat3 vrBodyRotW  = Mat3FromColumns(vrBodyLeftW, vrBodyUpW, vrBodyFwdW);

        // Keep 1st-person torso/neck 19 cm behind VR eyes so chest armor stays out of eye view
        const float backOff = hideHead ? 0.19f : 0.11f;
        const float rawVrEyeY = Dot(pose.hmdPosW - snap.pos, vrBodyUpW);
        const Vec3 vrBodyRootW = pose.hmdPosW - vrBodyUpW * rawVrEyeY - vrBodyFwdW * backOff;
        const Vec3 vrBodyRootM = worldToModelPt(vrBodyRootW);
        const Mat3 vrBodyRotM  = worldToModelRot(vrBodyRotW);
        const Vec3 vrBodyUpM   = Normalize(MulMat3Vec(charWorldRT, vrBodyUpW), { 0.0f, 1.0f, 0.0f });
        const Vec3 vrBodyFwdM  = Normalize(MulMat3Vec(charWorldRT, vrBodyFwdW), { 0.0f, 0.0f, 1.0f });

        const float vrEyeY = std::clamp(rawVrEyeY, 0.70f, 2.20f);
        diagVrEyeY = vrEyeY;
        const float upperDeltaY = std::clamp(vrEyeY - sm->restEyeY, -0.40f, 0.25f);

        const Mat3 restToBodyR = MulMat3(vrBodyRotM, Mat3Transpose(sm->restBodyFrame));
        const GmIso4 lowerAlignIso = MakeIso(vrBodyRotM, vrBodyRootM);

        for (uint32_t j = 0; j < snap.jointCount; ++j) {
            if (!sm->isUpperBody[j]) {
                const GmIso4 aligned = MulIso(lowerAlignIso, origJoints[j]);
                if (IsIsoFinite(aligned)) {
                    outJoints[j] = aligned;
                }
            } else {
                const float dy = (static_cast<int>(j) == sm->spine) ? (upperDeltaY * 0.50f) : upperDeltaY;
                const Vec3 relT{
                    sm->restPose[j].tx - sm->restBodyRootXZ.x,
                    sm->restPose[j].ty,
                    sm->restPose[j].tz - sm->restBodyRootXZ.z
                };
                const GmIso4 placed = MakeIso(
                    MulMat3(restToBodyR, Mat3FromIso(sm->restPose[j])),
                    vrBodyRootM + MulMat3Vec(restToBodyR, relT) + vrBodyUpM * dy);
                if (IsIsoFinite(placed)) {
                    outJoints[j] = placed;
                }
            }
        }

        // Preserve animated relaxed limb pose for either arm if that controller is not active
        auto keepAnimatedLimbInVrBody = [&](int armRootIdx, const std::vector<uint16_t>& desc) {
            if (armRootIdx < 0 || static_cast<uint32_t>(armRootIdx) >= snap.jointCount) return;
            const GmIso4 upperAlign = MakeIso(vrBodyRotM, vrBodyRootM + vrBodyUpM * upperDeltaY);
            const GmIso4 mappedRoot = MulIso(upperAlign, origJoints[armRootIdx]);
            if (IsIsoFinite(mappedRoot)) {
                const Vec3 shAnchor{ outJoints[armRootIdx].tx, outJoints[armRootIdx].ty, outJoints[armRootIdx].tz };
                const GmIso4 rooted = MakeIso(Mat3FromIso(mappedRoot), shAnchor);
                const GmIso4 delta  = MulIso(rooted, InverseRigidIso(origJoints[armRootIdx]));
                if (IsIsoFinite(delta)) {
                    outJoints[armRootIdx] = rooted;
                    for (uint16_t j = 0; j < static_cast<uint16_t>(snap.jointCount); ++j) {
                        if (j == static_cast<uint16_t>(armRootIdx)) continue;
                        uint16_t cur = sm->parents[j];
                        for (int hop = 0; hop < 32 && cur < snap.jointCount; ++hop) {
                            if (cur == static_cast<uint16_t>(armRootIdx)) {
                                const GmIso4 moved = MulIso(delta, origJoints[j]);
                                if (IsIsoFinite(moved)) outJoints[j] = moved;
                                break;
                            }
                            if (sm->parents[cur] == cur) break;
                            cur = sm->parents[cur];
                        }
                    }
                    (void)desc;
                }
            }
        };

        if (pose.hasRightHand && sm->hasRestRForeFrame) {
            SolveCoaxialForearmBlasterIK(*sm, origJoints, snap.jointCount,
                                         worldToModelPt(pose.rightPosW),
                                         worldToModelRot(pose.rightRotW),
                                         vrBodyFwdM, vrBodyRotM, outJoints);
        } else {
            keepAnimatedLimbInVrBody(sm->rUpperArm, sm->rHandDescendants);
        }

        if (pose.hasLeftHand && sm->hasRestLFrame) {
            SolveRestPoseLeftArmIK(*sm, origJoints, snap.jointCount,
                                   worldToModelPt(pose.leftPosW),
                                   worldToModelRot(pose.leftRotW),
                                   vrBodyFwdM, vrBodyUpM, vrBodyRotM, outJoints);
        } else {
            keepAnimatedLimbInVrBody(sm->lUpperArm, sm->lHandDescendants);
        }

        if (hideHead && hideTorso) {
            const Vec3 torsoHidePos = vrBodyRootM + vrBodyUpM * (std::max)(0.20f, vrEyeY - 0.42f) - vrBodyFwdM * 0.08f;
            for (uint32_t j = 0; j < snap.jointCount; ++j) {
                if (sm->isRightArm[j] || sm->isLeftArm[j]) continue;
                GmIso4 shrunk = outJoints[j];
                shrunk.xx *= 0.005f; shrunk.xy *= 0.005f; shrunk.xz *= 0.005f;
                shrunk.yx *= 0.005f; shrunk.yy *= 0.005f; shrunk.yz *= 0.005f;
                shrunk.zx *= 0.005f; shrunk.zy *= 0.005f; shrunk.zz *= 0.005f;
                shrunk.tx = torsoHidePos.x;
                shrunk.ty = torsoHidePos.y;
                shrunk.tz = torsoHidePos.z;
                outJoints[j] = shrunk;
            }
        } else if (sm->head >= 0 && static_cast<uint32_t>(sm->head) < snap.jointCount) {
            if (hideHead) {
                if (sm->neck >= 0 && static_cast<uint32_t>(sm->neck) < snap.jointCount) {
                    outJoints[sm->neck].tx -= vrBodyUpM.x * 0.025f + vrBodyFwdM.x * 0.025f;
                    outJoints[sm->neck].ty -= vrBodyUpM.y * 0.025f + vrBodyFwdM.y * 0.025f;
                    outJoints[sm->neck].tz -= vrBodyUpM.z * 0.025f + vrBodyFwdM.z * 0.025f;
                }
                const int refIdx = (sm->neck >= 0 && static_cast<uint32_t>(sm->neck) < snap.jointCount) ? sm->neck : sm->head;
                const Vec3 capPos = Vec3{ outJoints[refIdx].tx, outJoints[refIdx].ty, outJoints[refIdx].tz }
                                    - vrBodyUpM * 0.025f - vrBodyFwdM * 0.025f;
                for (uint16_t hIdx : sm->headDescendants) {
                    if (hIdx >= snap.jointCount) continue;
                    GmIso4 shrunk = outJoints[hIdx];
                    shrunk.xx *= 0.005f; shrunk.xy *= 0.005f; shrunk.xz *= 0.005f;
                    shrunk.yx *= 0.005f; shrunk.yy *= 0.005f; shrunk.yz *= 0.005f;
                    shrunk.zx *= 0.005f; shrunk.zy *= 0.005f; shrunk.zz *= 0.005f;
                    shrunk.tx = capPos.x;
                    shrunk.ty = capPos.y;
                    shrunk.tz = capPos.z;
                    outJoints[hIdx] = shrunk;
                }
            } else {
                const Mat3 headBaseR = sm->hasRestHeadFrame ? sm->restHeadGrip : Mat3FromIso(outJoints[sm->head]);
                const Mat3 targetHeadR = MulMat3(worldToModelRot(pose.hmdRotW), headBaseR);
                const Vec3 headPosM{ outJoints[sm->head].tx, outJoints[sm->head].ty, outJoints[sm->head].tz };
                const GmIso4 newHead = MakeIso(targetHeadR, headPosM);
                if (IsIsoFinite(newHead)) {
                    const GmIso4 headDelta = MulIso(newHead, InverseRigidIso(outJoints[sm->head]));
                    for (uint16_t hIdx : sm->headDescendants) {
                        if (hIdx >= snap.jointCount) continue;
                        const GmIso4 moved = (hIdx == static_cast<uint16_t>(sm->head))
                            ? newHead
                            : MulIso(headDelta, outJoints[hIdx]);
                        if (IsIsoFinite(moved)) {
                            outJoints[hIdx] = moved;
                        }
                    }
                }
            }
        }
    } else {
        // Fallback path when restPose or HMD pose is unavailable (aimYaw/aimPitch are model-local inside bodyQuat)
        const float cy = std::cos(snap.aimYaw);
        const float sy = std::sin(snap.aimYaw);
        const float cp = std::cos(snap.aimPitch);
        const float spitch = std::sin(snap.aimPitch);
        const Vec3 origAimM = Normalize({ cp * sy, -spitch, cp * cy }, { sy, 0.0f, cy });
        Vec3 aimUpRef{ 0.0f, 1.0f, 0.0f };
        if (std::fabs(Dot(aimUpRef, origAimM)) > 0.96f) {
            aimUpRef = Normalize(Cross(origAimM, { cy, 0.0f, -sy }), { 0.0f, 1.0f, 0.0f });
        }
        const Vec3 aimLeftM = Normalize(Cross(aimUpRef, origAimM), { 1.0f, 0.0f, 0.0f });
        const Vec3 aimUpM   = Normalize(Cross(origAimM, aimLeftM), { 0.0f, 1.0f, 0.0f });
        const Mat3 origAimFrameM = Mat3FromColumns(aimLeftM, aimUpM, origAimM);

        if (pose.hasRightHand && sm->rUpperArm >= 0 && sm->rForearm >= 0 && sm->rHand >= 0 &&
            static_cast<uint32_t>(sm->rHand) < snap.jointCount) {
            const Mat3 rGrip = MulMat3(Mat3Transpose(origAimFrameM), Mat3FromIso(origJoints[sm->rHand]));
            const Mat3 targetRHandM = MulMat3(worldToModelRot(pose.rightRotW), rGrip);
            const Vec3 targetRPosM  = worldToModelPt(pose.rightPosW);
            const Vec3 shPosM{ origJoints[sm->rUpperArm].tx, origJoints[sm->rUpperArm].ty, origJoints[sm->rUpperArm].tz };
            SolveTwoBoneArmIK(origJoints, snap.jointCount,
                              sm->rUpperArm, sm->rForearm, sm->rHand,
                              sm->rHandDescendants,
                              targetRPosM, targetRHandM, -1.0f, shPosM,
                              outJoints);
        }
        if (pose.hasLeftHand && sm->lUpperArm >= 0 && sm->lForearm >= 0 && sm->lHand >= 0 &&
            static_cast<uint32_t>(sm->lHand) < snap.jointCount) {
            const Mat3 leftRotM = worldToModelRot(pose.leftRotW);
            const Mat3 lGrip = sm->hasRestLFrame
                ? sm->restLGrip
                : MulMat3(Mat3Transpose(origAimFrameM), Mat3FromIso(origJoints[sm->lHand]));
            const Mat3 targetLHandM = MulMat3(leftRotM, lGrip);
            const Vec3 targetLPosM = worldToModelPt(pose.leftPosW);
            const Vec3 shPosM{ origJoints[sm->lUpperArm].tx, origJoints[sm->lUpperArm].ty, origJoints[sm->lUpperArm].tz };
            SolveTwoBoneArmIK(origJoints, snap.jointCount,
                              sm->lUpperArm, sm->lForearm, sm->lHand,
                              sm->lHandDescendants,
                              targetLPosM, targetLHandM, +1.0f, shPosM,
                              outJoints);
        }
        if (sm->head >= 0 && static_cast<uint32_t>(sm->head) < snap.jointCount) {
            if (hideHead) {
                const int refIdx = (sm->neck >= 0 && static_cast<uint32_t>(sm->neck) < snap.jointCount) ? sm->neck : sm->head;
                const Vec3 capPos{
                    origJoints[refIdx].tx,
                    origJoints[refIdx].ty - 0.015f,
                    origJoints[refIdx].tz - 0.010f
                };
                for (uint16_t hIdx : sm->headDescendants) {
                    if (hIdx >= snap.jointCount) continue;
                    GmIso4 shrunk = origJoints[hIdx];
                    shrunk.xx *= 0.005f; shrunk.xy *= 0.005f; shrunk.xz *= 0.005f;
                    shrunk.yx *= 0.005f; shrunk.yy *= 0.005f; shrunk.yz *= 0.005f;
                    shrunk.zx *= 0.005f; shrunk.zy *= 0.005f; shrunk.zz *= 0.005f;
                    shrunk.tx = capPos.x;
                    shrunk.ty = capPos.y;
                    shrunk.tz = capPos.z;
                    outJoints[hIdx] = shrunk;
                }
            } else if (pose.hasHmd) {
                const Mat3 headBaseR = sm->hasRestHeadFrame ? sm->restHeadGrip : Mat3FromIso(origJoints[sm->head]);
                const Mat3 targetHeadR = MulMat3(worldToModelRot(pose.hmdRotW), headBaseR);
                const Vec3 headPosM{ origJoints[sm->head].tx, origJoints[sm->head].ty, origJoints[sm->head].tz };
                const GmIso4 newHead = MakeIso(targetHeadR, headPosM);
                if (IsIsoFinite(newHead)) {
                    const GmIso4 headDelta = MulIso(newHead, InverseRigidIso(origJoints[sm->head]));
                    for (uint16_t hIdx : sm->headDescendants) {
                        if (hIdx >= snap.jointCount) continue;
                        const GmIso4 moved = (hIdx == static_cast<uint16_t>(sm->head))
                            ? newHead
                            : MulIso(headDelta, origJoints[hIdx]);
                        if (IsIsoFinite(moved)) {
                            outJoints[hIdx] = moved;
                        }
                    }
                }
            }
        }
    }

    int checkIdx = -1;
    if (hideHead && sm->head >= 0 && static_cast<uint32_t>(sm->head) < snap.jointCount) {
        checkIdx = sm->head;
    } else if (pose.hasRightHand && sm->rHand >= 0 && static_cast<uint32_t>(sm->rHand) < snap.jointCount) {
        checkIdx = sm->rHand;
    } else if (pose.hasLeftHand && sm->lHand >= 0 && static_cast<uint32_t>(sm->lHand) < snap.jointCount) {
        checkIdx = sm->lHand;
    } else if (pose.hasHmd && sm->head >= 0 && static_cast<uint32_t>(sm->head) < snap.jointCount) {
        checkIdx = sm->head;
    }

    if (checkIdx >= 0 && SafeCopyMemory(snap.joints, outJoints, snap.jointCount * sizeof(GmIso4))) {
        sp->checkJoint = checkIdx;
        sp->writtenSentinel = outJoints[checkIdx];
        if (!g_loggedSmBodyIkActive.exchange(true, std::memory_order_relaxed)) {
            LOG("ShootMania VR 3D body & weapon IK active on CSceneCharVis=%p (joints=%u, eyeH=%.3f, vrEyeY=%.3f, hideHead=%d, hideTorso=%d, fullRig=%d)",
                charVis, snap.jointCount, snap.eyeHeight, diagVrEyeY, hideHead ? 1 : 0, hideTorso ? 1 : 0, useFullBodyRig ? 1 : 0);
        }
    }
}

bool SafeReadShootManiaHudSnapshot(void* pg, void* smPlayer,
                                    uint32_t activeMenus, uint32_t inGameMenuFlags,
                                    uintptr_t exeBase, uintptr_t exeSize,
                                    bool hasCharVis,
                                    ShootManiaHudData* out,
                                    uint32_t* outRawAmmoChangeTime) {
    if (outRawAmmoChangeTime) *outRawAmmoChangeTime = 0xFFFFFFFFu;
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));
    out->staminaMax = 10000;
    out->staminaRatio = 1.0f;
    out->curAmmoUnit = 1000;
    out->startTimeMs = -1;
    out->endTimeMs = -1;

    if (!IsCanonAddr(pg) || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;

    __try {
        const char* pgB = static_cast<const char*>(pg);
        out->arenaNowMs = *reinterpret_cast<const int32_t*>(exeBase + RVA_ArenaNow);

        uint32_t playersCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_PLAYERS_CNT);
        out->playerCount = (playersCnt <= 256u) ? static_cast<int32_t>(playersCnt) : 0;
        out->inGameMenuFlags = inGameMenuFlags;

        bool hasUiConfig = false;
        uint32_t uiCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_UICONFIGS_CNT);
        void* const* uiArr = *reinterpret_cast<void* const* const*>(pgB + OFF_PG_UICONFIGS_PTR);
        void* uiDef = *reinterpret_cast<void* const*>(pgB + OFF_PG_UICONFIG_DEF);
        void* uiCfg = nullptr;
        if (uiCnt >= 1u && IsCanonAddr(uiArr) && HasExeVtable(uiArr[0], exeBase, exeEnd)) {
            uiCfg = uiArr[0];
        } else if (HasExeVtable(uiDef, exeBase, exeEnd)) {
            uiCfg = uiDef;
        }
        if (HasExeVtable(uiCfg, exeBase, exeEnd)) {
            const char* uiB = static_cast<const char*>(uiCfg);
            out->uiSequence = *reinterpret_cast<const int32_t*>(uiB + OFF_UICFG_SEQUENCE);
            out->scoreTableVis = *reinterpret_cast<const int32_t*>(uiB + OFF_UICFG_SCORETABLE_VIS);
            hasUiConfig = true;
        }

        void* arena = *reinterpret_cast<void* const*>(pgB + OFF_SMCLIENT_ARENA);
        void* arenaRes = nullptr;
        void* arenaPhy = nullptr;
        int32_t rulesStartTime = -1;
        int32_t rulesEndTime = -1;
        int32_t rulesCutOffTime = -1;
        if (HasExeVtable(arena, exeBase, exeEnd)) {
            const char* aB = static_cast<const char*>(arena);
            arenaRes = *reinterpret_cast<void* const*>(aB + OFF_SMARENA_RESOURCES);
            arenaPhy = *reinterpret_cast<void* const*>(aB + OFF_SMARENA_PHYSICS);
            void* rules = *reinterpret_cast<void* const*>(aB + OFF_SMARENA_RULES);
            if (HasExeVtable(rules, exeBase, exeEnd)) {
                const char* rB = static_cast<const char*>(rules);
                rulesStartTime  = *reinterpret_cast<const int32_t*>(rB + OFF_SMRULES_START_TIME);
                rulesEndTime    = *reinterpret_cast<const int32_t*>(rB + OFF_SMRULES_END_TIME);
                rulesCutOffTime = *reinterpret_cast<const int32_t*>(rB + OFF_SMRULES_CUTOFF_TIME);
            }
        }

        if (IsCanonAddr(smPlayer)) {
            const char* plB = static_cast<const char*>(smPlayer);
            const int32_t plStart = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_START_TIME);
            const int32_t plEnd   = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_END_TIME);
            out->clan = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_CLAN);

            const int32_t targetEnd = (rulesCutOffTime > out->arenaNowMs) ? rulesCutOffTime
                                    : ((rulesEndTime > out->arenaNowMs) ? rulesEndTime
                                    : ((plEnd > out->arenaNowMs) ? plEnd : -1));
            out->startTimeMs = (rulesStartTime >= 0) ? rulesStartTime : plStart;
            out->endTimeMs   = (targetEnd > 0) ? targetEnd : ((rulesEndTime > 0) ? rulesEndTime : plEnd);
            if (targetEnd > out->arenaNowMs && out->arenaNowMs > 0) {
                out->isCountdown = true;
                out->remainingMs = targetEnd - out->arenaNowMs;
            } else {
                const int32_t effStart = out->startTimeMs;
                if (effStart >= 0 && out->arenaNowMs >= effStart) {
                    out->isCountdown = false;
                    out->remainingMs = out->arenaNowMs - effStart;
                }
            }

            // Armor & Shield
            const uint32_t vFlag = *reinterpret_cast<const uint32_t*>(plB + OFF_SMPL_VEHICLE_FLAG);
            int32_t armor = 0;
            int32_t armorMax = 0;
            if (vFlag == 0x0FF00000u) {
                armor    = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ARMOR);
                armorMax = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ARMOR_MAX);
            } else {
                void* extArmor = *reinterpret_cast<void* const*>(plB + OFF_SMPL_VEHICLE_ARMOR_PTR);
                if (IsCanonAddr(extArmor)) {
                    armor    = reinterpret_cast<const int32_t*>(extArmor)[0];
                    armorMax = reinterpret_cast<const int32_t*>(extArmor)[1];
                }
            }
            if (armor < 0 || armor > 100000) armor = 0;
            if (armorMax < 0 || armorMax > 100000) armorMax = armor;
            if (armorMax < armor) armorMax = armor;
            out->armor = armor;
            out->armorMax = armorMax;
            out->hasShield = (*reinterpret_cast<const int32_t*>(plB + OFF_SMPL_HAS_SHIELD)) != 0;

            // Energy & Stamina
            out->energy = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ENERGY);
            out->energyLevel = static_cast<float>(*reinterpret_cast<const uint8_t*>(plB + OFF_SMPL_ENERGY_LEVEL_U8)) / 255.0f;

            void* charPhy = *reinterpret_cast<void* const*>(plB + OFF_SMPL_CHAR_PHY);
            if (IsCanonAddr(charPhy)) {
                const char* cpB = static_cast<const char*>(charPhy);
                out->stamina = static_cast<int32_t>(*reinterpret_cast<const uint16_t*>(cpB + OFF_CHARPHY_STAMINA_U16));
                float stMul = *reinterpret_cast<const float*>(plB + OFF_SMPL_STAMINA_MAX_MUL);
                if (!(stMul >= 0.05f && stMul <= 20.0f)) stMul = 1.0f;

                uint16_t baseStMax = 10000u;
                const uint8_t modelIdx = *reinterpret_cast<const uint8_t*>(cpB + OFF_CHARPHY_MODEL_IDX_U8);
                if (IsCanonAddr(arenaPhy) && modelIdx < 16u) {
                    void* p20 = *reinterpret_cast<void* const*>(static_cast<const char*>(arenaPhy) + 0x20);
                    if (IsCanonAddr(p20)) {
                        void* p30 = *reinterpret_cast<void* const*>(static_cast<const char*>(p20) + 0x30);
                        if (IsCanonAddr(p30)) {
                            void* const* models = *reinterpret_cast<void* const* const*>(static_cast<const char*>(p30) + 0x40);
                            if (IsCanonAddr(models) && IsCanonAddr(models[modelIdx])) {
                                void* modelObj = *reinterpret_cast<void* const*>(static_cast<const char*>(models[modelIdx]) + 0x350);
                                if (IsCanonAddr(modelObj)) {
                                    uint16_t bm = *reinterpret_cast<const uint16_t*>(static_cast<const char*>(modelObj) + 0xB58);
                                    if (bm >= 100u && bm <= 60000u) baseStMax = bm;
                                }
                            }
                        }
                    }
                }
                const int32_t sMax = static_cast<int32_t>(static_cast<float>(baseStMax) * stMul);
                out->staminaMax = (sMax >= 1) ? sMax : 1;
                float sRat = static_cast<float>(out->stamina) / static_cast<float>(out->staminaMax);
                if (sRat < 0.0f) sRat = 0.0f;
                if (sRat > 1.0f) sRat = 1.0f;
                out->staminaRatio = sRat;
                out->isSpawned = hasCharVis || (out->armor > 0);
            }

            // Weapon & Ammo
            out->curWeapon = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_CUR_WEAPON);
            const uint16_t slotA = *reinterpret_cast<const uint16_t*>(plB + OFF_SMPL_ACTION_SLOT_A);
            const uint16_t slotB = *reinterpret_cast<const uint16_t*>(plB + OFF_SMPL_ACTION_SLOT_B);
            if (slotA != 0xFFFFu && slotB != 0xFFFFu) {
                out->isActionWeapon = true;
                out->curAmmo     = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ACTION_AMMO);
                out->curAmmoMax  = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ACTION_AMMO_MAX);
                out->curAmmoUnit = *reinterpret_cast<const int32_t*>(plB + OFF_SMPL_ACTION_AMMO_UNIT);
            } else if (out->curWeapon >= 1 && out->curWeapon <= 9) {
                const char* ammoSt = plB + OFF_SMPL_AMMO_STATE;
                const uint32_t wIdx = static_cast<uint32_t>(out->curWeapon - 1);
                const uint16_t baseAmmo   = *reinterpret_cast<const uint16_t*>(ammoSt + 0x40 + wIdx * 2u);
                const uint32_t changeTime = *reinterpret_cast<const uint32_t*>(ammoSt + 0x60 + wIdx * 4u);
                const uint16_t maxOv      = *reinterpret_cast<const uint16_t*>(ammoSt + 0xA0 + wIdx * 2u);
                if (outRawAmmoChangeTime) *outRawAmmoChangeTime = changeTime;

                if (IsCanonAddr(arenaRes)) {
                    const char* arB = static_cast<const char*>(arenaRes);
                    const uint8_t* wpnSlotMap = reinterpret_cast<const uint8_t*>(arB + OFF_SMARES_WPNMAP);
                    const uint8_t slot = wpnSlotMap[wIdx];
                    void* const* wpnDescArr = *reinterpret_cast<void* const* const*>(arB + OFF_SMARES_WPNDESC_PTR);
                    const uint32_t wpnDescCnt = *reinterpret_cast<const uint32_t*>(arB + OFF_SMARES_WPNDESC_CNT);
                    if (IsCanonAddr(wpnDescArr) && wpnDescCnt < 64u && slot < wpnDescCnt && IsCanonAddr(wpnDescArr[slot])) {
                        const char* wdB = static_cast<const char*>(wpnDescArr[slot]);
                        out->curAmmoUnit = *reinterpret_cast<const int32_t*>(wdB + OFF_SMWPNDESC_AMMO_UNIT);
                        out->curAmmoMax  = (maxOv != 0xFFFFu)
                            ? static_cast<int32_t>(maxOv)
                            : static_cast<int32_t>(*reinterpret_cast<const uint16_t*>(wdB + OFF_SMWPNDESC_AMMO_MAX));
                    }
                }
                if (out->curAmmoUnit <= 0 || out->curAmmoUnit > 100000) out->curAmmoUnit = 1000;
                if (out->curAmmoMax <= 0 || out->curAmmoMax > 100000) {
                    out->curAmmoMax = (out->curWeapon == SM_WPN_LASER) ? 1000
                                    : (out->curWeapon == SM_WPN_NUCLEUS ? 2000
                                    : (out->curWeapon == SM_WPN_ARROW ? 3000 : 4000));
                }

                const uint32_t onlyActive = *reinterpret_cast<const uint32_t*>(ammoSt + 0xD0);
                const int32_t  activeWpn  = *reinterpret_cast<const int32_t*>(ammoSt + 0xC0);
                if (changeTime == 0xFFFFFFFFu) {
                    out->curAmmo = 0;
                } else if (onlyActive != 0u && out->curWeapon != activeWpn) {
                    out->curAmmo = static_cast<int32_t>(baseAmmo);
                } else {
                    const uint32_t nowU = static_cast<uint32_t>(out->arenaNowMs);
                    const int32_t diffS = static_cast<int32_t>(nowU - changeTime);
                    const uint32_t dtMs = (diffS > 0 && diffS < 600000) ? static_cast<uint32_t>(diffS) : 0u;
                    const uint16_t gainU16 = *reinterpret_cast<const uint16_t*>(plB + OFF_SMPL_AMMO_GAIN_U16);
                    float speedMul = *reinterpret_cast<const float*>(plB + OFF_SMPL_AMMO_SPEED_MUL);
                    if (!(speedMul >= 0.0f && speedMul <= 50.0f)) speedMul = 1.0f;
                    const uint32_t rate = static_cast<uint32_t>(static_cast<uint16_t>(static_cast<int32_t>(static_cast<float>(gainU16) * speedMul)));
                    const uint64_t regen = (static_cast<uint64_t>(rate) * static_cast<uint64_t>(dtMs)) / 1000ULL;
                    const uint64_t total = static_cast<uint64_t>(baseAmmo) + regen;
                    const uint64_t maxU  = static_cast<uint64_t>(out->curAmmoMax);
                    out->curAmmo = static_cast<int32_t>(total < maxU ? total : maxU);
                }
            }

            if (out->curAmmoUnit <= 0) out->curAmmoUnit = 1000;
            if (out->curAmmoMax < 0) out->curAmmoMax = 0;
            if (out->curAmmo < 0) out->curAmmo = 0;
            if (out->curAmmo > out->curAmmoMax && out->curAmmoMax > 0) out->curAmmo = out->curAmmoMax;
            out->ammoShots    = out->curAmmo / out->curAmmoUnit;
            out->ammoMaxShots = out->curAmmoMax / out->curAmmoUnit;
            if (out->curAmmoMax > 0 && out->curAmmo >= out->curAmmoMax) {
                out->ammoChargeFrac = 1.0f;
            } else {
                out->ammoChargeFrac = static_cast<float>(out->curAmmo % out->curAmmoUnit) / static_cast<float>(out->curAmmoUnit);
            }

            // Scoreboard metrics
            void* score = *reinterpret_cast<void* const*>(plB + OFF_SMPL_SCORE);
            if (HasExeVtable(score, exeBase, exeEnd)) {
                const char* scB = static_cast<const char*>(score);
                out->points          = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_POINTS);
                out->roundPoints     = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_ROUND_POINTS);
                out->eliminations    = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_ELIMS);
                out->deaths          = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_DEATHS);
                out->damageInflicted = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_DMG_INFLICTED);
                out->damageTaken     = *reinterpret_cast<const int32_t*>(scB + OFF_SMSCORE_DMG_TAKEN);
            }
        }

        out->isCleanCombat = out->isSpawned &&
                             (activeMenus == 0u) &&
                             (inGameMenuFlags == 0u) &&
                             (!hasUiConfig || (out->uiSequence == 1 && out->scoreTableVis != 4));
        out->valid = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool RefreshShootManiaHudAndEvents(ShootManiaHudData* outData) {
    if (outData) *outData = {};
    void* app = g_app.load(std::memory_order_relaxed);
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    if (!app || exeBase == 0 || exeSize == 0) {
        return false;
    }

    const uint64_t nowMs = GetTickCount64();
    bool hasCharVis = false;
    {
        std::lock_guard<std::mutex> smLock(g_smMutex);
        hasCharVis = g_smHasCharVis && g_smLastCharVisMs != 0 && (nowMs - g_smLastCharVisMs) < 500ULL;
    }

    {
        std::lock_guard<std::mutex> hLock(g_smHudMutex);
        if (g_smTracker.lastPollMs != 0 && (nowMs - g_smTracker.lastPollMs) < 4ULL) {
            if (outData) *outData = g_smTracker.cachedHud;
            return g_smTracker.cachedHud.valid;
        }
    }

    void* pg = nullptr;
    void* rootMap = nullptr;
    void* player = nullptr;
    uint32_t activeMenus = 0;
    uint32_t inGameMenuFlags = 0;
    if (!SafeReadRaceHudPtrs(app, exeBase, exeSize, &pg, &rootMap, &player, &activeMenus, &inGameMenuFlags) ||
        !pg || !SafeObjectHasClassId(pg, CLSID_CSmArenaClient, exeBase, exeSize)) {
        std::lock_guard<std::mutex> hLock(g_smHudMutex);
        g_smTracker.prevPlayer = nullptr;
        g_smTracker.prevSpawned = false;
        g_smTracker.cachedHud = {};
        g_smTracker.lastPollMs = nowMs;
        return false;
    }

    void* smPlayer = (player && SafeObjectHasClassId(player, CLSID_CSmPlayer, exeBase, exeSize))
        ? player : nullptr;

    ShootManiaHudData cur{};
    uint32_t rawChangeTime = 0xFFFFFFFFu;
    if (!SafeReadShootManiaHudSnapshot(pg, smPlayer, activeMenus, inGameMenuFlags,
                                       exeBase, exeSize, hasCharVis, &cur, &rawChangeTime)) {
        std::lock_guard<std::mutex> hLock(g_smHudMutex);
        g_smTracker.cachedHud = {};
        g_smTracker.lastPollMs = nowMs;
        return false;
    }

    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId() && (GetAsyncKeyState(VK_TAB) & 0x8000) != 0) {
        cur.tabScoreboardHeld = true;
        cur.isCleanCombat = false;
    }

    std::lock_guard<std::mutex> hLock(g_smHudMutex);
    const bool samePlayer = (smPlayer != nullptr && smPlayer == g_smTracker.prevPlayer);
    if (samePlayer && g_smTracker.prevSpawned && cur.isSpawned) {
        // Shot fired detection: discrete ammo drop in active weapon
        if (cur.curWeapon == g_smTracker.prevWeapon &&
            cur.isActionWeapon == g_smTracker.prevActionWeapon) {
            const int32_t minDrop = (std::max)(cur.curAmmoUnit / 2, 100);
            const bool changeDrop = (rawChangeTime != g_smTracker.prevChangeTime &&
                                     rawChangeTime != 0xFFFFFFFFu &&
                                     (cur.curAmmo + 50) < g_smTracker.prevCurAmmo);
            const bool directDrop = ((cur.curAmmo + minDrop) <= g_smTracker.prevCurAmmo);
            if ((changeDrop || directDrop) && (nowMs - g_smTracker.lastShotMs) >= 55ULL) {
                ++g_smTracker.shotEventSeq;
                g_smTracker.lastShotMs = nowMs;
                g_smTracker.lastShotWeapon = cur.curWeapon;
            }
        }

        // Armor damage / Hit taken detection + 3D attacker / knockback direction
        if ((cur.armor < g_smTracker.prevArmor && cur.armor >= 0) ||
            (cur.damageTaken > g_smTracker.prevDmgTaken)) {
            const int32_t dArmor = (cur.armor < g_smTracker.prevArmor) ? (g_smTracker.prevArmor - cur.armor) : 0;
            const int32_t dDmg   = (cur.damageTaken > g_smTracker.prevDmgTaken) ? (cur.damageTaken - g_smTracker.prevDmgTaken) : 0;
            ++g_smTracker.hitTakenEventSeq;
            g_smTracker.lastHitTakenMs = nowMs;
            g_smTracker.lastDamageTakenDelta = (std::max)(dArmor, dDmg);

            bool hasDir = false;
            float bestDir[3] = { 0.0f, 0.0f, 0.0f };
            float myPos[3] = {};
            bool haveMyPos = false;
            {
                std::lock_guard<std::mutex> smL(g_smMutex);
                if (g_smHasCharVis && g_smLastCharVisMs != 0 && (nowMs - g_smLastCharVisMs) < 500ULL) {
                    myPos[0] = g_smLastCharPos[0];
                    myPos[1] = g_smLastCharPos[1] + 1.1f;
                    myPos[2] = g_smLastCharPos[2];
                    haveMyPos = true;
                }
            }
            {
                std::lock_guard<std::mutex> dl(g_smDirMutex);
                if (haveMyPos && g_smEnemyCount > 0) {
                    float bestScore = 0.84f;
                    for (int ei = 0; ei < g_smEnemyCount; ++ei) {
                        const SmEnemySnap& e = g_smEnemies[ei];
                        const float dx = myPos[0] - e.pos[0];
                        const float dy = myPos[1] - (e.pos[1] + 1.1f);
                        const float dz = myPos[2] - e.pos[2];
                        const float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < 1.0f || d2 > 260.0f * 260.0f) continue;
                        const float invD = 1.0f / std::sqrt(d2);
                        const float cp = std::cos(e.aimPitch);
                        const float aimX = std::sin(e.aimYaw) * cp;
                        const float aimY = std::sin(e.aimPitch);
                        const float aimZ = std::cos(e.aimYaw) * cp;
                        const float align = (dx * aimX + dy * aimY + dz * aimZ) * invD;
                        if (align > bestScore) {
                            bestScore = align;
                            bestDir[0] = -dx * invD;
                            bestDir[1] = -dy * invD;
                            bestDir[2] = -dz * invD;
                            hasDir = true;
                        }
                    }
                }
                if (!hasDir && g_smHasLocalVel) {
                    const float dvx = g_smLocalVelXZ[0] - g_smLocalPrevVelXZ[0];
                    const float dvz = g_smLocalVelXZ[1] - g_smLocalPrevVelXZ[1];
                    const float dvLen = std::sqrt(dvx * dvx + dvz * dvz);
                    if (dvLen > 1.8f) {
                        bestDir[0] = -dvx / dvLen;
                        bestDir[1] = 0.0f;
                        bestDir[2] = -dvz / dvLen;
                        hasDir = true;
                    }
                }
            }
            g_smTracker.lastHitHasDir = hasDir;
            g_smTracker.lastHitWorldDir[0] = bestDir[0];
            g_smTracker.lastHitWorldDir[1] = bestDir[1];
            g_smTracker.lastHitWorldDir[2] = bestDir[2];
        }

        // Hit inflicted & Elimination detection
        if (cur.damageInflicted > g_smTracker.prevDmgInflicted) {
            ++g_smTracker.hitInflictedEventSeq;
            g_smTracker.lastHitInflictedMs = nowMs;
        }
        if (cur.eliminations > g_smTracker.prevElims) {
            ++g_smTracker.elimEventSeq;
            g_smTracker.lastElimMs = nowMs;
        }

        // Stamina / Jetpack thruster active window
        if ((cur.stamina + 15) < g_smTracker.prevStamina) {
            g_smTracker.staminaDrainUntilMs = nowMs + 110ULL;
        }
    } else {
        g_smTracker.staminaDrainUntilMs = 0;
        g_smTracker.lastHitHasDir = false;
    }

    cur.isUsingStamina       = cur.isSpawned && (nowMs < g_smTracker.staminaDrainUntilMs);
    cur.lastShotMs           = g_smTracker.lastShotMs;
    cur.lastShotWeapon       = g_smTracker.lastShotWeapon;
    cur.shotEventSeq         = g_smTracker.shotEventSeq;
    cur.lastHitTakenMs       = g_smTracker.lastHitTakenMs;
    cur.lastDamageTakenDelta = g_smTracker.lastDamageTakenDelta;
    cur.hitTakenEventSeq     = g_smTracker.hitTakenEventSeq;
    cur.lastHitInflictedMs   = g_smTracker.lastHitInflictedMs;
    cur.hitInflictedEventSeq = g_smTracker.hitInflictedEventSeq;
    cur.lastElimMs           = g_smTracker.lastElimMs;
    cur.elimEventSeq         = g_smTracker.elimEventSeq;
    cur.lastHitHasDir        = g_smTracker.lastHitHasDir;
    cur.lastHitWorldDir[0]   = g_smTracker.lastHitWorldDir[0];
    cur.lastHitWorldDir[1]   = g_smTracker.lastHitWorldDir[1];
    cur.lastHitWorldDir[2]   = g_smTracker.lastHitWorldDir[2];
    {
        std::lock_guard<std::mutex> dl(g_smDirMutex);
        cur.camFwdW[0]  = g_smLiveCamFwdW[0];
        cur.camFwdW[1]  = g_smLiveCamFwdW[1];
        cur.camFwdW[2]  = g_smLiveCamFwdW[2];
        cur.camLeftW[0] = g_smLiveCamLeftW[0];
        cur.camLeftW[1] = g_smLiveCamLeftW[1];
        cur.camLeftW[2] = g_smLiveCamLeftW[2];
    }

    g_smTracker.prevPlayer       = smPlayer;
    g_smTracker.prevWeapon       = cur.curWeapon;
    g_smTracker.prevActionWeapon = cur.isActionWeapon;
    g_smTracker.prevSpawned      = cur.isSpawned;
    g_smTracker.prevCurAmmo      = cur.curAmmo;
    g_smTracker.prevChangeTime   = rawChangeTime;
    g_smTracker.prevArmor        = cur.armor;
    g_smTracker.prevStamina      = cur.stamina;
    g_smTracker.prevDmgTaken     = cur.damageTaken;
    g_smTracker.prevDmgInflicted = cur.damageInflicted;
    g_smTracker.prevElims        = cur.eliminations;
    g_smTracker.lastPollMs       = nowMs;
    g_smTracker.cachedHud        = cur;

    if (outData) *outData = cur;
    return cur.valid;
}

void StepSmRecoilSpring(bool enabled, float strength, int32_t weaponId, uint32_t shotSeq,
                        float& outBackM, float& outPitchRad, float& outRollRad) {
    outBackM = 0.0f;
    outPitchRad = 0.0f;
    outRollRad = 0.0f;

    static const LONGLONG kQpcFreq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER qpcNow{};
    QueryPerformanceCounter(&qpcNow);

    constexpr float kDeg2Rad = 0.0174532925f;
    std::lock_guard<std::mutex> hLock(g_smHudMutex);
    float dt = 0.011f;
    if (g_smRecoilSpring.lastQpc != 0 && kQpcFreq > 0) {
        dt = static_cast<float>(static_cast<double>(qpcNow.QuadPart - g_smRecoilSpring.lastQpc) /
                                static_cast<double>(kQpcFreq));
        dt = std::clamp(dt, 0.0f, 0.05f);
    }
    g_smRecoilSpring.lastQpc = qpcNow.QuadPart;

    if (!enabled || strength <= 0.01f) {
        g_smRecoilSpring.backM = 0.0f;
        g_smRecoilSpring.pitchRad = 0.0f;
        g_smRecoilSpring.rollRad = 0.0f;
        g_smRecoilSpring.appliedShotSeq = shotSeq;
        return;
    }

    if (shotSeq != g_smRecoilSpring.appliedShotSeq) {
        g_smRecoilSpring.appliedShotSeq = shotSeq;
        g_smRecoilSpring.rollSign = -g_smRecoilSpring.rollSign;
        const float str = std::clamp(strength, 0.0f, 1.50f);
        const float sgn = static_cast<float>(g_smRecoilSpring.rollSign);

        float addBack = 0.044f, addPitchDeg = 10.0f, addRollDeg = 2.0f, decay = 12.5f;
        switch (weaponId) {
            case SM_WPN_LASER:
                addBack = 0.055f; addPitchDeg = 14.0f; addRollDeg = 2.2f; decay = 11.0f;
                break;
            case SM_WPN_ROCKET:
                addBack = 0.042f; addPitchDeg = 9.5f;  addRollDeg = 1.6f; decay = 14.0f;
                break;
            case SM_WPN_NUCLEUS:
                addBack = 0.050f; addPitchDeg = 11.5f; addRollDeg = 3.0f; decay = 9.5f;
                break;
            case SM_WPN_ARROW:
                addBack = 0.028f; addPitchDeg = 5.5f;  addRollDeg = 1.0f; decay = 18.0f;
                break;
            default:
                break;
        }
        g_smRecoilSpring.backM    = std::clamp(g_smRecoilSpring.backM + addBack * str, 0.0f, 0.085f);
        g_smRecoilSpring.pitchRad = std::clamp(g_smRecoilSpring.pitchRad + (addPitchDeg * kDeg2Rad) * str, 0.0f, 22.0f * kDeg2Rad);
        g_smRecoilSpring.rollRad  = std::clamp(g_smRecoilSpring.rollRad + (addRollDeg * kDeg2Rad) * sgn * str, -8.0f * kDeg2Rad, 8.0f * kDeg2Rad);
        g_smRecoilSpring.decayRate = decay;
    }

    if (dt > 0.0f) {
        const float damp = std::exp(-g_smRecoilSpring.decayRate * dt);
        g_smRecoilSpring.backM    *= damp;
        g_smRecoilSpring.pitchRad *= damp;
        g_smRecoilSpring.rollRad  *= damp;
    }
    if (g_smRecoilSpring.backM < 1e-4f) g_smRecoilSpring.backM = 0.0f;
    if (std::fabs(g_smRecoilSpring.pitchRad) < 1e-4f) g_smRecoilSpring.pitchRad = 0.0f;
    if (std::fabs(g_smRecoilSpring.rollRad) < 1e-4f) g_smRecoilSpring.rollRad = 0.0f;

    outBackM    = g_smRecoilSpring.backM;
    outPitchRad = g_smRecoilSpring.pitchRad;
    outRollRad  = g_smRecoilSpring.rollRad;
}

void __fastcall Hooked_CharVisPostCamVis(void* mgr, void* arg2, void* hiddenIds, void* arg4) {
    if (GameHooks::IsInShootMania() && OpenXRManager::Get().IsStereoOverrideActive()) {
        VRConfig cfgCopy;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            cfgCopy = GetVRConfig();
        }
        float recoilBackM = 0.0f, recoilPitchRad = 0.0f, recoilRollRad = 0.0f;
        if (cfgCopy.smShowOriginalBody) {
            ShootManiaHudData smHudNow{};
            RefreshShootManiaHudAndEvents(&smHudNow);
            StepSmRecoilSpring(cfgCopy.smEnableWeaponRecoil, cfgCopy.smRecoilStrength,
                               smHudNow.lastShotWeapon, smHudNow.shotEventSeq,
                               recoilBackM, recoilPitchRad, recoilRollRad);
        }
        OpenXRManager::ShootManiaBodyPoses bodyPoses{};
        const bool hasBodyPoses = OpenXRManager::Get().GetShootManiaBodyPoses(bodyPoses);
        OpenXRManager::ShootManiaVRInput smVr{};
        if (!hasBodyPoses) {
            OpenXRManager::Get().GetShootManiaVRInput(smVr);
        }
        const float turnPeekYaw = OpenXRManager::Get().PeekShootManiaTurnDelta();

        std::lock_guard<std::mutex> lock(g_smMutex);
        void* localCharVis = g_smLocalCharVis;
        const ULONGLONG nowMs = GetTickCount64();
        const bool cvFresh = g_smHasCharVis && localCharVis &&
                             g_smLastCharVisMs != 0 && (nowMs - g_smLastCharVisMs) < 500;
        const void* cvListPtr = nullptr;
        uint32_t cvListCnt = 0;
        if (cvFresh && SafeCharVisArrayContains(mgr, localCharVis, &cvListPtr, &cvListCnt)) {
            if (cvListPtr && cvListCnt > 1) {
                SmEnemySnap tmpEnemies[24] = {};
                const int eCnt = SafeSnapshotOtherCharVis(cvListPtr, cvListCnt, localCharVis, tmpEnemies, 24);
                std::lock_guard<std::mutex> dl(g_smDirMutex);
                std::memcpy(g_smEnemies, tmpEnemies, sizeof(SmEnemySnap) * size_t(eCnt));
                g_smEnemyCount = eCnt;
                if (g_smLocalPosMs != 0 && nowMs > g_smLocalPosMs && (nowMs - g_smLocalPosMs) < 250ULL) {
                    const float dt = static_cast<float>(nowMs - g_smLocalPosMs) * 0.001f;
                    g_smLocalPrevVelXZ[0] = g_smLocalVelXZ[0];
                    g_smLocalPrevVelXZ[1] = g_smLocalVelXZ[1];
                    g_smLocalVelXZ[0] = (g_smLastCharPos[0] - g_smLocalPrevPos[0]) / dt;
                    g_smLocalVelXZ[1] = (g_smLastCharPos[2] - g_smLocalPrevPos[2]) / dt;
                    g_smHasLocalVel = true;
                } else if (g_smLocalPosMs == 0 || (nowMs - g_smLocalPosMs) >= 250ULL) {
                    g_smHasLocalVel = false;
                }
                g_smLocalPrevPos[0] = g_smLastCharPos[0];
                g_smLocalPrevPos[1] = g_smLastCharPos[1];
                g_smLocalPrevPos[2] = g_smLastCharPos[2];
                g_smLocalPosMs = nowMs;
            }
            if (!cfgCopy.smShowOriginalBody) {
                RestoreSavedCharVisPoseLocked(localCharVis);
            } else {
                RawCharVisSnap snap{};
                if (SafeReadCharVisSnap(localCharVis, &snap)) {
                    const Mat3 bodyR = Mat3FromQuat(snap.bodyQuat);
                    const float baseYaw = WrapAnglePi((g_smPlayspaceInited ? g_smPlayspaceYaw : snap.aimYaw) + turnPeekYaw);
                    const float cy = std::cos(baseYaw);
                    const float sy = std::sin(baseYaw);
                    const Mat3 localYawR{ {
                        {  cy, 0.0f, sy },
                        { 0.0f, 1.0f, 0.0f },
                        { -sy, 0.0f, cy }
                    } };
                    const Mat3 anchorR = MulMat3(bodyR, localYawR);
                    const Vec3 anchorLeft = Normalize({ anchorR.m[0][0], anchorR.m[1][0], anchorR.m[2][0] }, { cy, 0.0f, -sy });
                    const Vec3 anchorUp   = Normalize({ anchorR.m[0][1], anchorR.m[1][1], anchorR.m[2][1] }, { 0.0f, 1.0f, 0.0f });
                    const Vec3 anchorDir  = Normalize({ anchorR.m[0][2], anchorR.m[1][2], anchorR.m[2][2] }, { sy, 0.0f, cy });
                    const Vec3 eyeOffW = MulMat3Vec(bodyR, { 0.0f, snap.eyeHeight, 0.0f });
                    const Vec3 seatPos = snap.pos + eyeOffW +
                        (anchorLeft * (-cfgCopy.offsetX)) +
                        (anchorUp * cfgCopy.offsetY) +
                        (anchorDir * cfgCopy.offsetZ);
                    const float effScale = std::clamp(g_smLastEffScale, 0.2f, 3.0f);

                    CharVisVRPose vrPose{};
                    vrPose.bodyLeftW = anchorLeft;
                    vrPose.bodyUpW   = anchorUp;
                    vrPose.bodyDirW  = anchorDir;
                    vrPose.aimMode   = cfgCopy.smAimMode;

                    if (hasBodyPoses) {
                        const Vec3 recenterPosV{
                            bodyPoses.recenterPosLocal.x,
                            bodyPoses.recenterPosLocal.y,
                            bodyPoses.recenterPosLocal.z
                        };
                        if (bodyPoses.hasHmd) {
                            vrPose.hasHmd = true;
                            ConvertXrPoseToGameWorld(bodyPoses.hmdPoseLocal, recenterPosV, bodyPoses.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.hmdPosW, vrPose.hmdRotW);
                        }
                        if (bodyPoses.hasRightHand) {
                            vrPose.hasRightHand = true;
                            ConvertXrPoseToGameWorld(bodyPoses.rightAimPoseLocal, recenterPosV, bodyPoses.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.rightPosW, vrPose.rightRotW);
                        }
                        if (bodyPoses.hasLeftHand) {
                            vrPose.hasLeftHand = true;
                            ConvertXrPoseToGameWorld(bodyPoses.leftAimPoseLocal, recenterPosV, bodyPoses.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.leftPosW, vrPose.leftRotW);
                        }
                    } else {
                        const Vec3 recenterPosV{ smVr.recenterPosLocal.x, smVr.recenterPosLocal.y, smVr.recenterPosLocal.z };
                        if (smVr.allowHmdPose) {
                            vrPose.hasHmd = true;
                            ConvertXrPoseToGameWorld(smVr.hmdPoseLocal, recenterPosV, smVr.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.hmdPosW, vrPose.hmdRotW);
                        }
                        if (smVr.active && (smVr.hasRightAimPose || smVr.hasRightGripPose)) {
                            const XrPosef& rAimXR = smVr.hasRightAimPose ? smVr.rightAimPoseLocal : smVr.rightGripPoseLocal;
                            vrPose.hasRightHand = true;
                            ConvertXrPoseToGameWorld(rAimXR, recenterPosV, smVr.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.rightPosW, vrPose.rightRotW);
                        }
                        if (smVr.active && smVr.hasLeftHandPose) {
                            vrPose.hasLeftHand = true;
                            ConvertXrPoseToGameWorld(smVr.leftHandPoseLocal, recenterPosV, smVr.recenterYawRad,
                                                     effScale, anchorLeft, anchorUp, anchorDir, seatPos,
                                                     vrPose.leftPosW, vrPose.leftRotW);
                        }
                    }
                    if (vrPose.hasRightHand &&
                        (recoilBackM > 1e-4f || std::fabs(recoilPitchRad) > 1e-4f || std::fabs(recoilRollRad) > 1e-4f)) {
                        const Vec3 rUpW{ vrPose.rightRotW.m[0][1], vrPose.rightRotW.m[1][1], vrPose.rightRotW.m[2][1] };
                        const Vec3 rFwdW{ vrPose.rightRotW.m[0][2], vrPose.rightRotW.m[1][2], vrPose.rightRotW.m[2][2] };
                        vrPose.rightPosW = vrPose.rightPosW - rFwdW * recoilBackM + rUpW * (recoilBackM * 0.22f);
                        const float cp = std::cos(recoilPitchRad), sp = std::sin(recoilPitchRad);
                        const float cr = std::cos(recoilRollRad),  sr = std::sin(recoilRollRad);
                        const Mat3 rPitch{{
                            { 1.0f, 0.0f, 0.0f },
                            { 0.0f,   cp,   sp },
                            { 0.0f,  -sp,   cp }
                        }};
                        const Mat3 rRoll{{
                            {  cr, -sr, 0.0f },
                            {  sr,  cr, 0.0f },
                            { 0.0f, 0.0f, 1.0f }
                        }};
                        vrPose.rightRotW = MulMat3(vrPose.rightRotW, MulMat3(rPitch, rRoll));
                    }
                    ApplyVRPoseToCharVisLocked(localCharVis, vrPose, g_smInFirstPerson,
                                                g_smInFirstPerson && cfgCopy.smHideTorsoInFp);
                }
            }
        }
    }

    if (g_origCharVisPostCamVis) {
        g_origCharVisPostCamVis(mgr, arg2, hiddenIds, arg4);
    }
}

void CaptureShootManiaCharVis(void* camCtrl, bool isFirstPerson) {
    const uint64_t seq = g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (isFirstPerson) {
        g_smLastFpSeq.store(seq, std::memory_order_relaxed);
    } else {
        g_smLastTpSeq.store(seq, std::memory_order_relaxed);
    }
    g_smLastCamUpdateMs.store(GetTickCount64(), std::memory_order_relaxed);

    if (!g_loggedSmCamActive.exchange(true, std::memory_order_relaxed)) {
        LOG("ShootMania camera active (%s)", isFirstPerson ? "FirstPerson" : "ThirdPerson");
    }

    int smAimMode = SM_AIM_HAND;
    {
        std::lock_guard<std::mutex> cfgLock(GetVRConfigMutex());
        smAimMode = GetVRConfig().smAimMode;
    }
    OpenXRManager::ShootManiaVRInput smVr{};
    OpenXRManager::Get().GetShootManiaVRInput(smVr);

    void* charVis = nullptr;
    float yaw = 0.0f;
    float pitch = 0.0f;
    float pos[3] = { 0.0f, 0.0f, 0.0f };
    float eyeH = 1.62f;
    float bodyQ[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    uint8_t disc = 0;
    const bool hasCv = SafeReadCharVisAim(camCtrl, &charVis, &yaw, &pitch, pos, &eyeH, bodyQ, &disc);

    bool didRealTeleport = false;
    uint8_t prevDiscLog = 0;
    bool ptrChangedLog = false;
    float quatDotLog = 1.0f;
    float jumpDistLog = 0.0f;
    float playspaceLog = 0.0f;
    {
        std::lock_guard<std::mutex> lock(g_smMutex);
        const bool prevHasCv = g_smHasCharVis;
        g_smInFirstPerson = isFirstPerson;
        g_smHasCharVis = hasCv;
        g_smLastCharVisMs = GetTickCount64();
        if (hasCv) {
            const float quatDot =
                g_smLastCharBodyQuat[0] * bodyQ[0] +
                g_smLastCharBodyQuat[1] * bodyQ[1] +
                g_smLastCharBodyQuat[2] * bodyQ[2] +
                g_smLastCharBodyQuat[3] * bodyQ[3];
            const float dx = pos[0] - g_smLastCharPos[0];
            const float dy = pos[1] - g_smLastCharPos[1];
            const float dz = pos[2] - g_smLastCharPos[2];
            const float posJumpSq = dx * dx + dy * dy + dz * dz;

            const bool hadPrev     = prevHasCv && g_smHasLastDiscontinuity && (g_smLocalCharVis != nullptr);
            const bool discChanged = hadPrev && (disc != g_smLastDiscontinuityCount);
            const bool ptrChanged  = hadPrev && (charVis != g_smLocalCharVis);
            const bool quatJumped  = hadPrev && (std::fabs(quatDot) < 0.96f);
            const bool posJumped   = hadPrev && (posJumpSq > 25.0f);
            const bool isTeleport  = !hadPrev || discChanged || ptrChanged || quatJumped || posJumped;

            if (isTeleport) {
                const float hmdOff = (smAimMode != SM_AIM_CLASSIC && smVr.allowHmdPose) ? smVr.hmdYawRad : 0.0f;
                g_smPlayspaceYaw = WrapAnglePi(yaw - hmdOff);
                g_smPlayspaceInited = true;
                if (hadPrev) {
                    didRealTeleport = true;
                    prevDiscLog = g_smLastDiscontinuityCount;
                    ptrChangedLog = ptrChanged;
                    quatDotLog = quatDot;
                    jumpDistLog = std::sqrt(posJumpSq);
                    playspaceLog = g_smPlayspaceYaw;
                }
            } else if (g_smPlayspaceInited && std::fabs(quatDot) < 0.999999f) {
                const Mat3 prevBodyR = Mat3FromQuat({
                    g_smLastCharBodyQuat[0], g_smLastCharBodyQuat[1],
                    g_smLastCharBodyQuat[2], g_smLastCharBodyQuat[3]
                });
                const Mat3 curBodyRT = Mat3Transpose(Mat3FromQuat({ bodyQ[0], bodyQ[1], bodyQ[2], bodyQ[3] }));
                const Vec3 prevPlayFwdW = MulMat3Vec(prevBodyR, { std::sin(g_smPlayspaceYaw), 0.0f, std::cos(g_smPlayspaceYaw) });
                const Vec3 newPlayFwdL  = MulMat3Vec(curBodyRT, prevPlayFwdW);
                if ((newPlayFwdL.x * newPlayFwdL.x + newPlayFwdL.z * newPlayFwdL.z) > 1e-4f) {
                    g_smPlayspaceYaw = WrapAnglePi(std::atan2(newPlayFwdL.x, newPlayFwdL.z));
                }
            }

            g_smLocalCharVis = charVis;
            g_smLastCharPos[0] = pos[0];
            g_smLastCharPos[1] = pos[1];
            g_smLastCharPos[2] = pos[2];
            g_smLastCharEyeHeight = eyeH;
            g_smLastCharBodyQuat[0] = bodyQ[0];
            g_smLastCharBodyQuat[1] = bodyQ[1];
            g_smLastCharBodyQuat[2] = bodyQ[2];
            g_smLastCharBodyQuat[3] = bodyQ[3];
            g_smLastDiscontinuityCount = disc;
            g_smHasLastDiscontinuity = true;
            g_smLastCharAimYaw = yaw;
            g_smLastCharAimPitch = pitch;
            // Re-baseline pending tick deltas against fresh render-frame charVis orientation
            g_smPendingYaw = 0.0f;
            g_smPendingPitch = 0.0f;
        } else {
            g_smLocalCharVis = nullptr;
            g_smHasCamOriginOffset = false;
            g_smPlayspaceInited = false;
            g_smHasLastDiscontinuity = false;
            g_smLastDiscontinuityCount = 0;
            g_smLastCharBodyQuat[0] = g_smLastCharBodyQuat[1] = g_smLastCharBodyQuat[2] = 0.0f;
            g_smLastCharBodyQuat[3] = 1.0f;
            g_smPendingYaw = 0.0f;
            g_smPendingPitch = 0.0f;
        }
    }

    if (didRealTeleport) {
        OpenXRManager::Get().ConsumeShootManiaTurnDelta();
        const uint32_t logIdx = g_loggedSmTeleportCount.fetch_add(1, std::memory_order_relaxed);
        if (logIdx < 20u) {
            LOG("ShootMania VR teleport/discontinuity re-aligned (disc=%u->%u, ptrChg=%d, qDot=%.3f, jump=%.1fm, newYaw=%.2f, playspace=%.2f)",
                static_cast<unsigned>(prevDiscLog), static_cast<unsigned>(disc),
                ptrChangedLog ? 1 : 0, quatDotLog, jumpDistLog, yaw, playspaceLog);
        }
    }
}

void __fastcall Hooked_SmFirstPersonUpdate(void* camCtrl, void* timeCtx) {
    g_origSmFirstPersonUpdate(camCtrl, timeCtx);
    CaptureShootManiaCharVis(camCtrl, true);
}

void __fastcall Hooked_SmThirdPersonUpdate(void* camCtrl, void* timeCtx) {
    g_origSmThirdPersonUpdate(camCtrl, timeCtx);
    CaptureShootManiaCharVis(camCtrl, false);
}

void __fastcall Hooked_SmBuildPlayerInput(
    uint32_t camMode, void* arg2, void* arg3, float dtOrSens, float arg5,
    void* prevPadState, void* curPadState, void* kbState, void* stateOut,
    void* outInput, float* outDeltaYaw, float* outDeltaPitch)
{
    if (g_origSmBuildPlayerInput) {
        g_origSmBuildPlayerInput(camMode, arg2, arg3, dtOrSens, arg5,
            prevPadState, curPadState, kbState, stateOut,
            outInput, outDeltaYaw, outDeltaPitch);
    }

    if (!GameHooks::IsInShootMania() || !OpenXRManager::Get().IsStereoOverrideActive()) {
        return;
    }

    float origDeltaYaw = 0.0f;
    float origDeltaPitch = 0.0f;
    if (outDeltaYaw) SafeReadFloat(outDeltaYaw, &origDeltaYaw);
    if (outDeltaPitch) SafeReadFloat(outDeltaPitch, &origDeltaPitch);
    if (!std::isfinite(origDeltaYaw)) origDeltaYaw = 0.0f;
    if (!std::isfinite(origDeltaPitch)) origDeltaPitch = 0.0f;

    int aimMode = SM_AIM_HAND;
    int moveBasis = SM_MOVE_HEAD;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        aimMode = GetVRConfig().smAimMode;
        moveBasis = GetVRConfig().smMoveBasis;
    }

    OpenXRManager::ShootManiaVRInput smVr{};
    OpenXRManager::Get().GetShootManiaVRInput(smVr);
    const float turnDeltaYaw = OpenXRManager::Get().ConsumeShootManiaTurnDelta();
    const bool recenterReq = OpenXRManager::Get().ConsumeShootManiaRecenterFlag();

    if (!smVr.active && !smVr.allowHmdPose) {
        return;
    }

    int effAim = aimMode;
    if (effAim == SM_AIM_HAND && !smVr.hasRightAimPose) {
        effAim = smVr.allowHmdPose ? SM_AIM_HEAD : SM_AIM_CLASSIC;
    } else if (effAim == SM_AIM_HEAD && !smVr.allowHmdPose) {
        effAim = SM_AIM_CLASSIC;
    }

    std::lock_guard<std::mutex> lock(g_smMutex);
    const ULONGLONG nowMs = GetTickCount64();

    if ((nowMs - g_smPendingMs) > 80 || g_smLastEffAimMode != effAim) {
        g_smPendingYaw = 0.0f;
        g_smPendingPitch = 0.0f;
        g_smLastEffAimMode = effAim;
    }

    if (!g_smHasCharVis) {
        if (std::fabs(turnDeltaYaw) > 1e-6f && outDeltaYaw) {
            SafeWriteFloat(outDeltaYaw, origDeltaYaw + turnDeltaYaw);
        }
        return;
    }

    const float estCharYaw = WrapAnglePi(g_smLastCharAimYaw + g_smPendingYaw);
    const float estCharPitch = std::clamp(g_smLastCharAimPitch + g_smPendingPitch, -1.52f, 1.52f);

    if (recenterReq) {
        g_smPlayspaceYaw = estCharYaw;
        g_smPlayspaceInited = true;
        g_smPendingYaw = 0.0f;
        g_smPendingPitch = 0.0f;
    } else if (!g_smPlayspaceInited || (nowMs - g_smLastTickMs) > 500) {
        const float hmdOff = (effAim != SM_AIM_CLASSIC && smVr.allowHmdPose) ? smVr.hmdYawRad : 0.0f;
        g_smPlayspaceYaw = WrapAnglePi(estCharYaw - hmdOff);
        g_smPlayspaceInited = true;
        g_smPendingYaw = 0.0f;
        g_smPendingPitch = 0.0f;
    }
    g_smLastTickMs = nowMs;

    float aimOffsetYaw = 0.0f;

    if (effAim == SM_AIM_CLASSIC) {
        const float newDeltaYaw = origDeltaYaw + turnDeltaYaw;
        g_smPlayspaceYaw = WrapAnglePi(estCharYaw + newDeltaYaw);
        if (outDeltaYaw && std::fabs(newDeltaYaw - origDeltaYaw) > 1e-6f) {
            SafeWriteFloat(outDeltaYaw, newDeltaYaw);
        }
    } else {
        g_smPlayspaceYaw = WrapAnglePi(g_smPlayspaceYaw + turnDeltaYaw + origDeltaYaw);
        float targetPitch = estCharPitch;
        if (effAim == SM_AIM_HAND) {
            aimOffsetYaw = smVr.rightHandYawRad;
            targetPitch = std::clamp(smVr.rightHandPitchRad, -1.52f, 1.52f);
        } else {
            aimOffsetYaw = smVr.hmdYawRad;
            targetPitch = std::clamp(smVr.hmdPitchRad, -1.52f, 1.52f);
        }

        const float targetWorldYaw = WrapAnglePi(g_smPlayspaceYaw + aimOffsetYaw);
        const float sendDeltaYaw = WrapAnglePi(targetWorldYaw - estCharYaw);
        const float sendDeltaPitch = targetPitch - estCharPitch;

        if (outDeltaYaw) SafeWriteFloat(outDeltaYaw, sendDeltaYaw);
        if (outDeltaPitch) SafeWriteFloat(outDeltaPitch, sendDeltaPitch);

        g_smPendingYaw = WrapAnglePi(g_smPendingYaw + sendDeltaYaw);
        g_smPendingPitch += sendDeltaPitch;
        g_smPendingMs = nowMs;
    }

    // Apply rotated HMD/Left-Hand VR stick (and HMD/Hand-relative KB movement)
    // quantized to {-1, 0, +1} (network trinary encoding safe for official servers).
    if (outInput) {
        float basisOffsetYaw = aimOffsetYaw;
        if (moveBasis == SM_MOVE_HEAD && smVr.allowHmdPose) {
            basisOffsetYaw = smVr.hmdYawRad;
        } else if (moveBasis == SM_MOVE_LEFT_HAND && smVr.hasLeftHandPose) {
            basisOffsetYaw = smVr.leftHandYawRad;
        }
        const float relYaw = WrapAnglePi(basisOffsetYaw - aimOffsetYaw);
        const bool vrMoveStick = smVr.active && (std::fabs(smVr.moveStickX) > 0.01f || std::fabs(smVr.moveStickY) > 0.01f);
        float origLeft = 0.0f, origFwd = 0.0f;
        bool hasKbMove = false;
        if (!vrMoveStick && effAim != SM_AIM_CLASSIC && moveBasis != SM_MOVE_AIM && std::fabs(relYaw) > 0.05f) {
            SafeReadFloat(static_cast<const char*>(outInput) + OFF_SMINPUT_MOVE_LEFT, &origLeft);
            SafeReadFloat(static_cast<const char*>(outInput) + OFF_SMINPUT_MOVE_FWD, &origFwd);
            if (!std::isfinite(origLeft)) origLeft = 0.0f;
            if (!std::isfinite(origFwd))  origFwd  = 0.0f;
            hasKbMove = (std::fabs(origLeft) > 0.01f || std::fabs(origFwd) > 0.01f);
        }
        if (vrMoveStick || hasKbMove) {
            const float c = std::cos(relYaw);
            const float s = std::sin(relYaw);
            const float sLeft = vrMoveStick ? -smVr.moveStickX : origLeft;
            const float sFwd  = vrMoveStick ?  smVr.moveStickY : origFwd;

            const float rotLeft = c * sLeft + s * sFwd;
            const float rotFwd  = -s * sLeft + c * sFwd;
            const float mag = std::sqrt(rotLeft * rotLeft + rotFwd * rotFwd);
            float qLeft = 0.0f;
            float qFwd  = 0.0f;
            if (mag > 0.20f) {
                const float nx = rotLeft / mag;
                const float ny = rotFwd / mag;
                constexpr float kOctantThresh = 0.38268343f; // sin(22.5 deg)
                if (nx > kOctantThresh) qLeft = 1.0f;
                else if (nx < -kOctantThresh) qLeft = -1.0f;
                if (ny > kOctantThresh) qFwd = 1.0f;
                else if (ny < -kOctantThresh) qFwd = -1.0f;
            }
            SafeWriteFloat(static_cast<char*>(outInput) + OFF_SMINPUT_MOVE_LEFT, qLeft);
            SafeWriteFloat(static_cast<char*>(outInput) + OFF_SMINPUT_MOVE_FWD, qFwd);
        }
    }

    // Inject configurable VR ShootMania combat buttons directly into SSmPlayerInput + 0x14 (OR-ed alongside KB/Mouse)
    if (outInput && smVr.active) {
        uint32_t vrBits = 0;
        if (smVr.btnFire)   vrBits |= SM_BTNBIT_SHOOT;
        if (smVr.btnAction) vrBits |= SM_BTNBIT_ACTION;
        if (smVr.btnJump)   vrBits |= SM_BTNBIT_JUMP;
        if (smVr.btnSlot1)  vrBits |= SM_BTNBIT_SLOT1;
        if (smVr.btnSlot2)  vrBits |= SM_BTNBIT_SLOT2;
        if (smVr.btnSlot3)  vrBits |= SM_BTNBIT_SLOT3;
        if (smVr.btnSlot4)  vrBits |= SM_BTNBIT_SLOT4;
        if (vrBits != 0) {
            uint32_t curBtns = 0;
            void* pBtns = static_cast<char*>(outInput) + OFF_SMINPUT_BUTTONS;
            if (SafeReadU32(pBtns, &curBtns)) {
                SafeWriteU32(pBtns, curBtns | vrBits);
                if (!g_loggedSmFirstBtnInject.exchange(true, std::memory_order_relaxed)) {
                    LOG("ShootMania VR direct combat button injection active (bits=0x%04X)", vrBits);
                }
            }
        }
    }
}

int __fastcall Hooked_GetCameraResult(void* camCtrl, void* outResult) {
    int ret = g_origGetCameraResult(camCtrl, outResult);
    if (camCtrl && OpenXRManager::Get().IsStereoOverrideActive()) {
        if (GameHooks::IsInRace()) {
            CaptureCarChassisFromCamCtrl(camCtrl);
            SuppressVehicleHideInVR(camCtrl, outResult);
        } else if (outResult && GameHooks::IsInShootMania()) {
            bool showBody = false;
            {
                std::lock_guard<std::mutex> lock(GetVRConfigMutex());
                showBody = GetVRConfig().smShowOriginalBody;
            }
            bool isFp = false;
            {
                std::lock_guard<std::mutex> lock(g_smMutex);
                isFp = g_smInFirstPerson && g_smHasCharVis;
            }
            if (showBody && isFp) {
                uint32_t hideEnt = INVALID_ENTITY_ID;
                void* pEnt = static_cast<char*>(outResult) + OFF_CAMRES_HIDE_ENT;
                if (SafeReadU32(pEnt, &hideEnt) && hideEnt != INVALID_ENTITY_ID) {
                    SafeWriteU32(pEnt, INVALID_ENTITY_ID);
                    SafeWriteFloat(static_cast<char*>(outResult) + OFF_CAMRES_HIDE_DIST, -1.0f);
                    if (!g_loggedSmUnhideBody.exchange(true, std::memory_order_relaxed)) {
                        LOG("ShootMania VR: Un-hid local 1st-person CSceneCharVis (entity 0x%08X) for original 3D body & weapon",
                            hideEnt);
                    }
                }
            }
        }
    }
    return ret;
}

GmNat2* __fastcall Hooked_GetSwapChainTargetSize(void* vp, GmNat2* outSize) {
    GmNat2* ret = g_origGetSwapChainTargetSize(vp, outSize);
    uint32_t vrW = 0, vrH = 0;
    if (ret && OpenXRManager::Get().GetDesiredRenderSize(vrW, vrH)) {
        if (!g_loggedResOverride.exchange(true, std::memory_order_relaxed)) {
            LOG("Overriding ManiaPlanet SwapChainTargetSize %ux%u -> %ux%u (native VR resolution)",
                ret->x, ret->y, vrW, vrH);
        }
        ret->x = vrW;
        ret->y = vrH;
    }
    return ret;
}

bool SafeReadHasCtrlPlayer(void* app, uintptr_t exeBase, uintptr_t exeSize, bool* outHasCtrl, bool* outHasGui) {
    if (outHasCtrl) *outHasCtrl = false;
    if (outHasGui) *outHasGui = false;
    if (!IsCanonAddr(app) || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;
    __try {
        const char* appB = static_cast<const char*>(app);
        void* pg = *reinterpret_cast<void* const*>(appB + OFF_APP_CURRENT_PLAYGROUND);
        if (!HasExeVtable(pg, exeBase, exeEnd)) return false;
        const char* pgB = static_cast<const char*>(pg);
        void* const* termsPtr = *reinterpret_cast<void* const* const*>(pgB + OFF_PG_TERMINALS_PTR);
        uint32_t termsCnt = *reinterpret_cast<const uint32_t*>(pgB + OFF_PG_TERMINALS_CNT);
        if (!IsCanonAddr(termsPtr) || termsCnt == 0 || termsCnt >= 64u) return false;
        void* term = termsPtr[0];
        if (!HasExeVtable(term, exeBase, exeEnd)) return false;
        const char* termB = static_cast<const char*>(term);
        void* ctrlP = *reinterpret_cast<void* const*>(termB + OFF_TERM_CTRL_PLAYER);
        void* guiP  = *reinterpret_cast<void* const*>(termB + OFF_TERM_GUI_PLAYER);
        if (outHasCtrl) *outHasCtrl = IsCanonAddr(ctrlP);
        if (outHasGui)  *outHasGui  = IsCanonAddr(guiP);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void UpdateTabletopReplayStateFromApp(void* app, bool inRace, bool hasActiveMenus, int edKind) {
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    bool isSpecOrReplay = false;
    if (edKind == EDITOR_MEDIATRACKER && !hasActiveMenus) {
        isSpecOrReplay = true;
    } else if (inRace && !hasActiveMenus && app && exeBase != 0 && exeSize != 0) {
        bool hasCtrl = true;
        bool hasGui = false;
        if (SafeReadHasCtrlPlayer(app, exeBase, exeSize, &hasCtrl, &hasGui)) {
            if (!hasCtrl) {
                isSpecOrReplay = true;
            }
        }
    }

    bool enableTabletop = false;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        enableTabletop = GetVRConfig().enableTabletopReplay;
    }

    bool cockpitOverride = false;
    {
        std::lock_guard<std::mutex> lock(g_tabletopMutex);
        if (!isSpecOrReplay || !enableTabletop) {
            g_tabletopCockpitOverride = false;
            g_tabletopHasSmoothTarget = false;
        }
        cockpitOverride = g_tabletopCockpitOverride;
    }

    g_cachedIsSpectatorOrReplay.store(isSpecOrReplay, std::memory_order_relaxed);
    g_cachedTabletopActive.store(enableTabletop && isSpecOrReplay && !cockpitOverride, std::memory_order_relaxed);
    if (!isSpecOrReplay && g_photoModeActive.load(std::memory_order_relaxed)) {
        g_photoModeActive.store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> pl(g_photoCamMutex);
        g_photoCamSeeded = false;
    }
}

void UpdateEditorStateFromApp(void* app) {
    void* pg = nullptr;
    void* ed = nullptr;
    uint32_t menus = 0;
    void* menuPainter = nullptr;
    if (!SafeReadEditorHeader(app, &pg, &ed, &menus, &menuPainter)) {
        return;
    }

    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);

    int kind = EDITOR_NONE;
    char clsName[96] = {};
    if (ed != nullptr) {
        if (!SafeClassifyEditor(ed, exeBase, exeSize, &kind, clsName, sizeof(clsName))) {
            kind = EDITOR_OTHER;
        }
    } else if (menuPainter != nullptr) {
        int mpKind = EDITOR_NONE;
        char mpClass[96] = {};
        if (SafeClassifyEditor(menuPainter, exeBase, exeSize, &mpKind, mpClass, sizeof(mpClass)) &&
            mpKind == EDITOR_PAINTER) {
            ed = menuPainter;
            kind = mpKind;
            snprintf(clsName, sizeof(clsName), "%s", mpClass);
        }
    }

    if (ed == nullptr) {
        g_lastEditorCamSeq.store(0, std::memory_order_relaxed);
        g_lastRaceCamSeq.store(0, std::memory_order_relaxed);
    }

    const bool testDrive = IsEditorTestDriveActive(pg, ed);
    const bool inEditor = (ed != nullptr && kind != EDITOR_NONE && !testDrive);

    if (!inEditor || kind != EDITOR_PAINTER) {
        std::lock_guard<std::mutex> ctrlLock(g_editorCtrlMutex);
        g_hasLastPainterProjF = false;
    }

    PainterLiveState livePainter{};
    if (inEditor && kind == EDITOR_PAINTER) {
        int pMode = 0;
        uint32_t symOn = 0, eyeOn = 0;
        if (SafeReadPainterLiveState(ed, &pMode, &symOn, &eyeOn)) {
            livePainter.valid = true;
            livePainter.mode = pMode;
            livePainter.symmetryOn = (symOn != 0);
            livePainter.eyedropperOn = (eyeOn != 0);
        }
    }

    bool hasMenus = false;
    {
        std::lock_guard<std::mutex> lock(g_editorStateMutex);
        uint32_t baselineMenus = 0;
        if (ed == nullptr || kind == EDITOR_NONE) {
            g_editorBaselinePtr = nullptr;
            g_editorBaselineMenus = 0;
            baselineMenus = 0;
        } else {
            if (ed != g_editorBaselinePtr) {
                g_editorBaselinePtr = ed;
                if (kind == EDITOR_MAP) {
                    g_editorBaselineMenus = 0;
                } else if (kind == EDITOR_PAINTER) {
                    g_editorBaselineMenus = 1;
                } else {
                    g_editorBaselineMenus = (std::min)(menus, 1u);
                }
            } else if (kind != EDITOR_PAINTER && menus < g_editorBaselineMenus) {
                g_editorBaselineMenus = menus;
            }
            baselineMenus = g_editorBaselineMenus;
        }
        hasMenus = (ed != nullptr && kind != EDITOR_NONE) ? (menus > baselineMenus) : (menus != 0);

        g_cachedEditorKind.store(inEditor ? kind : EDITOR_NONE, std::memory_order_relaxed);
        g_cachedInEditor.store(inEditor, std::memory_order_relaxed);
        g_cachedHasActiveMenus.store(hasMenus, std::memory_order_relaxed);
        g_painterLiveState = livePainter;
        snprintf(g_cachedEditorClassName, sizeof(g_cachedEditorClassName), "%s", clsName);
        if (inEditor != g_prevLoggedInEditor ||
            kind != g_prevLoggedEditorKind ||
            std::strcmp(clsName, g_prevLoggedEditorClass) != 0 ||
            hasMenus != g_prevLoggedEditorHasMenu) {
            g_prevLoggedInEditor = inEditor;
            g_prevLoggedEditorKind = kind;
            snprintf(g_prevLoggedEditorClass, sizeof(g_prevLoggedEditorClass), "%s", clsName);
            g_prevLoggedEditorHasMenu = hasMenus;
            LOG("Editor state changed: inEditor=%d kind=%d class='%s' activeMenus=%u modal=%d testDrive=%d pg=%p",
                inEditor ? 1 : 0, kind, clsName[0] ? clsName : "(none)", menus, hasMenus ? 1 : 0, testDrive ? 1 : 0, pg);
        }
    }
    const bool inRaceNow = (pg != nullptr && menus == 0 && (ed == nullptr || testDrive) && !IsPlaygroundShootManiaCached(pg));
    UpdateTabletopReplayStateFromApp(app, inRaceNow, hasMenus, inEditor ? kind : EDITOR_NONE);
}

void __fastcall Hooked_EditorOrbitalUpdate(void* camCtrl, void* timeCtx) {
    g_lastEditorCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g_origEditorOrbitalUpdate(camCtrl, timeCtx);
    if (!camCtrl || !OpenXRManager::Get().IsStereoOverrideActive() || !GameHooks::IsInEditor()) {
        return;
    }

    EditorCameraDelta delta{};
    if (!OpenXRManager::Get().ConsumeEditorCameraDelta(delta) || !delta.hasInput) {
        return;
    }

    char* base = static_cast<char*>(camCtrl);
    float vAngle = 0.0f, hAngle = 0.0f, dist = 0.0f;
    float target[3] = {};
    if (!SafeReadFloat(base + OFF_EDORB_VANGLE, &vAngle) ||
        !SafeReadFloat(base + OFF_EDORB_HANGLE, &hAngle) ||
        !SafeReadFloat(base + OFF_EDORB_DIST, &dist) ||
        !SafeReadFloat3(base + OFF_EDORB_TARGET_X, target)) {
        return;
    }
    if (!std::isfinite(vAngle) || !std::isfinite(hAngle) || !std::isfinite(dist) ||
        !std::isfinite(target[0]) || !std::isfinite(target[1]) || !std::isfinite(target[2])) {
        return;
    }

    const int edKind = GameHooks::GetEditorKind();
    const bool isFineEditor = (edKind == EDITOR_MESH || edKind == EDITOR_ITEM_VEHICLE);

    hAngle += delta.orbitYaw;
    vAngle = std::clamp(vAngle + delta.orbitPitch, -1.52f, 1.52f);
    if (std::isfinite(delta.zoomScale) && delta.zoomScale > 0.05f) {
        dist = std::clamp(dist * delta.zoomScale, isFineEditor ? 0.35f : 2.0f, isFineEditor ? 150.0f : 900.0f);
    }

    if (isFineEditor && delta.resetPan) {
        target[0] = 0.0f;
        target[1] = 0.0f;
        target[2] = 0.0f;
    } else if (std::fabs(delta.panRight) > 1e-5f || std::fabs(delta.panFwd) > 1e-5f || std::fabs(delta.panUp) > 1e-5f) {
        Vec3 camLeft{ 1.0f, 0.0f, 0.0f };
        Vec3 camFwd{ 0.0f, 0.0f, 1.0f };
        bool hasBasis = false;
        {
            std::lock_guard<std::mutex> lock(g_editorCamMutex);
            if (g_hasEditorCamFrame) {
                camLeft = g_lastEdCamLeft;
                camFwd  = g_lastEdCamFwd;
                hasBasis = true;
            }
        }
        Vec3 fwdXZ = Normalize({ camFwd.x, 0.0f, camFwd.z }, { 0.0f, 0.0f, 1.0f });
        Vec3 rightXZ = Normalize({ -camLeft.x, 0.0f, -camLeft.z }, { -1.0f, 0.0f, 0.0f });
        if (!hasBasis) {
            fwdXZ = { -std::sin(hAngle), 0.0f, std::cos(hAngle) };
            Vec3 worldUp{ 0.0f, 1.0f, 0.0f };
            rightXZ = Normalize(Cross(fwdXZ, worldUp), { 1.0f, 0.0f, 0.0f });
        }
        const float span = isFineEditor
            ? std::clamp(dist * 0.55f, 0.25f, 80.0f)
            : std::clamp(dist * 0.65f, 4.0f, 350.0f);
        target[0] += rightXZ.x * (delta.panRight * span) + fwdXZ.x * (delta.panFwd * span);
        target[1] += delta.panUp * span;
        target[2] += rightXZ.z * (delta.panRight * span) + fwdXZ.z * (delta.panFwd * span);
        target[1] = std::clamp(target[1], -50.0f, 600.0f);
    }

    SafeWriteFloat(base + OFF_EDORB_VANGLE, vAngle);
    SafeWriteFloat(base + OFF_EDORB_HANGLE, hAngle);
    SafeWriteFloat(base + OFF_EDORB_DIST, dist);
    SafeWriteFloat3(base + OFF_EDORB_TARGET_X, target[0], target[1], target[2]);
    if (!g_loggedFirstEditorOrbital.exchange(true, std::memory_order_relaxed)) {
        LOG("EditorOrbital VR camera control active (kind=%d, dist=%.2f, h=%.2f, v=%.2f)",
            edKind, dist, hAngle, vAngle);
    }

    if (g_fnEditorOrbitalComputeLoc) {
        g_fnEditorOrbitalComputeLoc(camCtrl, 0);
    }
}

void __fastcall Hooked_Orbital3dUpdate(void* camCtrl, void* timeCtx) {
    g_lastEditorCamSeq.store(g_camTickSeq.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (camCtrl && OpenXRManager::Get().IsStereoOverrideActive() && GameHooks::IsInEditor()) {
        EditorCameraDelta delta{};
        if (OpenXRManager::Get().ConsumeEditorCameraDelta(delta) && delta.hasInput) {
            constexpr float kPi = 3.1415926536f;
            constexpr float kHalfPi = 1.5707963268f;
            char* base = static_cast<char*>(camCtrl);
            float radius = 0.0f, lat = 0.0f, lon = 0.0f;
            if (SafeReadFloat(base + OFF_ORB3D_RADIUS, &radius) &&
                SafeReadFloat(base + OFF_ORB3D_LATITUDE, &lat) &&
                SafeReadFloat(base + OFF_ORB3D_LONGITUDE, &lon) &&
                std::isfinite(radius) && std::isfinite(lat) && std::isfinite(lon) &&
                radius > 0.05f) {
                float radMin = 0.7f, radMax = 40.0f;
                SafeReadFloat(base + OFF_ORB3D_RAD_MIN, &radMin);
                SafeReadFloat(base + OFF_ORB3D_RAD_MAX, &radMax);
                const float effRadMin = (std::isfinite(radMin) && radMin > 0.1f)
                    ? std::clamp(std::min(radMin, 0.70f), 0.45f, 2.0f) : 0.65f;
                const float effRadMax = (std::isfinite(radMax) && radMax > effRadMin && radMax < 500.0f)
                    ? radMax : 40.0f;

                float latMin = -0.15f, latMax = 0.95f;
                SafeReadFloat(base + OFF_ORB3D_LAT_MIN, &latMin);
                SafeReadFloat(base + OFF_ORB3D_LAT_MAX, &latMax);
                if (!std::isfinite(latMin) || !std::isfinite(latMax) || latMax <= latMin) {
                    latMin = -0.15f;
                    latMax = 0.95f;
                }

                // Orbital3d stores Longitude in PI half-turns [-1, 1] and Latitude in PI/2 units
                lon += delta.orbitYaw / kPi;
                lat  = std::clamp(lat + delta.orbitPitch / kHalfPi, latMin, latMax);
                if (std::isfinite(delta.zoomScale) && delta.zoomScale > 0.05f) {
                    radius = std::clamp(radius * delta.zoomScale, effRadMin, effRadMax);
                }
                SafeWriteFloat(base + OFF_ORB3D_RADIUS, radius);
                SafeWriteFloat(base + OFF_ORB3D_LATITUDE, lat);
                SafeWriteFloat(base + OFF_ORB3D_LONGITUDE, lon);
                if (!g_loggedFirstOrbital3d.exchange(true, std::memory_order_relaxed)) {
                    LOG("Orbital3d VR camera control active (r=%.2f, lat=%.2f, lon=%.2f)", radius, lat, lon);
                }

                float pan[3] = {};
                if (SafeReadFloat3(base + OFF_ORB3D_PAN_X, pan) &&
                    std::isfinite(pan[0]) && std::isfinite(pan[1]) && std::isfinite(pan[2])) {
                    if (delta.resetPan) {
                        SafeWriteFloat3(base + OFF_ORB3D_PAN_X, 0.0f, 0.0f, 0.0f);
                    } else if (std::fabs(delta.panRight) > 1e-5f ||
                               std::fabs(delta.panFwd) > 1e-5f ||
                               std::fabs(delta.panUp) > 1e-5f) {
                        Vec3 camLeft{ 1.0f, 0.0f, 0.0f };
                        Vec3 camFwd{ 0.0f, 0.0f, 1.0f };
                        bool hasBasis = false;
                        {
                            std::lock_guard<std::mutex> lock(g_editorCamMutex);
                            if (g_hasEditorCamFrame) {
                                camLeft = g_lastEdCamLeft;
                                camFwd  = g_lastEdCamFwd;
                                hasBasis = true;
                            }
                        }
                        Vec3 fwdXZ = Normalize({ camFwd.x, 0.0f, camFwd.z }, { 0.0f, 0.0f, 1.0f });
                        Vec3 rightXZ = Normalize({ -camLeft.x, 0.0f, -camLeft.z }, { -1.0f, 0.0f, 0.0f });
                        if (!hasBasis) {
                            const float lonRad = lon * kPi;
                            fwdXZ = { -std::sin(lonRad), 0.0f, std::cos(lonRad) };
                            rightXZ = Normalize(Cross(fwdXZ, { 0.0f, 1.0f, 0.0f }), { 1.0f, 0.0f, 0.0f });
                        }
                        const float span = std::clamp(radius * 0.50f, 0.8f, 6.0f);
                        pan[0] = std::clamp(pan[0] + rightXZ.x * (delta.panRight * span) + fwdXZ.x * (delta.panFwd * span), -4.5f, 4.5f);
                        pan[1] = std::clamp(pan[1] + delta.panUp * span, -1.2f, 2.5f);
                        pan[2] = std::clamp(pan[2] + rightXZ.z * (delta.panRight * span) + fwdXZ.z * (delta.panFwd * span), -4.5f, 4.5f);
                        SafeWriteFloat3(base + OFF_ORB3D_PAN_X, pan[0], pan[1], pan[2]);
                    }
                }
            }
        }
    }
    g_origOrbital3dUpdate(camCtrl, timeCtx);
}

void __fastcall Hooked_PainterProject(void* painter, float mouseX, float mouseY, int isApply,
                                      uint64_t unusedArg5, int isSymmetryPass) {
    if (!painter || !OpenXRManager::Get().IsStereoOverrideActive() ||
        !GameHooks::IsInEditor() || !OpenXRManager::Get().IsEditorWorldPickActive()) {
        g_origPainterProject(painter, mouseX, mouseY, isApply, unusedArg5, isSymmetryPass);
        return;
    }

    GmIso4 ctrlLoc{};
    Vec3 ctrlPosW{};
    bool hasCtrlLoc = false;
    GmFrustum lastProjF{};
    bool hasLastProjF = false;
    {
        std::lock_guard<std::mutex> lock(g_editorCtrlMutex);
        if (g_hasEditorCtrlLoc && (GetTickCount64() - g_editorCtrlLocMs) < 250) {
            ctrlLoc = g_editorCtrlLoc;
            ctrlPosW = { g_editorCtrlPosW[0], g_editorCtrlPosW[1], g_editorCtrlPosW[2] };
            hasCtrlLoc = true;
        }
        hasLastProjF = g_hasLastPainterProjF;
        lastProjF = g_lastPainterProjF;
    }
    if (!hasCtrlLoc || (isSymmetryPass != 0 && !hasLastProjF)) {
        g_origPainterProject(painter, mouseX, mouseY, isApply, unusedArg5, isSymmetryPass);
        return;
    }

    void* painterCam = nullptr;
    if (!SafeReadPainterCam(painter, &painterCam) || !painterCam) {
        g_origPainterProject(painter, mouseX, mouseY, isApply, unusedArg5, isSymmetryPass);
        return;
    }

    GmIso4* pOrigLoc = g_fnCamGetLoc(painterCam);
    if (!pOrigLoc) {
        g_origPainterProject(painter, mouseX, mouseY, isApply, unusedArg5, isSymmetryPass);
        return;
    }
    const GmIso4 savedLoc = *pOrigLoc;

    uint32_t origFovRectEn = 0;
    SafeReadU32(static_cast<const char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, &origFovRectEn);

    GmFrustum rawFrustum{};
    g_fnCamGetFrustum(painterCam, &rawFrustum);
    if (origFovRectEn != 0) {
        SafeWriteU32(static_cast<char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, 0);
        g_fnCamGetFrustum(painterCam, &rawFrustum);
    }

    if (isSymmetryPass != 0) {
        // Reuse the distance-compensated projection frustum without touching painterCam Loc
        // (Painter_Project mirrors [painter + 0x394] itself on pass 1).
        g_fnCamSetFrustum(painterCam, &lastProjF);
        SafeWriteU32(static_cast<char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, 0);

        g_origPainterProject(painter, 0.0f, 0.0f, isApply, unusedArg5, isSymmetryPass);

        g_fnCamSetFrustum(painterCam, &rawFrustum);
        SafeWriteU32(static_cast<char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, origFovRectEn);
        return;
    }

    uint32_t hasHit = 0;
    float hitW[3] = {};
    void* camPicker = nullptr;
    if (SafeReadPtr(static_cast<const char*>(painterCam) + OFF_CAM_PICKER, &camPicker) && camPicker) {
        SafeReadPickerHit(camPicker, &hasHit, hitW);
    }

    const Vec3 ctrlDirW = Normalize({ ctrlLoc.xz, ctrlLoc.yz, ctrlLoc.zz }, { 0.0f, 0.0f, 1.0f });
    const float origHalfSpanY = std::clamp(0.5f * std::fabs(rawFrustum.tanTop - rawFrustum.tanBottom), 0.15f, 1.0f);
    GmIso4 projLoc = ctrlLoc;
    float halfTan = origHalfSpanY;
    if (hasHit != 0 && std::isfinite(hitW[0]) && std::isfinite(hitW[1]) && std::isfinite(hitW[2])) {
        const Vec3 hitP{ hitW[0], hitW[1], hitW[2] };
        const Vec3 origPos{ savedLoc.tx, savedLoc.ty, savedLoc.tz };
        const float origDist = std::clamp(std::sqrt(LenSq(origPos - hitP)), 0.35f, 50.0f);
        const float ctrlDist = std::sqrt(LenSq(ctrlPosW - hitP));
        const float projDist = std::clamp(ctrlDist, 0.65f, 15.0f);
        const Vec3 projPos = hitP - (ctrlDirW * projDist);
        projLoc.tx = projPos.x;
        projLoc.ty = projPos.y;
        projLoc.tz = projPos.z;
        halfTan = std::clamp(origHalfSpanY * (origDist / projDist), 0.12f, 1.80f);
    }

    GmFrustum projF = rawFrustum;
    projF.isOrtho   = 0;
    projF.tanLeft   = -halfTan;
    projF.tanRight  =  halfTan;
    projF.tanBottom = -halfTan;
    projF.tanTop    =  halfTan;
    projF.nearZ     = 0.02f;
    if (projF.farZ < 20.0f) projF.farZ = 200.0f;

    {
        std::lock_guard<std::mutex> lock(g_editorCtrlMutex);
        g_lastPainterProjF = projF;
        g_hasLastPainterProjF = true;
    }

    g_fnCamSetLoc(painterCam, &projLoc, 0);
    g_fnCamSetFrustum(painterCam, &projF);
    SafeWriteU32(static_cast<char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, 0);

    if (!g_loggedFirstPainterSpray.exchange(true, std::memory_order_relaxed)) {
        LOG("Car Painter 3D controller hand projection active (PainterProject override)");
    }

    g_origPainterProject(painter, 0.0f, 0.0f, isApply, unusedArg5, 0);

    g_fnCamSetLoc(painterCam, &savedLoc, 0);
    g_fnCamSetFrustum(painterCam, &rawFrustum);
    SafeWriteU32(static_cast<char*>(painterCam) + OFF_CAM_FOV_RECT_ENABLE, origFovRectEn);
}

void __fastcall Hooked_HeavyUpdate(void* app) {
    g_app.store(app, std::memory_order_relaxed);
    UpdateEditorStateFromApp(app);

    if (g_cachedInEditor.load(std::memory_order_relaxed) &&
        g_cachedEditorKind.load(std::memory_order_relaxed) == EDITOR_PAINTER) {
        PainterCommand cmd{};
        if (OpenXRManager::Get().ConsumePainterCommand(cmd) && cmd.hasCommand) {
            void* pg = nullptr;
            void* ed = nullptr;
            uint32_t menus = 0;
            void* menuPainter = nullptr;
            int edKind = EDITOR_NONE;
            if (SafeReadEditorHeader(app, &pg, &ed, &menus, &menuPainter)) {
                void* painter = ed ? ed : menuPainter;
                if (painter &&
                    SafeClassifyEditor(painter,
                                       g_exeBase.load(std::memory_order_relaxed),
                                       g_exeSize.load(std::memory_order_relaxed),
                                       &edKind, nullptr, 0) &&
                    edKind == EDITOR_PAINTER) {
                    if (cmd.undo && g_fnPainterUndo)                         SafeCallPainterVoid(g_fnPainterUndo, painter);
                    if (cmd.redo && g_fnPainterRedo)                         SafeCallPainterVoid(g_fnPainterRedo, painter);
                    if (cmd.toggleSymmetry && g_fnPainterToggleSymmetry)     SafeCallPainterVoid(g_fnPainterToggleSymmetry, painter);
                    if (cmd.toggleEyedropper && g_fnPainterToggleColorPicker) SafeCallPainterVoid(g_fnPainterToggleColorPicker, painter);
                    if (cmd.resetRoll)                                       SafeWriteFloat(static_cast<char*>(painter) + OFF_PAINTER_ROLL, 0.0f);
                    if (std::fabs(cmd.scaleDelta) > 1e-5f && g_fnPainterAdjustScale)         SafeCallPainterFloat(g_fnPainterAdjustScale, painter, cmd.scaleDelta);
                    if (std::fabs(cmd.rollDelta) > 1e-5f && g_fnPainterAdjustRoll)           SafeCallPainterFloat(g_fnPainterAdjustRoll, painter, cmd.rollDelta);
                    if (std::fabs(cmd.opacityDelta) > 1e-5f && g_fnPainterAdjustOpacity)     SafeCallPainterFloat(g_fnPainterAdjustOpacity, painter, cmd.opacityDelta);
                    if (std::fabs(cmd.shininessDelta) > 1e-5f && g_fnPainterAdjustShininess) SafeCallPainterFloat(g_fnPainterAdjustShininess, painter, cmd.shininessDelta);
                }
            }
        }
    }

    g_origHeavyUpdate(app);
    UpdateEditorStateFromApp(app);
}

void __fastcall Hooked_RenderOverlaysInner(void* vp, void* rect, uint32_t layerAfter3D, void* a4) {
    const int prevDepth = t_overlayDepth;
    ScopedIntGuard overlayGuard(t_overlayDepth);

    if (layerAfter3D == 1 && prevDepth == 0 && t_rearMirrorPass) {
        OpenXRManager::Get().CaptureRearMirrorFromBackBuffer();
        return;
    }

    if (layerAfter3D == 1 && prevDepth == 0 && t_dualEyeActive && t_dualEyePass == 0 &&
        OpenXRManager::Get().WasDualEyeLeftWorldRendered()) {
        if (!OpenXRManager::Get().IsDualEyeLeftCaptured()) {
            OpenXRManager::Get().CaptureDualEyeLeftFromBackBuffer();
        }
        if (!OpenXRManager::Get().IsDualEyeLeftCaptured()) {
            OpenXRManager::Get().FinishTMVSEyePass(0);
        }
        return;
    }

    if (layerAfter3D == 1 && prevDepth == 0 && !t_rearMirrorPass) {
        OpenXRManager::Get().FinishTMVSEyePass(
            t_dualEyeActive ? t_dualEyePass : static_cast<int>(OpenXRManager::Get().GetCurrentTargetEye()));
    }

    if (layerAfter3D == 1 && prevDepth == 0 && !GameHooks::IsInRace() &&
        !GameHooks::IsInShootMania() && !OpenXRManager::Get().IsEditorWorldPickActive()) {
        if (g_hasLastMenuOrigPick && g_lastMenuPickCam && (GetTickCount64() - g_lastMenuOrigPickMs) < 250) {
            RestoreCamPickerOrigRay(g_lastMenuPickCam,
                                    g_lastMenuOrigPickNdcX, g_lastMenuOrigPickNdcY,
                                    g_lastMenuOrigPickTanX, g_lastMenuOrigPickTanY);
        }
    }

    if (layerAfter3D == 1 && prevDepth == 0 && OpenXRManager::Get().ShouldSeparateUI()) {
        OpenXRManager::UIOverlayCaptureState cap{};
        bool active = OpenXRManager::Get().BeginUIOverlayCapture(cap);
        g_origRenderOverlaysInner(vp, rect, layerAfter3D, a4);
        if (active) {
            OpenXRManager::Get().EndUIOverlayCapture(cap);
        }
        return;
    }
    g_origRenderOverlaysInner(vp, rect, layerAfter3D, a4);
}

void LogMenuCamIfChanged(const GmFrustum& rawF, const GmFrustum& effF,
                         uint32_t fovRectEn, const float fovRect[4], const float vpRect[4],
                         float dirY, float leftY) {
    bool shouldLog = false;
    {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        if (!g_hasMenuDiag ||
            fovRectEn != g_prevFovRectEn ||
            std::fabs(effF.farZ - g_prevMenuFarZ) > 1.0f ||
            std::fabs(rawF.tanLeft   - g_prevRawL) > 0.03f ||
            std::fabs(rawF.tanRight  - g_prevRawR) > 0.03f ||
            std::fabs(rawF.tanBottom - g_prevRawB) > 0.03f ||
            std::fabs(rawF.tanTop    - g_prevRawT) > 0.03f ||
            std::fabs(effF.tanLeft   - g_prevEffL) > 0.03f ||
            std::fabs(effF.tanRight  - g_prevEffR) > 0.03f ||
            std::fabs(effF.tanBottom - g_prevEffB) > 0.03f ||
            std::fabs(effF.tanTop    - g_prevEffT) > 0.03f) {
            g_hasMenuDiag = true;
            g_prevFovRectEn = fovRectEn;
            g_prevMenuFarZ = effF.farZ;
            g_prevRawL = rawF.tanLeft;   g_prevRawR = rawF.tanRight;
            g_prevRawB = rawF.tanBottom; g_prevRawT = rawF.tanTop;
            g_prevEffL = effF.tanLeft;   g_prevEffR = effF.tanRight;
            g_prevEffB = effF.tanBottom; g_prevEffT = effF.tanTop;
            shouldLog = true;
        }
    }
    if (shouldLog) {
        LOG("MenuCam: raw=(%.3f,%.3f,%.3f,%.3f) eff=(%.3f,%.3f,%.3f,%.3f) "
            "fovRectEn=%u fovRect=(%.2f,%.2f,%.2f,%.2f) vpRect=(%.2f,%.2f,%.2f,%.2f) "
            "near=%.3f far=%.1f dirY=%.3f leftY=%.3f",
            rawF.tanLeft, rawF.tanRight, rawF.tanBottom, rawF.tanTop,
            effF.tanLeft, effF.tanRight, effF.tanBottom, effF.tanTop,
            fovRectEn,
            fovRect[0], fovRect[1], fovRect[2], fovRect[3],
            vpRect[0], vpRect[1], vpRect[2], vpRect[3],
            effF.nearZ, effF.farZ, dirY, leftY);
    }
}

void __fastcall Hooked_BeginCamRender(void* vp, void* cam, void* backup) {
    // Never override 3D Manialink / overlay cameras rendered onto the UI quad
    if (t_overlayDepth > 0 || !vp || !cam) {
        g_origBeginCamRender(vp, cam, backup);
        return;
    }

    // Skip cubemap / environment reflection passes
    void* renderState = nullptr;
    if (SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_RENDER_STATE, &renderState) && renderState) {
        uint32_t face = 6;
        if (SafeReadU32(static_cast<const char*>(renderState) + OFF_RS_CUBEMAP_FACE, &face) && face < 6) {
            g_origBeginCamRender(vp, cam, backup);
            return;
        }
    }

    // Read 3D HUD/overlay flag; Menu/HUD overlay cameras are skipped, while the Map Editor
    // full-screen perspective block-preview overlay camera (farZ >= 100) must use stereo VR pose.
    uint32_t isOverlay3d = 0;
    SafeReadU32(static_cast<const char*>(cam) + OFF_CAM_IS_OVERLAY_3D, &isOverlay3d);

    // Capture original camera state BEFORE calling g_origBeginCamRender so
    // rawFrustum vs effFrustum (FovRect) and InvLoc inside renderState stay exact.
    uint32_t origFovRectEnable = 0;
    SafeReadU32(static_cast<const char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, &origFovRectEnable);

    GmFrustum effFrustum{};
    g_fnCamGetFrustum(cam, &effFrustum);
    GmFrustum rawFrustum = effFrustum;
    if (origFovRectEnable != 0) {
        SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, 0);
        g_fnCamGetFrustum(cam, &rawFrustum);
        SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, origFovRectEnable);
    }

    if (effFrustum.isOrtho != 0 || effFrustum.farZ < 10.0f) {
        g_origBeginCamRender(vp, cam, backup);
        return;
    }

    GmIso4* pLoc = g_fnCamGetLoc(cam);
    if (!pLoc) {
        g_origBeginCamRender(vp, cam, backup);
        return;
    }
    GmIso4 origLoc = *pLoc;

    float vpRect[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
    if (!SafeReadCamViewportRect(cam, vpRect) ||
        !std::isfinite(vpRect[0]) || !std::isfinite(vpRect[1]) ||
        !std::isfinite(vpRect[2]) || !std::isfinite(vpRect[3])) {
        vpRect[0] = -1.0f; vpRect[1] = -1.0f; vpRect[2] = 1.0f; vpRect[3] = 1.0f;
    }

    float fovRect[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
    if (!SafeReadFloat4(static_cast<const char*>(cam) + OFF_CAM_FOV_RECT, fovRect) ||
        !std::isfinite(fovRect[0]) || !std::isfinite(fovRect[1]) ||
        !std::isfinite(fovRect[2]) || !std::isfinite(fovRect[3])) {
        fovRect[0] = -1.0f; fovRect[1] = -1.0f; fovRect[2] = 1.0f; fovRect[3] = 1.0f;
    }

    VRConfig cfg;
    {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        cfg = GetVRConfig();
    }

    const bool fullScreenVp = (vpRect[2] - vpRect[0]) >= 1.8f && (vpRect[3] - vpRect[1]) >= 1.8f;
    if (void* app = g_app.load(std::memory_order_relaxed)) {
        UpdateEditorStateFromApp(app);
    }
    const bool inRace = GameHooks::IsInRace();
    const bool inSm = !inRace && GameHooks::IsInShootMania();
    const int editorKind = (inRace || inSm) ? EDITOR_NONE : GameHooks::GetEditorKind();
    const bool inEditor = !inRace && !inSm && (editorKind != EDITOR_NONE) && cfg.enableEditorVR;
    const bool inMenu = !inRace && !inSm && !inEditor;

    if (isOverlay3d != 0) {
        const bool allowEditor3dOverlay =
            inEditor && effFrustum.isOrtho == 0 && effFrustum.farZ >= 100.0f && fullScreenVp;
        if (!allowEditor3dOverlay) {
            if (!inRace && !g_loggedOverlay3dMenuCam.exchange(true, std::memory_order_relaxed)) {
                LOG("Secondary MenuCam (isOverlay3d=%u): ortho=%u near=%.3f far=%.1f eff=(%.3f,%.3f,%.3f,%.3f)",
                    isOverlay3d, effFrustum.isOrtho, effFrustum.nearZ, effFrustum.farZ,
                    effFrustum.tanLeft, effFrustum.tanRight, effFrustum.tanBottom, effFrustum.tanTop);
            }
            g_origBeginCamRender(vp, cam, backup);
            return;
        }
        if (!g_loggedEditorOverlay3dCam.exchange(true, std::memory_order_relaxed)) {
            LOG("Overriding Editor 3D block/cursor overlay cam (isOverlay3d=%u, near=%.3f, far=%.1f)",
                isOverlay3d, effFrustum.nearZ, effFrustum.farZ);
        }
    }

    if (inMenu) {
        if (effFrustum.farZ >= 100.0f && fullScreenVp) {
            const float spanX = effFrustum.tanRight - effFrustum.tanLeft;
            const float spanY = effFrustum.tanTop - effFrustum.tanBottom;
            if (std::isfinite(effFrustum.tanLeft) && std::isfinite(effFrustum.tanRight) &&
                std::isfinite(effFrustum.tanBottom) && std::isfinite(effFrustum.tanTop) &&
                spanX > 0.1f && spanY > 0.1f) {
                const float aspect = spanX / spanY;
                if (aspect >= 1.2f && aspect <= 2.4f) {
                    const ULONGLONG nowMs = GetTickCount64();
                    if (g_lastMenuPickCam == nullptr || (nowMs - g_lastMenuPickCamMs) > 1000 || cam == g_lastMenuPickCam) {
                        OpenXRManager::Get().UpdateMenuCameraFrustum(
                            effFrustum.tanLeft, effFrustum.tanRight,
                            effFrustum.tanBottom, effFrustum.tanTop);
                    }
                }
            }
            const Vec3 origLeft = Normalize({ origLoc.xx, origLoc.yx, origLoc.zx }, { 1.0f, 0.0f, 0.0f });
            const Vec3 origDir  = Normalize({ origLoc.xz, origLoc.yz, origLoc.zz }, { 0.0f, 0.0f, 1.0f });
            LogMenuCamIfChanged(rawFrustum, effFrustum, origFovRectEnable, fovRect, vpRect,
                                origDir.y, origLeft.y);
        } else if (effFrustum.farZ >= 10.0f) {
            if (!g_loggedSecondaryMenuCam.exchange(true, std::memory_order_relaxed)) {
                LOG("Secondary MenuCam (fullScreen=%d, far=%.1f): vpRect=(%.2f,%.2f,%.2f,%.2f) eff=(%.3f,%.3f,%.3f,%.3f)",
                    fullScreenVp ? 1 : 0, effFrustum.farZ,
                    vpRect[0], vpRect[1], vpRect[2], vpRect[3],
                    effFrustum.tanLeft, effFrustum.tanRight, effFrustum.tanBottom, effFrustum.tanTop);
            }
            if (!fullScreenVp) {
                g_origBeginCamRender(vp, cam, backup);
                return;
            }
        }
    } else if (inRace || inEditor || inSm) {
        if (!fullScreenVp) {
            g_origBeginCamRender(vp, cam, backup);
            return;
        }
    }

    if (t_rearMirrorPass) {
        if (!inRace || !fullScreenVp) {
            g_origBeginCamRender(vp, cam, backup);
            return;
        }
        GmIso4 chassis{};
        bool chassisFresh = false;
        {
            std::lock_guard<std::mutex> lock(g_chassisMutex);
            if (g_carChassisMs != 0 && (GetTickCount64() - g_carChassisMs) < 250) {
                chassis = g_carChassis;
                chassisFresh = true;
            }
        }
        if (!chassisFresh || !OpenXRManager::Get().IsStereoOverrideActive()) {
            g_origBeginCamRender(vp, cam, backup);
            return;
        }

        const Vec3 carLeft = Normalize({ chassis.xx, chassis.yx, chassis.zx }, { 1.0f, 0.0f, 0.0f });
        const Vec3 carUp   = Normalize({ chassis.xy, chassis.yy, chassis.zy }, { 0.0f, 1.0f, 0.0f });
        const Vec3 carDir  = Normalize({ chassis.xz, chassis.yz, chassis.zz }, { 0.0f, 0.0f, 1.0f });
        const Vec3 carPos  = { chassis.tx, chassis.ty, chassis.tz };

        constexpr float kMirrorDeg2Rad = 0.0174532925f;
        const float pitchRad = std::clamp(cfg.mirrorCamPitchDeg, -30.0f, 30.0f) * kMirrorDeg2Rad;
        Vec3 mirDir  = Normalize((carDir * -std::cos(pitchRad)) + (carUp * std::sin(pitchRad)), { 0.0f, 0.0f, -1.0f });
        Vec3 mirLeft = Normalize({ -carLeft.x, -carLeft.y, -carLeft.z }, { -1.0f, 0.0f, 0.0f });
        Vec3 mirUp   = Normalize(Cross(mirDir, mirLeft), carUp);
        mirLeft      = Normalize(Cross(mirUp, mirDir), mirLeft);
        const float camX = std::clamp(cfg.mirrorCamOffX, -1.5f, 1.5f);
        const float camY = std::clamp(cfg.mirrorCamOffY, -1.2f, 2.5f);
        const float camZ = std::clamp(cfg.mirrorCamOffZ, -3.5f, 2.5f);
        const Vec3 mirPos = carPos
            + (carLeft * (-camX))
            + (carUp   * (cfg.cockpitHeight + 0.42f + camY))
            + (carDir  * (-0.55f + camZ));

        GmIso4 mirLoc{};
        mirLoc.xx = mirLeft.x; mirLoc.xy = mirUp.x; mirLoc.xz = mirDir.x;
        mirLoc.yx = mirLeft.y; mirLoc.yy = mirUp.y; mirLoc.yz = mirDir.y;
        mirLoc.zx = mirLeft.z; mirLoc.zy = mirUp.z; mirLoc.zz = mirDir.z;
        mirLoc.tx = mirPos.x;  mirLoc.ty = mirPos.y;  mirLoc.tz = mirPos.z;

        GmFrustum mirFrustum = rawFrustum;
        mirFrustum.isOrtho   = 0;
        mirFrustum.tanLeft   = -0.680f;
        mirFrustum.tanRight  =  0.680f;
        mirFrustum.tanBottom = -0.255f;
        mirFrustum.tanTop    =  0.255f;
        mirFrustum.nearZ     =  0.25f;

        if (t_depth >= kMaxOverrideDepth) {
            g_origBeginCamRender(vp, cam, backup);
            return;
        }
        t_stack[t_depth++] = {
            vp, cam, backup,
            origLoc, rawFrustum, origFovRectEnable,
            effFrustum, mirFrustum,
            mirLeft, mirUp, mirDir, mirPos,
            mirLeft, mirUp, mirDir, mirPos,
            false, false, 1.0f,
            { 0.0f, 0.0f, 0.0f }, 0.0f,
            false, 0.0f, 0.0f, 0.0f, 0.0f,
            false, {}, {}, {}, {}
        };

        g_fnCamSetLoc(cam, &mirLoc, 0);
        g_fnCamSetFrustum(cam, &mirFrustum);
        SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, 0);
        g_origBeginCamRender(vp, cam, backup);
        g_fnCamSetFrustum(cam, &mirFrustum);
        SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, 0);

        if (!g_loggedFirstRearMirror.exchange(true, std::memory_order_relaxed)) {
            LOG("First [EXP] Virtual 3D Rearview Mirror render pass active (pos=(%.2f,%.2f,%.2f))",
                mirPos.x, mirPos.y, mirPos.z);
        }
        return;
    }

    if (isOverlay3d == 0 && fullScreenVp && renderState) {
        uint32_t rsFlags = 0;
        if (SafeReadU32(static_cast<const char*>(renderState) + 0x20, &rsFlags)) {
            uint32_t zm = (rsFlags >> 11) & 3u;
            if (zm == 1u || zm == 2u) {
                g_lastSceneZMode.store(zm, std::memory_order_relaxed);
            }
        }
        g_lastSceneNearZ.store(rawFrustum.nearZ, std::memory_order_relaxed);
        g_lastSceneFarZ.store(rawFrustum.farZ, std::memory_order_relaxed);
        if (std::isfinite(origLoc.tx) && std::isfinite(origLoc.ty) && std::isfinite(origLoc.tz)) {
            g_lastWorldCamX.store(origLoc.tx, std::memory_order_relaxed);
            g_lastWorldCamY.store(origLoc.ty, std::memory_order_relaxed);
            g_lastWorldCamZ.store(origLoc.tz, std::memory_order_relaxed);
            g_lastWorldCamValid.store(true, std::memory_order_relaxed);
        }
    }

    OpenXRManager::Get().NotifyWorldRendered();

    if (!OpenXRManager::Get().IsStereoOverrideActive()) {
        g_origBeginCamRender(vp, cam, backup);
        return;
    }

    uint32_t eyeIdx = 0;
    XrPosef eyePose{};
    XrFovf eyeFov{};
    XrVector3f headPos{};
    XrVector3f recenterPos{};
    float recenterYaw = 0.0f;
    if (!OpenXRManager::Get().GetEyeRenderData(eyeIdx, eyePose, eyeFov, headPos, recenterPos, recenterYaw)) {
        g_origBeginCamRender(vp, cam, backup);
        return;
    }

    const bool inPhoto = !inSm && g_photoModeActive.load(std::memory_order_relaxed) && GameHooks::IsSpectatorOrReplay();
    const bool inTabletop = !inSm && !inPhoto && cfg.enableTabletopReplay && GameHooks::IsTabletopDioramaActive();
    float effScale = inEditor
        ? (cfg.worldScale * (editorKind == EDITOR_MAP ? cfg.editorMapWorldScale : 1.0f))
        : cfg.worldScale;
    if (inTabletop) {
        effScale = cfg.worldScale * std::clamp(cfg.tabletopReplayScale, 2.0f, 40.0f);
    }

    GmIso4 baseLoc = origLoc;
    float baseLat = 0.0f;
    float baseHeight = 0.0f;
    float baseFwd = 0.0f;
    bool smAnchorPreAligned = false;
    bool smHasBodyUp = false;
    Vec3 smBodyUp{ 0.0f, 1.0f, 0.0f };

    GmIso4 cachedChassis{};
    bool cachedChassisFresh = false;
    if (inRace || inTabletop) {
        std::lock_guard<std::mutex> lock(g_chassisMutex);
        if (g_carChassisMs != 0 && (GetTickCount64() - g_carChassisMs) < 250) {
            cachedChassis = g_carChassis;
            cachedChassisFresh = true;
        }
    }

    if (inTabletop) {
        baseLoc = cachedChassisFresh ? cachedChassis : origLoc;
    } else if (inRace && cfg.presetIndex >= 0 && cfg.presetIndex <= 3) {
        if (cachedChassisFresh) {
            baseLoc = cachedChassis;
            if (cfg.presetIndex == 0) { // Cockpit LHD
                baseLat = cfg.cockpitLateral;
                baseHeight = cfg.cockpitHeight;
                baseFwd = cfg.cockpitForward;
            } else if (cfg.presetIndex == 1) { // Cockpit RHD
                baseLat = -cfg.cockpitLateral;
                baseHeight = cfg.cockpitHeight;
                baseFwd = cfg.cockpitForward;
            } else if (cfg.presetIndex == 2) { // Cockpit Center
                baseLat = 0.0f;
                baseHeight = cfg.cockpitHeight;
                baseFwd = cfg.cockpitForward;
            } else { // Hood / Bonnet
                baseLat = 0.0f;
                baseHeight = cfg.hoodHeight;
                baseFwd = cfg.hoodForward;
            }
        }
    } else if (inSm) {
        ShootManiaLiveState smState{};
        if (GameHooks::GetShootManiaLiveState(smState)) {
            if (!g_loggedFirstOverrideSm.exchange(true, std::memory_order_relaxed)) {
                LOG("First ShootMania VR BeginCamRender (1stPerson=%d, hasCharVis=%d, aimMode=%d)",
                    smState.inFirstPerson ? 1 : 0, smState.hasCharVis ? 1 : 0, cfg.smAimMode);
            }
            if (smState.hasCharVis) {
                void* cvPtr = nullptr;
                float cvPos[3] = { 0.0f, 0.0f, 0.0f };
                float cvEyeH = 1.62f;
                float cvBodyQ[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                {
                    std::lock_guard<std::mutex> lock(g_smMutex);
                    cvPtr = g_smLocalCharVis;
                    cvPos[0] = g_smLastCharPos[0];
                    cvPos[1] = g_smLastCharPos[1];
                    cvPos[2] = g_smLastCharPos[2];
                    cvEyeH   = g_smLastCharEyeHeight;
                    cvBodyQ[0] = g_smLastCharBodyQuat[0];
                    cvBodyQ[1] = g_smLastCharBodyQuat[1];
                    cvBodyQ[2] = g_smLastCharBodyQuat[2];
                    cvBodyQ[3] = g_smLastCharBodyQuat[3];
                    g_smLastEffScale = effScale;
                }
                float livePos[3] = {};
                float liveEyeH = 1.62f;
                float liveBodyQ[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                if (cvPtr && SafeReadCharVisPosEye(cvPtr, livePos, &liveEyeH, liveBodyQ)) {
                    cvPos[0] = livePos[0];
                    cvPos[1] = livePos[1];
                    cvPos[2] = livePos[2];
                    cvEyeH   = liveEyeH;
                    cvBodyQ[0] = liveBodyQ[0];
                    cvBodyQ[1] = liveBodyQ[1];
                    cvBodyQ[2] = liveBodyQ[2];
                    cvBodyQ[3] = liveBodyQ[3];
                }
                const Mat3 smBodyR = Mat3FromQuat({ cvBodyQ[0], cvBodyQ[1], cvBodyQ[2], cvBodyQ[3] });
                smBodyUp = Normalize({ smBodyR.m[0][1], smBodyR.m[1][1], smBodyR.m[2][1] }, { 0.0f, 1.0f, 0.0f });
                smHasBodyUp = true;
                if (smState.inFirstPerson) {
                    const Vec3 eyeOffW = MulMat3Vec(smBodyR, { 0.0f, cvEyeH, 0.0f });
                    baseLoc.tx = cvPos[0] + eyeOffW.x;
                    baseLoc.ty = cvPos[1] + eyeOffW.y;
                    baseLoc.tz = cvPos[2] + eyeOffW.z;
                }
                if (cfg.smAimMode != SM_AIM_CLASSIC) {
                    const float cy = std::cos(smState.playspaceYaw);
                    const float sy = std::sin(smState.playspaceYaw);
                    const Mat3 localYawR{ {
                        {  cy, 0.0f, sy },
                        { 0.0f, 1.0f, 0.0f },
                        { -sy, 0.0f, cy }
                    } };
                    const Mat3 anchorR = MulMat3(smBodyR, localYawR);
                    baseLoc.xx = anchorR.m[0][0]; baseLoc.xy = anchorR.m[0][1]; baseLoc.xz = anchorR.m[0][2];
                    baseLoc.yx = anchorR.m[1][0]; baseLoc.yy = anchorR.m[1][1]; baseLoc.yz = anchorR.m[1][2];
                    baseLoc.zx = anchorR.m[2][0]; baseLoc.zy = anchorR.m[2][1]; baseLoc.zz = anchorR.m[2][2];
                    smAnchorPreAligned = true;
                }
            }
        }
    }

    Vec3 carLeft = Normalize({ baseLoc.xx, baseLoc.yx, baseLoc.zx }, { 1.0f, 0.0f, 0.0f });
    Vec3 carUp   = Normalize({ baseLoc.xy, baseLoc.yy, baseLoc.zy }, { 0.0f, 1.0f, 0.0f });
    Vec3 carDir  = Normalize({ baseLoc.xz, baseLoc.yz, baseLoc.zz }, { 0.0f, 0.0f, 1.0f });
    Vec3 carPos  = { baseLoc.tx, baseLoc.ty, baseLoc.tz };

    Vec3 anchorLeft = carLeft;
    Vec3 anchorUp   = carUp;
    Vec3 anchorDir  = carDir;
    Vec3 seatPos    = carPos;

    if (inPhoto) {
        const Vec3 worldUp{ 0.0f, 1.0f, 0.0f };
        float px = origLoc.tx, py = origLoc.ty, pz = origLoc.tz;
        float pyaw = 0.0f;
        {
            std::lock_guard<std::mutex> pl(g_photoCamMutex);
            if (!g_photoCamSeeded) {
                g_photoCamPos[0] = origLoc.tx;
                g_photoCamPos[1] = origLoc.ty;
                g_photoCamPos[2] = origLoc.tz;
                g_photoCamYaw = std::atan2(origLoc.xz, origLoc.zz);
                g_photoCamSeeded = true;
            }
            px = g_photoCamPos[0];
            py = g_photoCamPos[1];
            pz = g_photoCamPos[2];
            pyaw = g_photoCamYaw;
        }
        const float cy = std::cos(pyaw);
        const float sy = std::sin(pyaw);
        anchorDir  = { sy, 0.0f, cy };
        anchorLeft = { cy, 0.0f, -sy };
        anchorUp   = worldUp;
        seatPos    = { px, py, pz };
    } else if (inTabletop) {
        const Vec3 worldUp{ 0.0f, 1.0f, 0.0f };
        Vec3 flatBaseDir = Normalize({ carDir.x, 0.0f, carDir.z }, { 0.0f, 0.0f, 1.0f });
        Vec3 flatBaseLeft = Normalize(Cross(worldUp, flatBaseDir), { 1.0f, 0.0f, 0.0f });

        float panX = 0.0f, panY = 0.0f, panZ = 0.0f, yaw = 0.0f, pitch = -0.48f;
        Vec3 tableFocus = carPos;
        {
            std::lock_guard<std::mutex> lock(g_tabletopMutex);
            panX = g_tabletopPan[0];
            panY = g_tabletopPan[1];
            panZ = g_tabletopPan[2];
            yaw  = g_tabletopYaw;
            pitch = g_tabletopPitch;

            const ULONGLONG nowMs = GetTickCount64();
            if (cachedChassisFresh) {
                const float dx = carPos.x - g_tabletopSmoothTarget[0];
                const float dy = carPos.y - g_tabletopSmoothTarget[1];
                const float dz = carPos.z - g_tabletopSmoothTarget[2];
                const float distSq = dx * dx + dy * dy + dz * dz;
                if (!g_tabletopHasSmoothTarget || distSq > 625.0f) {
                    g_tabletopSmoothTarget[0] = carPos.x;
                    g_tabletopSmoothTarget[1] = carPos.y;
                    g_tabletopSmoothTarget[2] = carPos.z;
                    g_tabletopHasSmoothTarget = true;
                } else if (nowMs != g_tabletopLastFrameMs) {
                    const float dt = (g_tabletopLastFrameMs != 0 && nowMs > g_tabletopLastFrameMs)
                        ? std::clamp(static_cast<float>(nowMs - g_tabletopLastFrameMs) / 1000.0f, 0.001f, 0.05f)
                        : 0.011f;
                    const float alpha = 1.0f - std::exp(-5.0f * dt);
                    g_tabletopSmoothTarget[0] += dx * alpha;
                    g_tabletopSmoothTarget[1] += dy * alpha;
                    g_tabletopSmoothTarget[2] += dz * alpha;
                }
                g_tabletopLastFrameMs = nowMs;
                tableFocus = { g_tabletopSmoothTarget[0], g_tabletopSmoothTarget[1], g_tabletopSmoothTarget[2] };
            } else {
                tableFocus = carPos + flatBaseDir * (1.35f * effScale);
            }
        }

        const float cy = std::cos(yaw);
        const float sy = std::sin(yaw);
        const Vec3 yawDir  = Normalize((flatBaseDir * cy) + (flatBaseLeft * sy), flatBaseDir);
        const Vec3 yawLeft = Normalize(Cross(worldUp, yawDir), flatBaseLeft);

        const float cp = std::cos(pitch);
        const float sp = std::sin(pitch);
        anchorDir  = Normalize((yawDir * cp) + (worldUp * sp), yawDir);
        anchorLeft = yawLeft;
        anchorUp   = Normalize(Cross(anchorDir, anchorLeft), worldUp);

        seatPos = tableFocus
                + (yawLeft * (-panX))
                + (worldUp * panY)
                + (yawDir  * panZ)
                - (anchorDir * (1.20f * effScale));

        if (!g_loggedFirstTabletop.exchange(true, std::memory_order_relaxed)) {
            LOG("First Tabletop Diorama VR Replay active (scale=%.1fx, chassisFresh=%d)",
                effScale, cachedChassisFresh ? 1 : 0);
        }
    } else {
        if (!inRace) {
            if (!smAnchorPreAligned) {
                Vec3 refUp = (inSm && smHasBodyUp) ? smBodyUp : Vec3{ 0.0f, 1.0f, 0.0f };
                Vec3 flatLeft = Cross(refUp, carDir);
                if (LenSq(flatLeft) > 1e-4f) {
                    anchorDir  = carDir;
                    anchorLeft = Normalize(flatLeft, carLeft);
                    anchorUp   = Normalize(Cross(anchorDir, anchorLeft), carUp);
                }
            }
        } else if (cfg.horizonLock > 0.001f) {
            Vec3 flatDir{ carDir.x, 0.0f, carDir.z };
            float flatLen = std::sqrt(LenSq(flatDir));
            if (flatLen > 0.1f && carUp.y > 0.05f) {
                float upFactor = cfg.adaptiveHorizon
                    ? std::pow(std::clamp((carUp.y - 0.15f) / 0.55f, 0.0f, 1.0f), 2.0f)
                    : std::clamp((carUp.y - 0.05f) / 0.45f, 0.0f, 1.0f);
                float dirFactor = cfg.adaptiveHorizon
                    ? std::pow(std::clamp((flatLen - 0.15f) / 0.45f, 0.0f, 1.0f), 2.0f)
                    : std::clamp((flatLen - 0.1f) / 0.3f, 0.0f, 1.0f);
                float effLock = cfg.horizonLock * dirFactor * upFactor;

                Vec3 horizDir{ flatDir.x / flatLen, 0.0f, flatDir.z / flatLen };
                Vec3 horizUp{ 0.0f, 1.0f, 0.0f };
                anchorDir = Normalize(LerpVec(carDir, horizDir, effLock), carDir);
                anchorUp  = Normalize(LerpVec(carUp, horizUp, effLock), carUp);
                Vec3 crossL = Cross(anchorUp, anchorDir);
                if (LenSq(crossL) > 1e-4f) {
                    anchorLeft = Normalize(crossL, carLeft);
                    anchorUp   = Normalize(Cross(anchorDir, anchorLeft), carUp);
                } else {
                    anchorLeft = carLeft;
                    anchorUp   = carUp;
                    anchorDir  = carDir;
                }
            }
        }

        float gLat = 0.0f, gVert = 0.0f, gLon = 0.0f, apexYaw = 0.0f;
        if (inRace && !inEditor && cfg.presetIndex >= 0 && cfg.presetIndex <= 3 &&
            (cfg.gForceHeadStrength > 0.001f || cfg.lookToApexStrength > 0.001f)) {
            std::lock_guard<std::mutex> lock(g_telemetryMutex);
            if (g_vehicleTelemetry.valid && g_vehicleTelemetryMs != 0 &&
                (GetTickCount64() - g_vehicleTelemetryMs) < 250) {
                if (cfg.gForceHeadStrength > 0.001f) {
                    gLat  = g_vehicleTelemetry.gForceLatM;
                    gVert = g_vehicleTelemetry.gForceVertM;
                    gLon  = g_vehicleTelemetry.gForceLonM;
                }
                if (cfg.lookToApexStrength > 0.001f) {
                    apexYaw = g_vehicleTelemetry.lookToApexYawRad;
                }
            }
        }

        if (std::fabs(apexYaw) > 1e-4f) {
            const float cA = std::cos(apexYaw);
            const float sA = std::sin(apexYaw);
            const Vec3 oldDir  = anchorDir;
            const Vec3 oldLeft = anchorLeft;
            anchorDir  = Normalize((oldDir * cA) + (oldLeft * sA), oldDir);
            anchorLeft = Normalize(Cross(anchorUp, anchorDir), oldLeft);
        }

        seatPos = (inRace || inSm)
            ? (carPos + (carLeft * (baseLat - cfg.offsetX + gLat)) +
                        (carUp   * (baseHeight + cfg.offsetY + gVert)) +
                        (carDir  * (baseFwd + cfg.offsetZ + gLon)))
            : carPos;
    }

    // Seated recenter rotation around +Y in OpenXR space
    Quat unyaw{ 0.0f, std::sin(-0.5f * recenterYaw), 0.0f, std::cos(-0.5f * recenterYaw) };
    Vec3 relPosXR{};
    if (inRace || inEditor || inSm) {
        // Scale IPD around center head position in OpenXR tracking space
        Vec3 scaledEyeXR{
            headPos.x + (eyePose.position.x - headPos.x) * cfg.ipdScale,
            headPos.y + (eyePose.position.y - headPos.y) * cfg.ipdScale,
            headPos.z + (eyePose.position.z - headPos.z) * cfg.ipdScale
        };
        relPosXR = RotateVec(unyaw, {
            scaledEyeXR.x - recenterPos.x,
            scaledEyeXR.y - recenterPos.y,
            scaledEyeXR.z - recenterPos.z
        });
    } else {
        // Pin Menu head-center to origLoc.t (zero recenter translation drift against
        // near-camera 3D panels) and scale pure eye IPD to match D=3.6m UI quad stereo.
        constexpr float kMenuIpdScale = 0.15f;
        Vec3 eyeOnlyXR{
            (eyePose.position.x - headPos.x) * cfg.ipdScale * kMenuIpdScale,
            (eyePose.position.y - headPos.y) * cfg.ipdScale * kMenuIpdScale,
            (eyePose.position.z - headPos.z) * cfg.ipdScale * kMenuIpdScale
        };
        relPosXR = RotateVec(unyaw, eyeOnlyXR);
    }

    Quat eyeQ = NormalizeQuat({
        eyePose.orientation.x, eyePose.orientation.y, eyePose.orientation.z, eyePose.orientation.w
    });
    Quat relQuatXR = NormalizeQuat(MulQuat(unyaw, eyeQ));

    // Convert OpenXR (+X Right, +Y Up, -Z Fwd) -> GameBox (+X Left, +Y Up, +Z Fwd)
    Vec3 pTM = Vec3{ -relPosXR.x, relPosXR.y, -relPosXR.z } * effScale;
    Quat qTM = NormalizeQuat({ -relQuatXR.x, relQuatXR.y, -relQuatXR.z, relQuatXR.w });

    Vec3 worldPos = seatPos + (anchorLeft * pTM.x) + (anchorUp * pTM.y) + (anchorDir * pTM.z);

    Vec3 localLeft = RotateVec(qTM, { 1.0f, 0.0f, 0.0f });
    Vec3 localUp   = RotateVec(qTM, { 0.0f, 1.0f, 0.0f });
    Vec3 localDir  = RotateVec(qTM, { 0.0f, 0.0f, 1.0f });

    Vec3 worldLeft = Normalize((anchorLeft * localLeft.x) + (anchorUp * localLeft.y) + (anchorDir * localLeft.z), anchorLeft);
    Vec3 worldUp   = Normalize((anchorLeft * localUp.x)   + (anchorUp * localUp.y)   + (anchorDir * localUp.z),   anchorUp);
    Vec3 worldDir  = Normalize((anchorLeft * localDir.x)  + (anchorUp * localDir.y)  + (anchorDir * localDir.z),  anchorDir);

    if (inEditor) {
        std::lock_guard<std::mutex> lock(g_editorCamMutex);
        g_lastEdCamLeft = anchorLeft;
        g_lastEdCamFwd  = anchorDir;
        g_hasEditorCamFrame = true;
    }
    if (inSm) {
        std::lock_guard<std::mutex> dl(g_smDirMutex);
        g_smLiveCamFwdW[0]  = worldDir.x;
        g_smLiveCamFwdW[1]  = worldDir.y;
        g_smLiveCamFwdW[2]  = worldDir.z;
        g_smLiveCamLeftW[0] = worldLeft.x;
        g_smLiveCamLeftW[1] = worldLeft.y;
        g_smLiveCamLeftW[2] = worldLeft.z;
    }

    GmIso4 vrLoc{};
    vrLoc.xx = worldLeft.x; vrLoc.xy = worldUp.x; vrLoc.xz = worldDir.x;
    vrLoc.yx = worldLeft.y; vrLoc.yy = worldUp.y; vrLoc.yz = worldDir.y;
    vrLoc.zx = worldLeft.z; vrLoc.zy = worldUp.z; vrLoc.zz = worldDir.z;
    vrLoc.tx = worldPos.x;  vrLoc.ty = worldPos.y;  vrLoc.tz = worldPos.z;

    GmFrustum vrFrustum = rawFrustum;
    vrFrustum.isOrtho   = 0;
    // GameBox view space has +X = Left and ShaderProj (0x5EB080) negates X into D3D11 NDC:
    // D3D11 right edge (+1) maps to viewX/viewZ = tanLeft (-tan(angleRight)),
    // D3D11 left  edge (-1) maps to viewX/viewZ = tanRight (-tan(angleLeft)).
    vrFrustum.tanLeft   = -std::tan(eyeFov.angleRight);
    vrFrustum.tanRight  = -std::tan(eyeFov.angleLeft);
    vrFrustum.tanBottom = std::tan(eyeFov.angleDown);
    vrFrustum.tanTop    = std::tan(eyeFov.angleUp);
    vrFrustum.nearZ     = inTabletop
        ? std::clamp(cfg.nearZ * std::sqrt(std::clamp(cfg.tabletopReplayScale, 1.0f, 40.0f)), 0.05f, 1.0f)
        : std::clamp(cfg.nearZ, 0.01f, 0.5f);

    if (t_depth >= kMaxOverrideDepth) {
        uint32_t warnIdx = g_leakedStackLogCount.fetch_add(1, std::memory_order_relaxed);
        if (warnIdx < 5 || (warnIdx % 300) == 0) {
            LOG("WARNING: CamOverride stack full (%d/%d); skipping VR override for cam=%p",
                t_depth, kMaxOverrideDepth, cam);
        }
        g_origBeginCamRender(vp, cam, backup);
        return;
    }

    t_stack[t_depth++] = {
        vp, cam, backup,
        origLoc, rawFrustum, origFovRectEnable,
        effFrustum, vrFrustum,
        anchorLeft, anchorUp, anchorDir, seatPos,
        worldLeft, worldUp, worldDir, worldPos,
        inMenu, inEditor, effScale,
        { recenterPos.x, recenterPos.y, recenterPos.z }, recenterYaw,
        false, 0.0f, 0.0f, 0.0f, 0.0f,
        false, {}, {}, {}, {}
    };

    if (inEditor && isOverlay3d == 0 &&
        (editorKind == EDITOR_PAINTER || editorKind == EDITOR_MESH || editorKind == EDITOR_ITEM_VEHICLE) &&
        OpenXRManager::Get().IsEditorWorldPickActive()) {
        Vec3 unusedPosW{}, unusedDirW{};
        GmIso4 unusedLoc{};
        ComputeEditorCtrlWorldFrame(t_stack[t_depth - 1], unusedPosW, unusedDirW, unusedLoc);
    }

    // Apply VR pose/frustum BEFORE BeginCamRender so renderState+0x824/0x854 receive vrInvLoc
    g_fnCamSetLoc(cam, &vrLoc, 0);
    g_fnCamSetFrustum(cam, &vrFrustum);
    SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, 0);

    g_origBeginCamRender(vp, cam, backup);

    // Re-apply frustum & FovRectEnable=0 after BeginCamRender so 0x5D1070 aspect scaling cannot distort OpenXR FOV
    g_fnCamSetFrustum(cam, &vrFrustum);
    SafeWriteU32(static_cast<char*>(cam) + OFF_CAM_FOV_RECT_ENABLE, 0);

    if (isOverlay3d == 0 && fullScreenVp) {
        if (renderState) {
            uint32_t rsFlags = 0;
            if (SafeReadU32(static_cast<const char*>(renderState) + 0x20, &rsFlags)) {
                uint32_t zm = (rsFlags >> 11) & 3u;
                if (zm == 1u || zm == 2u) {
                    g_lastSceneZMode.store(zm, std::memory_order_relaxed);
                }
            }
        }
        g_lastSceneNearZ.store(vrFrustum.nearZ, std::memory_order_relaxed);
        g_lastSceneFarZ.store(vrFrustum.farZ, std::memory_order_relaxed);
        if (std::isfinite(seatPos.x) && std::isfinite(seatPos.y) && std::isfinite(seatPos.z)) {
            g_lastWorldCamX.store(seatPos.x, std::memory_order_relaxed);
            g_lastWorldCamY.store(seatPos.y, std::memory_order_relaxed);
            g_lastWorldCamZ.store(seatPos.z, std::memory_order_relaxed);
            g_lastWorldCamValid.store(true, std::memory_order_relaxed);
        }
    }

    if (inRace) {
        if (!g_loggedFirstOverrideRace.exchange(true, std::memory_order_relaxed)) {
            LOG("First 6DoF VR stereo camera override applied (mode=Race, eye=%u, near=%.3f, far=%.1f)",
                eyeIdx, rawFrustum.nearZ, rawFrustum.farZ);
        }
    } else if (inEditor) {
        if (!g_loggedFirstOverrideEditor.exchange(true, std::memory_order_relaxed)) {
            LOG("First 6DoF VR stereo camera override applied (mode=Editor, kind=%d, scale=%.2f, eye=%u, near=%.3f, far=%.1f)",
                editorKind, effScale, eyeIdx, rawFrustum.nearZ, rawFrustum.farZ);
        }
    } else {
        if (!g_loggedFirstOverrideMenu.exchange(true, std::memory_order_relaxed)) {
            LOG("First 6DoF VR stereo camera override applied (mode=Menu, eye=%u, near=%.3f, far=%.1f)",
                eyeIdx, rawFrustum.nearZ, rawFrustum.farZ);
        }
    }

    OpenXRManager::Get().NotifyEyeRendered(eyeIdx);
}

void __fastcall Hooked_EndCamRender(void* vp, void* cam, void* backup) {
    g_origEndCamRender(vp, cam, backup);

    CamOverrideEntry popped{};
    bool found = false;
    if (t_depth > 0 && t_stack[t_depth - 1].cam == cam && t_stack[t_depth - 1].vp == vp) {
        popped = t_stack[--t_depth];
        found = true;
    } else if (t_depth > 0) {
        // Fallback linear scan if nested out of order
        for (int i = t_depth - 1; i >= 0; --i) {
            if (t_stack[i].cam == cam && t_stack[i].vp == vp) {
                popped = t_stack[i];
                for (int j = i; j < t_depth - 1; ++j) t_stack[j] = t_stack[j + 1];
                --t_depth;
                found = true;
                break;
            }
        }
    }

    if (found) {
        if (popped.isEditorOverride && popped.hasEditorWorldPick && vp) {
            void* vpPicker = nullptr;
            if (SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_PICKER, &vpPicker) && vpPicker) {
                uint32_t hasHit = 0;
                float hitW[3] = {};
                if (SafeReadPickerHit(vpPicker, &hasHit, hitW) && hasHit != 0 &&
                    std::isfinite(hitW[0]) && std::isfinite(hitW[1]) && std::isfinite(hitW[2])) {
                    Vec3 d{
                        hitW[0] - popped.edCtrlPosW.x,
                        hitW[1] - popped.edCtrlPosW.y,
                        hitW[2] - popped.edCtrlPosW.z
                    };
                    float distW = std::sqrt(LenSq(d));
                    if (std::isfinite(distW)) {
                        float distXR = distW / std::max(popped.editorScale, 0.001f);
                        OpenXRManager::Get().ReportEditorWorldPickHit(true, distXR);
                    } else {
                        OpenXRManager::Get().ReportEditorWorldPickHit(false, 0.0f);
                    }
                } else {
                    OpenXRManager::Get().ReportEditorWorldPickHit(false, 0.0f);
                }
            }
        }
        RestoreCameraEntryState(popped);
    }
}

void ApplyMenuDecouplePickRay(CamOverrideEntry* entry, void* cam, void* renderState, void* vpPicker,
                              bool updateMenuFrustum) {
    float origPickNDC[2] = {};
    if (!SafeReadFloat2(static_cast<const char*>(renderState) + OFF_RS_PICK_NDC, origPickNDC) ||
        !std::isfinite(origPickNDC[0]) || !std::isfinite(origPickNDC[1])) {
        return;
    }

    const float effSpanX = entry->effFrustum.tanRight - entry->effFrustum.tanLeft;
    const float effSpanY = entry->effFrustum.tanTop   - entry->effFrustum.tanBottom;
    const float vrSpanX  = entry->vrFrustum.tanRight  - entry->vrFrustum.tanLeft;
    const float vrSpanY  = entry->vrFrustum.tanTop    - entry->vrFrustum.tanBottom;
    if (!std::isfinite(effSpanX) || !std::isfinite(effSpanY) ||
        !std::isfinite(vrSpanX)  || !std::isfinite(vrSpanY)  ||
        effSpanX <= 1e-4f || effSpanY <= 1e-4f ||
        vrSpanX  <= 1e-4f || vrSpanY  <= 1e-4f) {
        return;
    }

    const float origTanX = entry->effFrustum.tanLeft   + 0.5f * (origPickNDC[0] + 1.0f) * effSpanX;
    const float origTanY = entry->effFrustum.tanBottom + 0.5f * (origPickNDC[1] + 1.0f) * effSpanY;

    const ULONGLONG nowMs = GetTickCount64();
    g_lastMenuPickCam = cam;
    g_lastMenuPickCamMs = nowMs;
    if (updateMenuFrustum) {
        OpenXRManager::Get().UpdateMenuCameraFrustum(
            entry->effFrustum.tanLeft, entry->effFrustum.tanRight,
            entry->effFrustum.tanBottom, entry->effFrustum.tanTop);
    }

    entry->hasSavedOrigPickRay = true;
    entry->hasEditorWorldPick = false;
    entry->origPickNdcX = origPickNDC[0];
    entry->origPickNdcY = origPickNDC[1];
    entry->origPickTanX = origTanX;
    entry->origPickTanY = origTanY;

    g_hasLastMenuOrigPick = true;
    g_lastMenuOrigPickNdcX = origPickNDC[0];
    g_lastMenuOrigPickNdcY = origPickNDC[1];
    g_lastMenuOrigPickTanX = origTanX;
    g_lastMenuOrigPickTanY = origTanY;
    g_lastMenuOrigPickMs = nowMs;

    // 3D Manialink overlays (0x5B9A90) transform camPicker (cam + 0x288) by origLoc (restored by EndCamRender),
    // so camPicker must keep the un-rotated origLoc ray even when the headset looks away (>90 deg).
    RestoreCamPickerOrigRay(cam, origPickNDC[0], origPickNDC[1], origTanX, origTanY);

    const Vec3 vWorld = (entry->anchorLeft * origTanX) + (entry->anchorUp * origTanY) + entry->anchorDir;
    const Vec3 vVr{
        Dot(entry->vrLeft, vWorld),
        Dot(entry->vrUp,   vWorld),
        Dot(entry->vrDir,  vWorld)
    };

    if (!std::isfinite(vVr.x) || !std::isfinite(vVr.y) || !std::isfinite(vVr.z) || vVr.z <= 0.05f) {
        SafeWriteU32(static_cast<char*>(renderState) + OFF_RS_PICK_VALID, 0);
        return;
    }

    const float vrTanX = vVr.x / vVr.z;
    const float vrTanY = vVr.y / vVr.z;
    const float vrPickNdcX = 2.0f * (vrTanX - entry->vrFrustum.tanLeft)   / vrSpanX - 1.0f;
    const float vrPickNdcY = 2.0f * (vrTanY - entry->vrFrustum.tanBottom) / vrSpanY - 1.0f;

    const Vec3 deltaW{
        entry->anchorPos.x - entry->vrPos.x,
        entry->anchorPos.y - entry->vrPos.y,
        entry->anchorPos.z - entry->vrPos.z
    };
    const Vec3 originVr{
        Dot(entry->vrLeft, deltaW),
        Dot(entry->vrUp,   deltaW),
        Dot(entry->vrDir,  deltaW)
    };

    if (!std::isfinite(vrPickNdcX) || !std::isfinite(vrPickNdcY) ||
        !std::isfinite(originVr.x) || !std::isfinite(originVr.y) || !std::isfinite(originVr.z)) {
        return;
    }

    char* rsBase = static_cast<char*>(renderState);
    SafeWriteFloat2(rsBase + OFF_RS_PICK_NDC,    vrPickNdcX, vrPickNdcY);
    SafeWriteFloat3(rsBase + OFF_RS_PICK_ORIGIN, originVr.x, originVr.y, originVr.z);
    SafeWriteFloat3(rsBase + OFF_RS_PICK_DIR,    vrTanX, vrTanY, 1.0f);

    GmFrustum pickF{};
    if (SafeReadFrustum(rsBase + OFF_RS_PICK_FRUSTUM, &pickF) && pickF.isOrtho == 0) {
        pickF.tanLeft   = vrTanX - 0.02f;
        pickF.tanRight  = vrTanX + 0.02f;
        pickF.tanBottom = vrTanY - 0.02f;
        pickF.tanTop    = vrTanY + 0.02f;
        SafeWriteFrustum(rsBase + OFF_RS_PICK_FRUSTUM, pickF);
    }

    char* vpPickerBase = static_cast<char*>(vpPicker);
    SafeWriteFloat2(vpPickerBase + OFF_PICKER_NDC,    vrPickNdcX, vrPickNdcY);
    SafeWriteFloat3(vpPickerBase + OFF_PICKER_DIR,    vrTanX, vrTanY, 1.0f);
    SafeWriteFloat3(vpPickerBase + OFF_PICKER_ORIGIN, originVr.x, originVr.y, originVr.z);

    if (!g_loggedMenuPickDecouple.exchange(true, std::memory_order_relaxed)) {
        LOG("Decoupled 3D menu picking ray from VR head pose (SetupPickRay hook active)");
    }
}

void ApplyEditorWorldPickRay(CamOverrideEntry* entry, void* cam, void* renderState, void* vpPicker) {
    Vec3 ctrlPosW{};
    Vec3 ctrlDirW{};
    GmIso4 ctrlLoc{};
    if (!entry || !ComputeEditorCtrlWorldFrame(*entry, ctrlPosW, ctrlDirW, ctrlLoc)) {
        return;
    }

    const Vec3 deltaVr = ctrlPosW - entry->vrPos;
    const Vec3 originVr{
        Dot(entry->vrLeft, deltaVr),
        Dot(entry->vrUp,   deltaVr),
        Dot(entry->vrDir,  deltaVr)
    };
    const Vec3 dirVr = Normalize({
        Dot(entry->vrLeft, ctrlDirW),
        Dot(entry->vrUp,   ctrlDirW),
        Dot(entry->vrDir,  ctrlDirW)
    });

    if (!std::isfinite(originVr.x) || !std::isfinite(originVr.y) || !std::isfinite(originVr.z) ||
        !std::isfinite(dirVr.x)    || !std::isfinite(dirVr.y)    || !std::isfinite(dirVr.z)) {
        return;
    }

    const float vrSpanX = entry->vrFrustum.tanRight - entry->vrFrustum.tanLeft;
    const float vrSpanY = entry->vrFrustum.tanTop   - entry->vrFrustum.tanBottom;
    if (vrSpanX <= 1e-4f || vrSpanY <= 1e-4f) {
        return;
    }

    char* rsBase       = static_cast<char*>(renderState);
    char* vpPickerBase = static_cast<char*>(vpPicker);

    if (dirVr.z <= 0.05f) {
        SafeWriteU32(rsBase + OFF_RS_PICK_VALID, 0);
        return;
    }

    const float farZ = std::max(entry->vrFrustum.farZ, 200.0f);
    const float tanX = dirVr.x / dirVr.z;
    const float tanY = dirVr.y / dirVr.z;
    const Vec3 writeDirVr{ tanX, tanY, 1.0f };

    const float vrPickNdcX = std::clamp(2.0f * (tanX - entry->vrFrustum.tanLeft)   / vrSpanX - 1.0f, -1.0f, 1.0f);
    const float vrPickNdcY = std::clamp(2.0f * (tanY - entry->vrFrustum.tanBottom) / vrSpanY - 1.0f, -1.0f, 1.0f);

    float tA = 0.02f;
    if (originVr.z < 0.15f) {
        tA = (0.15f - originVr.z) / dirVr.z;
    }
    tA = std::clamp(tA, 0.02f, farZ);
    const Vec3 pA = originVr + dirVr * tA;
    const Vec3 pB = originVr + dirVr * farZ;
    const float tXA = (pA.z > 0.05f) ? (pA.x / pA.z) : tanX;
    const float tYA = (pA.z > 0.05f) ? (pA.y / pA.z) : tanY;
    const float tXB = (pB.z > 0.05f) ? (pB.x / pB.z) : tanX;
    const float tYB = (pB.z > 0.05f) ? (pB.y / pB.z) : tanY;

    GmFrustum pickF{};
    if (SafeReadFrustum(rsBase + OFF_RS_PICK_FRUSTUM, &pickF) && pickF.isOrtho == 0) {
        pickF.tanLeft   = std::clamp(std::min(tXA, tXB) - 0.08f, -12.0f, 12.0f);
        pickF.tanRight  = std::clamp(std::max(tXA, tXB) + 0.08f, -12.0f, 12.0f);
        pickF.tanBottom = std::clamp(std::min(tYA, tYB) - 0.08f, -12.0f, 12.0f);
        pickF.tanTop    = std::clamp(std::max(tYA, tYB) + 0.08f, -12.0f, 12.0f);
        SafeWriteFrustum(rsBase + OFF_RS_PICK_FRUSTUM, pickF);
    }

    SafeWriteFloat2(rsBase + OFF_RS_PICK_NDC,    vrPickNdcX, vrPickNdcY);
    SafeWriteFloat3(rsBase + OFF_RS_PICK_ORIGIN, originVr.x, originVr.y, originVr.z);
    SafeWriteFloat3(rsBase + OFF_RS_PICK_DIR,    writeDirVr.x, writeDirVr.y, writeDirVr.z);

    SafeWriteFloat2(vpPickerBase + OFF_PICKER_NDC,       vrPickNdcX, vrPickNdcY);
    SafeWriteFloat3(vpPickerBase + OFF_PICKER_ORIGIN,    originVr.x, originVr.y, originVr.z);
    SafeWriteFloat3(vpPickerBase + OFF_PICKER_DIR,       writeDirVr.x, writeDirVr.y, writeDirVr.z);

    const Vec3 origLeft{ entry->origLoc.xx, entry->origLoc.yx, entry->origLoc.zx };
    const Vec3 origUp  { entry->origLoc.xy, entry->origLoc.yy, entry->origLoc.zy };
    const Vec3 origDir { entry->origLoc.xz, entry->origLoc.yz, entry->origLoc.zz };
    const Vec3 origPos { entry->origLoc.tx, entry->origLoc.ty, entry->origLoc.tz };
    const Vec3 deltaOrigW = ctrlPosW - origPos;
    const Vec3 edOrigInOrig{
        Dot(origLeft, deltaOrigW),
        Dot(origUp,   deltaOrigW),
        Dot(origDir,  deltaOrigW)
    };
    const Vec3 edDirRaw{
        Dot(origLeft, ctrlDirW),
        Dot(origUp,   ctrlDirW),
        Dot(origDir,  ctrlDirW)
    };
    const Vec3 edDirInOrig = (edDirRaw.z > 0.05f)
        ? Vec3{ edDirRaw.x / edDirRaw.z, edDirRaw.y / edDirRaw.z, 1.0f }
        : edDirRaw;

    void* camPicker = nullptr;
    if (SafeReadPtr(static_cast<const char*>(cam) + OFF_CAM_PICKER, &camPicker) && camPicker) {
        char* camPickerBase = static_cast<char*>(camPicker);
        if (GameHooks::GetEditorKind() == EDITOR_PAINTER) {
            SafeWriteFloat2(camPickerBase + OFF_PICKER_MOUSE_NDC, 0.0f, 0.0f);
        }
        SafeWriteFloat2(camPickerBase + OFF_PICKER_NDC,       vrPickNdcX, vrPickNdcY);
        SafeWriteFloat3(camPickerBase + OFF_PICKER_ORIGIN,    originVr.x, originVr.y, originVr.z);
        SafeWriteFloat3(camPickerBase + OFF_PICKER_DIR,       writeDirVr.x, writeDirVr.y, writeDirVr.z);
    }

    entry->hasEditorWorldPick = true;
    entry->hasSavedOrigPickRay = false;
    entry->edOrigInOrig = edOrigInOrig;
    entry->edDirInOrig  = edDirInOrig;
    entry->edCtrlPosW   = ctrlPosW;
    entry->edCtrlDirW   = ctrlDirW;
    g_hasLastMenuOrigPick = false;

    if (!g_loggedFirstEditorWorldPick.exchange(true, std::memory_order_relaxed)) {
        LOG("Editor 3D direct hand world picking active (SetupPickRay -> VR controller pose)");
    }
}

void __fastcall Hooked_SetupPickRay(void* vp, void* cam, void* overlay) {
    g_origSetupPickRay(vp, cam, overlay);

    if (!vp || !cam || t_depth <= 0) {
        return;
    }

    CamOverrideEntry* entry = nullptr;
    for (int i = t_depth - 1; i >= 0; --i) {
        if (t_stack[i].cam == cam && t_stack[i].vp == vp) {
            entry = &t_stack[i];
            break;
        }
    }
    if (!entry || (!entry->isMenuOverride && !entry->isEditorOverride) ||
        entry->effFrustum.isOrtho != 0 || entry->vrFrustum.isOrtho != 0) {
        return;
    }

    void* renderState = nullptr;
    void* vpPicker = nullptr;
    if (!SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_RENDER_STATE, &renderState) || !renderState ||
        !SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_PICKER, &vpPicker) || !vpPicker) {
        return;
    }

    uint32_t pickValid = 0;
    if (!SafeReadU32(static_cast<const char*>(renderState) + OFF_RS_PICK_VALID, &pickValid) || pickValid == 0) {
        return;
    }

    uint32_t pickMode = 0;
    if (!SafeReadU32(static_cast<const char*>(vpPicker) + OFF_PICKER_MODE, &pickMode) || pickMode != 0) {
        return;
    }

    if (entry->isEditorOverride) {
        if (OpenXRManager::Get().IsEditorWorldPickActive()) {
            ApplyEditorWorldPickRay(entry, cam, renderState, vpPicker);
        } else if (OpenXRManager::Get().IsEditorUiHoverActive()) {
            SafeWriteU32(static_cast<char*>(renderState) + OFF_RS_PICK_VALID, 0);
            if (GameHooks::GetEditorKind() == EDITOR_PAINTER) {
                void* camPicker = nullptr;
                if (SafeReadPtr(static_cast<const char*>(cam) + OFF_CAM_PICKER, &camPicker) && camPicker) {
                    SafeWriteU32(static_cast<char*>(camPicker) + OFF_PICKER_HAS_HIT, 0);
                    SafeWritePtr(static_cast<char*>(camPicker) + OFF_PICKER_HIT_MOBIL, nullptr);
                }
            }
        } else {
            ApplyMenuDecouplePickRay(entry, cam, renderState, vpPicker, false);
        }
    } else {
        ApplyMenuDecouplePickRay(entry, cam, renderState, vpPicker, true);
    }
}

void __fastcall Hooked_MeshComputeWorldRay(void* helper, const float* mouseNDC,
                                           float* outOriginW, float* outDirW, int isOrtho) {
    const int edKind = GameHooks::GetEditorKind();
    if (isOrtho == 0 && outOriginW && outDirW &&
        OpenXRManager::Get().IsStereoOverrideActive() &&
        GameHooks::IsInEditor() &&
        (edKind == EDITOR_MESH || edKind == EDITOR_ITEM_VEHICLE) &&
        OpenXRManager::Get().IsEditorWorldPickActive()) {
        GmIso4 ctrlLoc{};
        Vec3 posW{};
        bool valid = false;
        {
            std::lock_guard<std::mutex> lock(g_editorCtrlMutex);
            if (g_hasEditorCtrlLoc && (GetTickCount64() - g_editorCtrlLocMs) < 250) {
                ctrlLoc = g_editorCtrlLoc;
                posW = { g_editorCtrlPosW[0], g_editorCtrlPosW[1], g_editorCtrlPosW[2] };
                valid = true;
            }
        }
        if (valid) {
            Vec3 dirW = Normalize({ ctrlLoc.xz, ctrlLoc.yz, ctrlLoc.zz }, { 0.0f, 0.0f, 1.0f });
            if (std::isfinite(posW.x) && std::isfinite(posW.y) && std::isfinite(posW.z) &&
                std::isfinite(dirW.x) && std::isfinite(dirW.y) && std::isfinite(dirW.z)) {
                SafeWriteFloat3(outOriginW, posW.x, posW.y, posW.z);
                SafeWriteFloat3(outDirW, dirW.x, dirW.y, dirW.z);
                if (!g_loggedFirstMeshRay.exchange(true, std::memory_order_relaxed)) {
                    LOG("3D Mesh Modeler direct VR controller ray picking active (ComputeWorldRay override)");
                }
                return;
            }
        }
    }
    g_origMeshComputeWorldRay(helper, mouseNDC, outOriginW, outDirW, isOrtho);
}

int __fastcall Hooked_MeshGetMousePosNDC(void* helper, float* outNdc) {
    const int edKind = GameHooks::GetEditorKind();
    if (OpenXRManager::Get().IsStereoOverrideActive() &&
        GameHooks::IsInEditor() &&
        (edKind == EDITOR_MESH || edKind == EDITOR_ITEM_VEHICLE) &&
        OpenXRManager::Get().IsEditorUiHoverActive()) {
        return 0;
    }
    return g_origMeshGetMousePosNDC(helper, outNdc);
}

void __fastcall Hooked_RenderPssmCascades(void* vp, void* lightList, void* cam) {
    const bool reusePssm = t_dualEyeActive && !t_rearMirrorPass &&
                           GetReuseDualEyePssmAtomic().load(std::memory_order_relaxed);
    if (reusePssm && t_dualEyePass == 1 && vp != nullptr && vp == t_dualEyePssmVp) {
        if (!g_loggedDualEyePssmReuse.exchange(true, std::memory_order_relaxed)) {
            LOG("Native Dual-Eye PSSM shadow cascade reuse active (skipping redundant right-eye shadow pass)");
        }
        return;
    }

    const bool prevIn = t_inPssmRender;
    const int baseCount = t_pssmRestoreCount;
    t_inPssmRender = true;

    g_origRenderPssmCascades(vp, lightList, cam);

    if (reusePssm && t_dualEyePass == 0 && vp != nullptr) {
        t_dualEyePssmVp = vp;
    }

    for (int i = t_pssmRestoreCount - 1; i >= baseCount; --i) {
        const PssmRestoreEntry& e = t_pssmRestores[i];
        if (e.pssmCfg) {
            SafeWritePssmParams(e.pssmCfg, e.origNF, e.origDistScale, e.origSkipStaticScale);
        }
    }
    t_pssmRestoreCount = baseCount;
    t_inPssmRender = prevIn;
}

void __fastcall Hooked_ComputePssmSplits(void* pssmCfg) {
    if (t_inPssmRender && !t_rearMirrorPass && pssmCfg && (GameHooks::IsInRace() || GameHooks::IsInShootMania())) {
        const bool fixOn = GetFixDistantCarShadowsAtomic().load(std::memory_order_relaxed);
        const float scale = std::clamp(GetCarShadowDistScaleAtomic().load(std::memory_order_relaxed), 1.0f, 4.0f);
        if (fixOn || scale > 1.01f) {
            uint32_t activeCount = 0;
            float origNF[5] = {};
            float origDistScale = 1.0f;
            float origSkipScale = 0.0f;
            if (SafeReadPssmParams(pssmCfg, activeCount, origNF, origDistScale, origSkipScale) &&
                activeCount >= 1 && activeCount <= 5 &&
                std::isfinite(origDistScale) && origDistScale > 0.01f &&
                std::isfinite(origSkipScale)) {
                bool validNF = true;
                for (uint32_t i = 0; i < activeCount; ++i) {
                    if (!std::isfinite(origNF[i]) || origNF[i] <= 0.0f) {
                        validNF = false;
                        break;
                    }
                }
                if (validNF) {
                    if (t_pssmRestoreCount < 4) {
                        PssmRestoreEntry& rec = t_pssmRestores[t_pssmRestoreCount++];
                        rec.pssmCfg = pssmCfg;
                        for (int i = 0; i < 5; ++i) rec.origNF[i] = origNF[i];
                        rec.origDistScale = origDistScale;
                        rec.origSkipStaticScale = origSkipScale;
                    }

                    float newNF[5] = {};
                    for (int i = 0; i < 5; ++i) newNF[i] = origNF[i];
                    for (uint32_t i = 0; i < activeCount; ++i) {
                        float factor = scale;
                        if (activeCount > 1) {
                            const float t = static_cast<float>(i) / static_cast<float>(activeCount - 1);
                            factor = 1.0f + (scale - 1.0f) * std::pow(t, 0.85f);
                        }
                        newNF[i] = origNF[i] * factor;
                    }
                    const float newSkipScale = fixOn ? 0.0f : origSkipScale;
                    SafeWritePssmParams(pssmCfg, newNF, origDistScale, newSkipScale);

                    if (!g_loggedPssmNative.exchange(true, std::memory_order_relaxed)) {
                        LOG("PSSM native: count=%u distScale=%.2f skipStatic=%.3f NF=[%.1f, %.1f, %.1f, %.1f, %.1f] -> boost=%.2fx (unskip=%d)",
                            activeCount, origDistScale, origSkipScale,
                            origNF[0], origNF[1], origNF[2], origNF[3], origNF[4],
                            scale, fixOn ? 1 : 0);
                    }
                }
            }
        }
    }
    g_origComputePssmSplits(pssmCfg);
}

void __fastcall Hooked_RenderFrame(void* vp) {
    const int prevDepth = t_renderFrameDepth;
    const bool prevDual = t_dualEyeActive;
    const int prevPass = t_dualEyePass;
    const bool prevMirror = t_rearMirrorPass;
    void* const prevPssmVp = t_dualEyePssmVp;
    struct RenderFrameGuard {
        int& depthRef;
        bool& dualRef;
        int& passRef;
        bool& mirRef;
        void*& pssmVpRef;
        int prevD;
        bool prevA;
        int prevP;
        bool prevM;
        void* prevPV;
        ~RenderFrameGuard() {
            depthRef = prevD;
            dualRef = prevA;
            passRef = prevP;
            mirRef = prevM;
            pssmVpRef = prevPV;
            if (!prevM) {
                g_rearMirrorPassActive.store(false, std::memory_order_release);
            }
        }
    } guard{ t_renderFrameDepth, t_dualEyeActive, t_dualEyePass, t_rearMirrorPass, t_dualEyePssmVp,
             prevDepth, prevDual, prevPass, prevMirror, prevPssmVp };
    t_renderFrameDepth = prevDepth + 1;

    bool enableDual = false;
    bool wantMirror = false;
    bool isMainViewport = false;
    if (prevDepth == 0 && vp != nullptr) {
        void* rs = nullptr;
        uint32_t face = 6;
        void* offscreenCam = nullptr;
        if (SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_RENDER_STATE, &rs) && rs &&
            (!SafeReadU32(static_cast<const char*>(rs) + OFF_RS_CUBEMAP_FACE, &face) || face >= 6) &&
            SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_OFFSCREEN_CAM, &offscreenCam) &&
            offscreenCam == nullptr) {
            isMainViewport = true;
            enableDual = OpenXRManager::Get().ShouldUseDualEyeThisFrame();
            if (!prevMirror && GameHooks::IsInRace() && !GameHooks::IsTabletopDioramaActive() &&
                OpenXRManager::Get().ShouldRenderRearMirrorThisFrame()) {
                std::lock_guard<std::mutex> lock(g_chassisMutex);
                wantMirror = (g_carChassisMs != 0 && (GetTickCount64() - g_carChassisMs) < 250);
            }
        }
    }

    if (wantMirror) {
        t_dualEyeActive = false;
        t_dualEyePass = 0;
        t_rearMirrorPass = true;
        g_rearMirrorPassActive.store(true, std::memory_order_release);
        g_origRenderFrame(vp);
        g_rearMirrorPassActive.store(false, std::memory_order_release);
        t_rearMirrorPass = false;
    }

    if (enableDual) {
        t_dualEyeActive = true;
        t_dualEyePass = 0;
        t_dualEyePssmVp = nullptr;
        OpenXRManager::Get().BeginDualEyeFrame();
    } else if (prevDepth == 0) {
        t_dualEyeActive = false;
        t_dualEyePass = 0;
        t_dualEyePssmVp = nullptr;
        if (isMainViewport) {
            OpenXRManager::Get().BeginNonDualEyeTMVSFrame();
        }
    }

    g_origRenderFrame(vp);
}

int __fastcall Hooked_EndStereoEye(void* vp) {
    int origMore = g_origEndStereoEye(vp);
    if (t_rearMirrorPass) {
        return origMore;
    }
    if (origMore == 0 && t_dualEyeActive && t_dualEyePass == 0 && vp != nullptr) {
        void* rs = nullptr;
        uint32_t face = 6;
        if (SafeReadPtr(static_cast<const char*>(vp) + OFF_VP_RENDER_STATE, &rs) && rs &&
            (!SafeReadU32(static_cast<const char*>(rs) + OFF_RS_CUBEMAP_FACE, &face) || face >= 6)) {
            if (OpenXRManager::Get().FinishDualEyeLeftPass()) {
                t_dualEyePass = 1;
                return 1;
            }
        }
    } else if (t_dualEyeActive && t_dualEyePass == 1) {
        t_dualEyePass = 0;
    }
    return origMore;
}

} // namespace

namespace GameHooks {

bool Install() {
    if (g_installed.load()) return true;

    HMODULE exeMod = GetModuleHandleW(nullptr);
    if (!exeMod) return false;
    uintptr_t base = reinterpret_cast<uintptr_t>(exeMod);
    uintptr_t imageSize = 0x04000000u;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt && nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage > 0) {
            imageSize = nt->OptionalHeader.SizeOfImage;
        }
    }
    g_exeBase.store(base, std::memory_order_relaxed);
    g_exeSize.store(imageSize, std::memory_order_relaxed);

    const uint8_t pHeavy[8] = { 0x4C, 0x8B, 0xDC, 0x56, 0x57, 0x41, 0x56, 0x48 };
    const uint8_t pBegin[8] = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54 };
    const uint8_t pEnd[8]   = { 0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41 };
    const uint8_t pGetL[8]  = { 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00 };
    const uint8_t pSetL[8]  = { 0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0xD1, 0xB9 };
    const uint8_t pGetF[8]  = { 0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x65 };
    const uint8_t pSetF[8]  = { 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00 };

    if (!CheckPrologue("HeavyUpdate",    base + RVA_HeavyUpdate,    pHeavy, 8) ||
        !CheckPrologue("BeginCamRender", base + RVA_BeginCamRender, pBegin, 8) ||
        !CheckPrologue("EndCamRender",   base + RVA_EndCamRender,   pEnd,   8) ||
        !CheckPrologue("CamGetLoc",      base + RVA_CamGetLoc,      pGetL,  8) ||
        !CheckPrologue("CamSetLoc",      base + RVA_CamSetLoc,      pSetL,  8) ||
        !CheckPrologue("CamGetFrustum",  base + RVA_CamGetFrustum,  pGetF,  8) ||
        !CheckPrologue("CamSetFrustum",  base + RVA_CamSetFrustum,  pSetF,  8)) {
        LOG("WARNING: ManiaPlanet.exe version mismatch; disabling native camera hooks (Menu Quad fallback only).");
        return false;
    }

    g_fnCamGetLoc     = reinterpret_cast<PFN_CamGetLoc>(base + RVA_CamGetLoc);
    g_fnCamSetLoc     = reinterpret_cast<PFN_CamSetLoc>(base + RVA_CamSetLoc);
    g_fnCamGetFrustum = reinterpret_cast<PFN_CamGetFrustum>(base + RVA_CamGetFrustum);
    g_fnCamSetFrustum = reinterpret_cast<PFN_CamSetFrustum>(base + RVA_CamSetFrustum);

    MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        LOG("ERROR: MH_Initialize failed in GameHooks::Install (%d)", static_cast<int>(mhInit));
        return false;
    }

    auto hookFn = [](const char* label, uintptr_t target, void* detour, void** orig) -> bool {
        MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(target), detour, orig);
        if (st != MH_OK) {
            LOG("ERROR: MH_CreateHook(%s) failed (%d)", label, static_cast<int>(st));
            return false;
        }
        st = MH_EnableHook(reinterpret_cast<void*>(target));
        if (st != MH_OK) {
            LOG("ERROR: MH_EnableHook(%s) failed (%d)", label, static_cast<int>(st));
            return false;
        }
        LOG("Hooked %s at 0x%llX", label, static_cast<unsigned long long>(target));
        return true;
    };

    if (!hookFn("HeavyUpdate",    base + RVA_HeavyUpdate,    reinterpret_cast<void*>(Hooked_HeavyUpdate),    reinterpret_cast<void**>(&g_origHeavyUpdate)) ||
        !hookFn("BeginCamRender", base + RVA_BeginCamRender, reinterpret_cast<void*>(Hooked_BeginCamRender), reinterpret_cast<void**>(&g_origBeginCamRender)) ||
        !hookFn("EndCamRender",   base + RVA_EndCamRender,   reinterpret_cast<void*>(Hooked_EndCamRender),   reinterpret_cast<void**>(&g_origEndCamRender))) {
        return false;
    }

    auto tryOptionalHook = [&](const char* label, uintptr_t rva, const uint8_t* prologue, void* detour, void** orig) {
        if (CheckPrologue(label, base + rva, prologue, 8)) {
            if (!hookFn(label, base + rva, detour, orig)) {
                LOG("WARNING: Could not hook %s; optional feature disabled.", label);
            }
        } else {
            LOG("WARNING: %s prologue mismatch; optional feature disabled.", label);
        }
    };

    const uint8_t pOverlays[8]    = { 0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55 };
    const uint8_t pTargetSize[8]  = { 0x83, 0xB9, 0x5C, 0x02, 0x00, 0x00, 0x00, 0x74 };
    const uint8_t pVehInternal[8] = { 0x40, 0x55, 0x53, 0x41, 0x57, 0x48, 0x8D, 0x6C };
    const uint8_t pTmRace[8]      = { 0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x56, 0x49, 0x8D };
    const uint8_t pTmRace2[8]     = { 0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x56, 0x49, 0x8D };
    const uint8_t pTmRace3[8]     = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54 };
    const uint8_t pPick[8]        = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x7C };
    const uint8_t pCamRes[8]      = { 0x0F, 0x10, 0x41, 0x20, 0x0F, 0x11, 0x02, 0x0F };
    const uint8_t pEdOrbUpd[8]    = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83 };
    const uint8_t pOrb3dUpd[8]    = { 0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55 };
    const uint8_t pPainterProj[8] = { 0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x41, 0x57, 0x49 };
    const uint8_t pMeshRay[8]     = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74 };
    const uint8_t pMeshMouse[8]   = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x08 };

    tryOptionalHook("RenderOverlaysInner",    RVA_RenderOverlaysInner,    pOverlays,
                    reinterpret_cast<void*>(Hooked_RenderOverlaysInner),    reinterpret_cast<void**>(&g_origRenderOverlaysInner));
    tryOptionalHook("GetSwapChainTargetSize", RVA_GetSwapChainTargetSize, pTargetSize,
                    reinterpret_cast<void*>(Hooked_GetSwapChainTargetSize), reinterpret_cast<void**>(&g_origGetSwapChainTargetSize));
    tryOptionalHook("VehicleInternalUpdate",  RVA_VehicleInternal_Update, pVehInternal,
                    reinterpret_cast<void*>(Hooked_VehicleInternalUpdate),  reinterpret_cast<void**>(&g_origVehicleInternalUpdate));
    tryOptionalHook("TrackManiaRaceUpdate",   RVA_TrackManiaRace_Update,  pTmRace,
                    reinterpret_cast<void*>(Hooked_TrackManiaRaceUpdate),   reinterpret_cast<void**>(&g_origTrackManiaRaceUpdate));
    tryOptionalHook("TrackManiaRace2Update",  RVA_TrackManiaRace2_Update, pTmRace2,
                    reinterpret_cast<void*>(Hooked_TrackManiaRace2Update),  reinterpret_cast<void**>(&g_origTrackManiaRace2Update));
    tryOptionalHook("TrackManiaRace3Update",  RVA_TrackManiaRace3_Update, pTmRace3,
                    reinterpret_cast<void*>(Hooked_TrackManiaRace3Update),  reinterpret_cast<void**>(&g_origTrackManiaRace3Update));
    tryOptionalHook("SetupPickRay",           RVA_SetupPickRay,           pPick,
                    reinterpret_cast<void*>(Hooked_SetupPickRay),           reinterpret_cast<void**>(&g_origSetupPickRay));
    tryOptionalHook("GetCameraResult",        RVA_GetCameraResult,        pCamRes,
                    reinterpret_cast<void*>(Hooked_GetCameraResult),        reinterpret_cast<void**>(&g_origGetCameraResult));
    tryOptionalHook("EditorOrbitalUpdate",    RVA_EditorOrbital_Update,   pEdOrbUpd,
                    reinterpret_cast<void*>(Hooked_EditorOrbitalUpdate),    reinterpret_cast<void**>(&g_origEditorOrbitalUpdate));
    tryOptionalHook("Orbital3dUpdate",        RVA_Orbital3d_Update,       pOrb3dUpd,
                    reinterpret_cast<void*>(Hooked_Orbital3dUpdate),        reinterpret_cast<void**>(&g_origOrbital3dUpdate));
    tryOptionalHook("PainterProject",         RVA_Painter_Project,        pPainterProj,
                    reinterpret_cast<void*>(Hooked_PainterProject),         reinterpret_cast<void**>(&g_origPainterProject));
    tryOptionalHook("MeshComputeWorldRay",    RVA_Mesh_ComputeWorldRay,   pMeshRay,
                    reinterpret_cast<void*>(Hooked_MeshComputeWorldRay),    reinterpret_cast<void**>(&g_origMeshComputeWorldRay));
    tryOptionalHook("MeshGetMousePosNDC",     RVA_Mesh_GetMousePosNDC,    pMeshMouse,
                    reinterpret_cast<void*>(Hooked_MeshGetMousePosNDC),     reinterpret_cast<void**>(&g_origMeshGetMousePosNDC));

    const uint8_t pSmFpUpdate[8] = { 0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57 };
    const uint8_t pSmTpUpdate[8] = { 0x48, 0x8B, 0xC4, 0x55, 0x57, 0x41, 0x56, 0x48 };
    const uint8_t pSmBuildIn[8]  = { 0x48, 0x89, 0x7C, 0x24, 0x20, 0x55, 0x41, 0x54 };
    const uint8_t pCharVisPost[8]= { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54 };
    const uint8_t pMwIdFromStr[8]= { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83 };
    tryOptionalHook("SmFirstPersonUpdate",    RVA_SmFirstPerson_Update,   pSmFpUpdate,
                    reinterpret_cast<void*>(Hooked_SmFirstPersonUpdate),    reinterpret_cast<void**>(&g_origSmFirstPersonUpdate));
    tryOptionalHook("SmThirdPersonUpdate",    RVA_SmThirdPerson_Update,   pSmTpUpdate,
                    reinterpret_cast<void*>(Hooked_SmThirdPersonUpdate),    reinterpret_cast<void**>(&g_origSmThirdPersonUpdate));
    tryOptionalHook("SmBuildPlayerInput",     RVA_SmBuildPlayerInput,     pSmBuildIn,
                    reinterpret_cast<void*>(Hooked_SmBuildPlayerInput),     reinterpret_cast<void**>(&g_origSmBuildPlayerInput));
    tryOptionalHook("CharVisPostCamVis",      RVA_CharVis_PostCamVis,     pCharVisPost,
                    reinterpret_cast<void*>(Hooked_CharVisPostCamVis),      reinterpret_cast<void**>(&g_origCharVisPostCamVis));

    const uint8_t pPssmRender[8] = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54 };
    const uint8_t pPssmSplits[8] = { 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7 };
    tryOptionalHook("RenderPssmCascades", RVA_RenderPssmCascades, pPssmRender,
                    reinterpret_cast<void*>(Hooked_RenderPssmCascades), reinterpret_cast<void**>(&g_origRenderPssmCascades));
    tryOptionalHook("ComputePssmSplits",  RVA_ComputePssmSplits,  pPssmSplits,
                    reinterpret_cast<void*>(Hooked_ComputePssmSplits),  reinterpret_cast<void**>(&g_origComputePssmSplits));

    const uint8_t pRenderFrame[8]  = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x6C };
    const uint8_t pEndStereoEye[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74 };
    tryOptionalHook("RenderFrame",  RVA_RenderFrame,  pRenderFrame,
                    reinterpret_cast<void*>(Hooked_RenderFrame),  reinterpret_cast<void**>(&g_origRenderFrame));
    tryOptionalHook("EndStereoEye", RVA_EndStereoEye, pEndStereoEye,
                    reinterpret_cast<void*>(Hooked_EndStereoEye), reinterpret_cast<void**>(&g_origEndStereoEye));
    if (CheckPrologue("MwIdFromStr", base + RVA_MwId_FromStr, pMwIdFromStr, 8)) {
        g_fnMwIdFromStr = reinterpret_cast<PFN_MwIdFromStr>(base + RVA_MwId_FromStr);
        EnsureShootManiaBoneIdsInitialized();
    } else {
        LOG("WARNING: MwIdFromStr prologue mismatch; ShootMania 3D body IK bone resolver disabled.");
    }

    const uint8_t pEdComputeLoc[8] = { 0x48, 0x8B, 0xC4, 0x53, 0x48, 0x81, 0xEC, 0xC0 };
    if (CheckPrologue("EditorOrbitalComputeLoc", base + RVA_EditorOrbital_ComputeLoc, pEdComputeLoc, 8)) {
        g_fnEditorOrbitalComputeLoc = reinterpret_cast<PFN_EditorOrbitalComputeLoc>(base + RVA_EditorOrbital_ComputeLoc);
    } else {
        LOG("WARNING: EditorOrbitalComputeLoc prologue mismatch; map editor camera updates delayed by 1 frame.");
    }

    const uint8_t pPainterUndo[8]      = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x83, 0xB9 };
    const uint8_t pPainterRedo[8]      = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x83, 0xB9 };
    const uint8_t pPainterSym[8]       = { 0x33, 0xD2, 0x39, 0x91, 0xD0, 0x04, 0x00, 0x00 };
    const uint8_t pPainterColorPick[8] = { 0x33, 0xD2, 0x39, 0x91, 0xC8, 0x04, 0x00, 0x00 };
    const uint8_t pPainterScale[8]     = { 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x51, 0x18, 0x0F };
    const uint8_t pPainterRoll[8]      = { 0xF3, 0x0F, 0x58, 0x89, 0x04, 0x04, 0x00, 0x00 };
    const uint8_t pPainterOpacity[8]   = { 0xF3, 0x0F, 0x58, 0x89, 0xF8, 0x03, 0x00, 0x00 };
    const uint8_t pPainterShininess[8] = { 0xF3, 0x0F, 0x58, 0x89, 0xE4, 0x03, 0x00, 0x00 };
    int painterResolved = 0;
    auto resolvePainterFn = [&](const char* label, uintptr_t rva, const uint8_t* prologue, auto& outFn) {
        if (CheckPrologue(label, base + rva, prologue, 8)) {
            outFn = reinterpret_cast<std::remove_reference_t<decltype(outFn)>>(base + rva);
            ++painterResolved;
        } else {
            LOG("WARNING: %s prologue mismatch; native Car Painter helper disabled.", label);
        }
    };
    resolvePainterFn("PainterUndo",           RVA_Painter_Undo,              pPainterUndo,      g_fnPainterUndo);
    resolvePainterFn("PainterRedo",           RVA_Painter_Redo,              pPainterRedo,      g_fnPainterRedo);
    resolvePainterFn("PainterToggleSymmetry", RVA_Painter_ToggleSymmetry,    pPainterSym,       g_fnPainterToggleSymmetry);
    resolvePainterFn("PainterColorPicker",    RVA_Painter_ToggleColorPicker, pPainterColorPick, g_fnPainterToggleColorPicker);
    resolvePainterFn("PainterAdjustScale",    RVA_Painter_AdjustScale,       pPainterScale,     g_fnPainterAdjustScale);
    resolvePainterFn("PainterAdjustRoll",     RVA_Painter_AdjustRoll,        pPainterRoll,      g_fnPainterAdjustRoll);
    resolvePainterFn("PainterAdjustOpacity",  RVA_Painter_AdjustOpacity,     pPainterOpacity,   g_fnPainterAdjustOpacity);
    resolvePainterFn("PainterAdjustShininess",RVA_Painter_AdjustShininess,   pPainterShininess, g_fnPainterAdjustShininess);
    if (painterResolved == 8) {
        LOG("Resolved all 8 native Car Painter helpers (Undo/Redo/Symmetry/Eyedropper/Scale/Roll/Opacity/Shininess)");
    }

    const uint8_t pMwId[8] = { 0x8B, 0x11, 0x8B, 0xC2, 0x25, 0x00, 0x00, 0x00 };
    const uint8_t pColl[8] = { 0x8B, 0x11, 0x33, 0xC0, 0x48, 0x8D, 0x0D, 0x25 };
    if (CheckPrologue("MwIdToCStr", base + RVA_MwIdToCStr, pMwId, 8)) {
        g_fnMwIdToCStr = reinterpret_cast<PFN_MwIdToCStr>(base + RVA_MwIdToCStr);
    } else {
        LOG("WARNING: MwIdToCStr prologue mismatch; per-mode profile detection limited.");
    }
    if (CheckPrologue("CollectionIdToCStr", base + RVA_CollectionIdToCStr, pColl, 8)) {
        g_fnCollectionIdToCStr = reinterpret_cast<PFN_CollectionIdToCStr>(base + RVA_CollectionIdToCStr);
    } else {
        LOG("WARNING: CollectionIdToCStr prologue mismatch; collection fallback disabled.");
    }
    const uint8_t pFindVis[8] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x45, 0x8B };
    if (CheckPrologue("SceneFindVehicleVis", base + RVA_SceneFindVehicleVis, pFindVis, 8)) {
        g_fnSceneFindVehicleVis = reinterpret_cast<PFN_SceneFindVehicleVis>(base + RVA_SceneFindVehicleVis);
    } else {
        LOG("WARNING: SceneFindVehicleVis prologue mismatch; cockpit telemetry disabled.");
    }

    g_installed.store(true);
    LOG("Native ManiaPlanet 4 camera, cockpit, editor & resolution hooks installed successfully!");
    return true;
}

void Uninstall() {
    g_installed.store(false);
    g_loggedFirstOverrideMenu.store(false);
    g_loggedFirstOverrideRace.store(false);
    g_loggedFirstOverrideEditor.store(false);
    g_loggedFirstEditorWorldPick.store(false);
    g_loggedFirstPainterSpray.store(false);
    g_loggedFirstOrbital3d.store(false);
    g_loggedFirstEditorOrbital.store(false);
    g_loggedFirstMeshRay.store(false);
    g_loggedFirstChassis.store(false);
    g_loggedFirstTelemetry.store(false);
    g_loggedCarModel.store(false);
    g_loggedResOverride.store(false);
    g_loggedSecondaryMenuCam.store(false);
    g_loggedOverlay3dMenuCam.store(false);
    g_loggedEditorOverlay3dCam.store(false);
    g_loggedMenuPickDecouple.store(false);
    g_loggedPreventCarHide.store(false);
    g_loggedCamPickerRestore.store(false);
    g_loggedPssmNative.store(false);
    g_rearMirrorPassActive.store(false);
    g_cachedIsSpectatorOrReplay.store(false);
    g_cachedTabletopActive.store(false);
    g_loggedFirstRearMirror.store(false);
    g_loggedFirstTabletop.store(false);
    ResetTabletopReplayState();
    g_lastSceneNearZ.store(0.03f);
    g_lastSceneFarZ.store(50000.0f);
    g_lastSceneZMode.store(2u);
    g_lastWorldCamX.store(0.0f);
    g_lastWorldCamY.store(0.0f);
    g_lastWorldCamZ.store(0.0f);
    g_lastWorldCamValid.store(false);
    g_loggedFirstOverrideSm.store(false);
    g_loggedSmCamActive.store(false);
    g_loggedSmFirstBtnInject.store(false);
    g_loggedSmUnhideBody.store(false);
    g_loggedSmBodyIkActive.store(false);
    g_fnMwIdFromStr = nullptr;
    g_smBoneIds = {};
    {
        std::lock_guard<std::mutex> lock(g_smMutex);
        g_smSkelMaps.clear();
        g_smSavedPoses.clear();
    }
    g_leakedStackLogCount.store(0);
    g_app.store(nullptr);
    g_exeBase.store(0);
    g_exeSize.store(0);
    g_camTickSeq.store(0);
    g_smCamSeq.store(0);
    g_lastEditorCamSeq.store(0);
    g_lastRaceCamSeq.store(0);
    ResetShootManiaState();
    g_cachedInEditor.store(false);
    g_cachedEditorKind.store(EDITOR_NONE);
    g_cachedHasActiveMenus.store(false);
    g_lastMenuPickCam = nullptr;
    g_lastMenuPickCamMs = 0;
    g_hasLastMenuOrigPick = false;
    g_lastMenuOrigPickNdcX = 0.0f;
    g_lastMenuOrigPickNdcY = 0.0f;
    g_lastMenuOrigPickTanX = 0.0f;
    g_lastMenuOrigPickTanY = 0.0f;
    g_lastMenuOrigPickMs = 0;
    g_fnEditorOrbitalComputeLoc = nullptr;
    g_fnPainterUndo = nullptr;
    g_fnPainterRedo = nullptr;
    g_fnPainterToggleSymmetry = nullptr;
    g_fnPainterToggleColorPicker = nullptr;
    g_fnPainterAdjustScale = nullptr;
    g_fnPainterAdjustRoll = nullptr;
    g_fnPainterAdjustOpacity = nullptr;
    g_fnPainterAdjustShininess = nullptr;
    g_fnMwIdToCStr = nullptr;
    g_fnCollectionIdToCStr = nullptr;
    g_fnSceneFindVehicleVis = nullptr;
    g_origRenderFrame = nullptr;
    g_origEndStereoEye = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_editorStateMutex);
        g_cachedEditorClassName[0] = '\0';
        g_prevLoggedInEditor = false;
        g_prevLoggedEditorKind = -1;
        g_prevLoggedEditorClass[0] = '\0';
        g_prevLoggedEditorHasMenu = false;
        g_editorBaselinePtr = nullptr;
        g_editorBaselineMenus = 0;
        g_painterLiveState = {};
    }
    {
        std::lock_guard<std::mutex> lock(g_editorCtrlMutex);
        g_hasEditorCtrlLoc = false;
        g_hasLastPainterProjF = false;
        g_editorCtrlPosW[0] = g_editorCtrlPosW[1] = g_editorCtrlPosW[2] = 0.0f;
        g_editorCtrlLocMs = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_editorCamMutex);
        g_hasEditorCamFrame = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_diagMutex);
        g_hasMenuDiag = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_chassisMutex);
        g_carChassisMs = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_telemetryMutex);
        g_vehicleTelemetry = {};
        g_vehicleTelemetryMs = 0;
        g_hasPrevDerivChassis = false;
        g_hasPrevVelWorld = false;
        g_smoothGForceLatM = 0.0f;
        g_smoothGForceVertM = 0.0f;
        g_smoothGForceLonM = 0.0f;
        g_smoothLookToApexYaw = 0.0f;
        g_prevWheelsContact = -1;
        g_prevEngineGear = -99;
        g_lastLoggedCarModel[0] = '\0';
    }
    {
        std::lock_guard<std::mutex> lock(g_raceHudMutex);
        g_cachedCpMap = nullptr;
        g_cachedCpBlockCnt = 0;
        g_cachedCpCount = 0;
        g_cachedWpMap = nullptr;
        g_cachedWpBlockCnt = 0;
        g_cachedWaypointCount = 0;
        g_prevCpProgress = 0;
        g_lastCpCrossMs = 0;
    }
}

bool IsInstalled() {
    return g_installed.load(std::memory_order_relaxed);
}

bool IsInRace() {
    void* app = g_app.load(std::memory_order_relaxed);
    void* pg = nullptr;
    void* ed = nullptr;
    uint32_t menus = 0;
    if (!SafeReadEditorHeader(app, &pg, &ed, &menus)) {
        return false;
    }
    if (pg == nullptr || menus != 0) {
        return false;
    }
    if (ed != nullptr && !IsEditorTestDriveActive(pg, ed)) {
        return false;
    }
    if (IsPlaygroundShootManiaCached(pg)) {
        return false;
    }
    return true;
}

bool IsInShootMania() {
    void* app = g_app.load(std::memory_order_relaxed);
    void* pg = nullptr;
    void* ed = nullptr;
    uint32_t menus = 0;
    if (!SafeReadEditorHeader(app, &pg, &ed, &menus)) {
        return false;
    }
    if (pg == nullptr || menus != 0) {
        return false;
    }
    if (ed != nullptr && !IsEditorTestDriveActive(pg, ed)) {
        return false;
    }
    return IsPlaygroundShootManiaCached(pg);
}

bool GetShootManiaLiveState(ShootManiaLiveState& outState) {
    outState = ShootManiaLiveState{};
    outState.active = IsInShootMania();
    if (!outState.active) {
        return false;
    }
    void* app = g_app.load(std::memory_order_relaxed);
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    outState.inGameMenu = (SafeReadInGameMenuFlags(app, exeBase, exeSize) != 0);

    const float turnPeekYaw = OpenXRManager::Get().PeekShootManiaTurnDelta();
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_smMutex);
    outState.inFirstPerson = g_smInFirstPerson;
    const bool cvFresh = g_smHasCharVis && g_smLastCharVisMs != 0 && (now - g_smLastCharVisMs) < 500;
    outState.hasCharVis = cvFresh;
    outState.charAimYaw = g_smLastCharAimYaw;
    outState.charAimPitch = g_smLastCharAimPitch;
    outState.playspaceYaw = WrapAnglePi((g_smPlayspaceInited ? g_smPlayspaceYaw : g_smLastCharAimYaw) + turnPeekYaw);
    return true;
}

bool GetShootManiaHudData(ShootManiaHudData& outData) {
    return RefreshShootManiaHudAndEvents(&outData);
}

bool IsInEditor() {
    return g_cachedInEditor.load(std::memory_order_relaxed);
}

EditorKind GetEditorKind() {
    return static_cast<EditorKind>(g_cachedEditorKind.load(std::memory_order_relaxed));
}

bool HasActiveMenus() {
    return g_cachedHasActiveMenus.load(std::memory_order_relaxed);
}

bool GetActiveEditorClassName(char* outBuf, size_t bufSize) {
    if (!outBuf || bufSize < 2) return false;
    std::lock_guard<std::mutex> lock(g_editorStateMutex);
    if (g_cachedEditorClassName[0] == '\0') {
        outBuf[0] = '\0';
        return false;
    }
    snprintf(outBuf, bufSize, "%s", g_cachedEditorClassName);
    return outBuf[0] != '\0';
}

bool GetPainterLiveState(PainterLiveState& outState) {
    std::lock_guard<std::mutex> lock(g_editorStateMutex);
    outState = g_painterLiveState;
    return outState.valid;
}

bool GetVehicleTelemetry(VehicleTelemetry& outTel) {
    std::lock_guard<std::mutex> lock(g_telemetryMutex);
    const uint64_t now = GetTickCount64();
    if (!g_vehicleTelemetry.valid || g_vehicleTelemetryMs == 0 || (now - g_vehicleTelemetryMs) > 400) {
        outTel = {};
        return false;
    }
    outTel = g_vehicleTelemetry;
    return true;
}

int SafeExtractMapWaypoints(void* app, void* pg, void* rootMap, uintptr_t exeBase, uintptr_t exeSize,
                            MapWaypoint* outPts, int maxPts, uint32_t* outBlocksCnt) {
    if (outBlocksCnt) *outBlocksCnt = 0;
    if (!outPts || maxPts <= 0 || !IsCanonAddr(rootMap) || exeBase == 0 || exeSize == 0) {
        return 0;
    }
    const uintptr_t exeEnd = exeBase + exeSize;
    int count = 0;

    __try {
        const char* mapB = static_cast<const char*>(rootMap);
        uint32_t blocksCnt = *reinterpret_cast<const uint32_t*>(mapB + OFF_MAP_BLOCKS_CNT);
        if (outBlocksCnt) *outBlocksCnt = blocksCnt;

        // Primary source: CGamePlaygroundResources compiled Landmarks array (blocks + items)
        void* pgRes = nullptr;
        if (IsCanonAddr(pg)) {
            void* cand = *reinterpret_cast<void* const*>(static_cast<const char*>(pg) + OFF_PG_RESOURCES);
            if (IsCanonAddr(cand) &&
                *reinterpret_cast<void* const*>(static_cast<const char*>(cand) + OFF_PGRES_MAP) == rootMap) {
                pgRes = cand;
            }
        }
        if (!pgRes && IsCanonAddr(app)) {
            void* arenaMgr = *reinterpret_cast<void* const*>(static_cast<const char*>(app) + OFF_APP_ARENA_MGR);
            if (IsCanonAddr(arenaMgr)) {
                void* cand = *reinterpret_cast<void* const*>(static_cast<const char*>(arenaMgr) + OFF_PG_RESOURCES);
                if (IsCanonAddr(cand) &&
                    *reinterpret_cast<void* const*>(static_cast<const char*>(cand) + OFF_PGRES_MAP) == rootMap) {
                    pgRes = cand;
                }
            }
        }

        if (pgRes) {
            const char* resB = static_cast<const char*>(pgRes);
            const char* lmArr = *reinterpret_cast<const char* const*>(resB + OFF_PGRES_LANDMARKS_PTR);
            uint32_t lmCnt = *reinterpret_cast<const uint32_t*>(resB + OFF_PGRES_LANDMARKS_CNT);
            if (IsCanonAddr(lmArr) && lmCnt > 0u && lmCnt < 2048u) {
                for (uint32_t i = 0; i < lmCnt && count < maxPts; ++i) {
                    const char* lm = lmArr + static_cast<size_t>(i) * STRIDE_LANDMARK;
                    uint32_t flags = *reinterpret_cast<const uint32_t*>(lm + OFF_LM_FLAGS);
                    const bool isFin = (flags & 0x100u) != 0u;
                    const bool isCp  = (flags & 0x80u) != 0u;
                    if (!isFin && !isCp) continue;

                    const float* p = reinterpret_cast<const float*>(lm + OFF_LM_POS);
                    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) continue;
                    if (std::fabs(p[0]) > 100000.0f || std::fabs(p[1]) > 100000.0f || std::fabs(p[2]) > 100000.0f) continue;

                    outPts[count].x = p[0];
                    outPts[count].y = p[1];
                    outPts[count].z = p[2];
                    outPts[count].order = *reinterpret_cast<const int32_t*>(lm + OFF_LM_ORDER);
                    outPts[count].isFinish = isFin ? 1 : 0;
                    outPts[count].isCp     = isCp ? 1 : 0;
                    ++count;
                }
            }
        }

        // Fallback: CGameCtnChallenge Blocks (grid center) when Landmarks array wasn't populated
        if (count == 0) {
            float sqSize = 32.0f;
            float sqHeight = 8.0f;
            if (*reinterpret_cast<const uint32_t*>(mapB + OFF_MAP_GRID_MODE) == 0u) {
                float s = *reinterpret_cast<const float*>(mapB + OFF_MAP_GRID_SQ_SIZE);
                float h = *reinterpret_cast<const float*>(mapB + OFF_MAP_GRID_SQ_HEIGHT);
                if (std::isfinite(s) && s > 1.0f && s < 256.0f) sqSize = s;
                if (std::isfinite(h) && h > 1.0f && h < 256.0f) sqHeight = h;
            }
            void* const* blocksPtr = *reinterpret_cast<void* const* const*>(mapB + OFF_MAP_BLOCKS_PTR);
            if (IsCanonAddr(blocksPtr) && blocksCnt > 0u) {
                const uint32_t safeCnt = (blocksCnt < 20000u) ? blocksCnt : 20000u;
                for (uint32_t i = 0; i < safeCnt && count < maxPts; ++i) {
                    void* blk = blocksPtr[i];
                    if (!IsCanonAddr(blk)) continue;
                    const char* blkB = static_cast<const char*>(blk);
                    void* bInfo = *reinterpret_cast<void* const*>(blkB + OFF_BLOCK_INFO);
                    if (!IsCanonAddr(bInfo)) continue;
                    uint32_t wpType = *reinterpret_cast<const uint32_t*>(
                        static_cast<const char*>(bInfo) + OFF_BLOCKINFO_WAYPOINT_TYPE);
                    if (wpType != 1u && wpType != 2u && wpType != 3u) continue;
                    uint32_t cx = *reinterpret_cast<const uint32_t*>(blkB + OFF_BLOCK_COORD_X);
                    uint32_t cy = *reinterpret_cast<const uint32_t*>(blkB + OFF_BLOCK_COORD_X + 4);
                    uint32_t cz = *reinterpret_cast<const uint32_t*>(blkB + OFF_BLOCK_COORD_X + 8);
                    if (cx > 1000u || cy > 1000u || cz > 1000u) continue;

                    outPts[count].x = (static_cast<float>(cx) + 0.5f) * sqSize;
                    outPts[count].y = static_cast<float>(cy) * sqHeight;
                    outPts[count].z = (static_cast<float>(cz) + 0.5f) * sqSize;
                    outPts[count].order = 0;
                    outPts[count].isFinish = (wpType == 1u || wpType == 3u) ? 1 : 0;
                    outPts[count].isCp     = (wpType == 2u) ? 1 : 0;
                    ++count;
                }
            }
        }
        (void)exeEnd;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
    return count;
}

bool GetRaceHudData(RaceHudData& outData) {
    outData = {};
    void* app = g_app.load(std::memory_order_relaxed);
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    if (!app || exeBase == 0 || exeSize == 0) {
        return false;
    }

    void* pg = nullptr;
    void* rootMap = nullptr;
    void* player = nullptr;
    uint32_t activeMenus = 0;
    uint32_t inGameMenuFlags = 0;
    if (!SafeReadRaceHudPtrs(app, exeBase, exeSize, &pg, &rootMap, &player, &activeMenus, &inGameMenuFlags) || !pg) {
        std::lock_guard<std::mutex> lock(g_raceHudMutex);
        g_prevCpProgress = 0;
        return false;
    }

    void* tmPlayer = (player && SafeObjectHasClassId(player, CLSID_CTrackManiaPlayer, exeBase, exeSize))
        ? player : nullptr;

    std::lock_guard<std::mutex> lock(g_raceHudMutex);
    if (!SafeReadRaceHudSnapshot(pg, rootMap, tmPlayer, activeMenus, inGameMenuFlags,
                                 exeBase, exeSize,
                                 g_cachedCpMap, g_cachedCpBlockCnt, g_cachedCpCount,
                                 &outData)) {
        outData = {};
        return false;
    }

    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    if (fgPid == GetCurrentProcessId() && (GetAsyncKeyState(VK_TAB) & 0x8000) != 0) {
        outData.tabScoreboardHeld = true;
        outData.isCleanRacing = false;
    }

    const uint64_t nowMs = GetTickCount64();
    const int32_t progressKey = (outData.curCpIndex > 0)
        ? (outData.curLap * 1024 + outData.curCpIndex)
        : 0;
    if (progressKey > 0 && progressKey != g_prevCpProgress) {
        g_lastCpCrossMs = nowMs;
    } else if (outData.raceState == 0 && outData.curCpIndex == 0 && outData.curRaceTimeMs <= 0) {
        g_lastCpCrossMs = 0;
    }
    g_prevCpProgress = progressKey;
    outData.lastCpCrossMs = g_lastCpCrossMs;

    if (outData.valid && IsCanonAddr(rootMap)) {
        if (rootMap != g_cachedWpMap || g_cachedCpBlockCnt != g_cachedWpBlockCnt) {
            uint32_t blkCnt = 0;
            g_cachedWaypointCount = SafeExtractMapWaypoints(
                app, pg, rootMap, exeBase, exeSize,
                g_cachedWaypoints, kMaxCachedWaypoints, &blkCnt);
            g_cachedWpMap = rootMap;
            g_cachedWpBlockCnt = blkCnt;
        }

        if (g_cachedWaypointCount > 0) {
            GmIso4 ch{};
            bool hasCh = false;
            {
                std::lock_guard<std::mutex> cLock(g_chassisMutex);
                if (g_carChassisMs != 0 && (nowMs - g_carChassisMs) < 350) {
                    ch = g_carChassis;
                    hasCh = true;
                }
            }
            if (hasCh) {
                const Vec3 carLeft = Normalize({ ch.xx, ch.yx, ch.zx }, { 1.0f, 0.0f, 0.0f });
                const Vec3 carDir  = Normalize({ ch.xz, ch.yz, ch.zz }, { 0.0f, 0.0f, 1.0f });
                const Vec3 carPos{ ch.tx, ch.ty, ch.tz };

                int cpNodes = 0;
                int finNodes = 0;
                int32_t cpOrders[kMaxCachedWaypoints] = {};
                for (int i = 0; i < g_cachedWaypointCount; ++i) {
                    if (g_cachedWaypoints[i].isCp) {
                        cpOrders[cpNodes++] = g_cachedWaypoints[i].order;
                    }
                    if (g_cachedWaypoints[i].isFinish) {
                        ++finNodes;
                    }
                }

                // Collect sorted unique checkpoint order numbers if defined by map
                int uniqueOrdCount = 0;
                int32_t uniqueOrds[kMaxCachedWaypoints] = {};
                if (cpNodes > 0) {
                    std::sort(cpOrders, cpOrders + cpNodes);
                    for (int i = 0; i < cpNodes; ++i) {
                        if (uniqueOrdCount == 0 || cpOrders[i] != uniqueOrds[uniqueOrdCount - 1]) {
                            uniqueOrds[uniqueOrdCount++] = cpOrders[i];
                        }
                    }
                }
                const bool useOrderedCps = (uniqueOrdCount >= 2);
                const bool wantFinish = (finNodes > 0) &&
                    ((outData.totalCheckpoints <= 0 && cpNodes == 0) ||
                     (outData.totalCheckpoints > 0 && outData.curCpIndex >= outData.totalCheckpoints));

                int bestIdx = -1;
                float bestScore = 1e30f;

                if (wantFinish) {
                    for (int i = 0; i < g_cachedWaypointCount; ++i) {
                        if (!g_cachedWaypoints[i].isFinish) continue;
                        const float dx = g_cachedWaypoints[i].x - carPos.x;
                        const float dy = g_cachedWaypoints[i].y - carPos.y;
                        const float dz = g_cachedWaypoints[i].z - carPos.z;
                        const float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < bestScore) {
                            bestScore = d2;
                            bestIdx = i;
                        }
                    }
                } else if (cpNodes > 0) {
                    if (useOrderedCps) {
                        const int ordIdx = std::clamp(outData.curCpIndex, 0, uniqueOrdCount - 1);
                        const int32_t targetOrder = uniqueOrds[ordIdx];
                        for (int i = 0; i < g_cachedWaypointCount; ++i) {
                            if (!g_cachedWaypoints[i].isCp || g_cachedWaypoints[i].order != targetOrder) continue;
                            const float dx = g_cachedWaypoints[i].x - carPos.x;
                            const float dy = g_cachedWaypoints[i].y - carPos.y;
                            const float dz = g_cachedWaypoints[i].z - carPos.z;
                            const float d2 = dx * dx + dy * dy + dz * dz;
                            if (d2 < bestScore) {
                                bestScore = d2;
                                bestIdx = i;
                            }
                        }
                    }
                    if (bestIdx < 0) {
                        // Unordered fallback: prefer closest CP >= 14m away (or ahead of car)
                        for (int pass = 0; pass < 2 && bestIdx < 0; ++pass) {
                            bestScore = 1e30f;
                            for (int i = 0; i < g_cachedWaypointCount; ++i) {
                                if (!g_cachedWaypoints[i].isCp) continue;
                                const float dx = g_cachedWaypoints[i].x - carPos.x;
                                const float dy = g_cachedWaypoints[i].y - carPos.y;
                                const float dz = g_cachedWaypoints[i].z - carPos.z;
                                const float d2 = dx * dx + dy * dy + dz * dz;
                                if (pass == 0 && d2 < (14.0f * 14.0f)) continue;
                                const float fwdDot = dx * carDir.x + dy * carDir.y + dz * carDir.z;
                                const float penalty = (pass == 0 && fwdDot < -4.0f) ? 4.0f : 1.0f;
                                if (d2 * penalty < bestScore) {
                                    bestScore = d2 * penalty;
                                    bestIdx = i;
                                }
                            }
                        }
                    }
                }

                if (bestIdx >= 0) {
                    const MapWaypoint& wp = g_cachedWaypoints[bestIdx];
                    const float dx = wp.x - carPos.x;
                    const float dy = wp.y - carPos.y;
                    const float dz = wp.z - carPos.z;
                    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const float fwdDot = dx * carDir.x + dy * carDir.y + dz * carDir.z;
                    const float rightDot = -(dx * carLeft.x + dy * carLeft.y + dz * carLeft.z);
                    outData.hasCompassTarget = true;
                    outData.compassTargetIsFinish = (wp.isFinish != 0);
                    outData.compassBearingRad = std::atan2(rightDot, fwdDot);
                    outData.compassDistMeters = std::isfinite(dist) ? dist : 0.0f;
                    outData.compassDeltaY = std::isfinite(dy) ? dy : 0.0f;
                }
            }
        }
    }

    return outData.valid;
}

void OnFrameEnd() {
    if (t_depth > 0) {
        uint32_t warnIdx = g_leakedStackLogCount.fetch_add(1, std::memory_order_relaxed);
        if (warnIdx < 5 || (warnIdx % 300) == 0) {
            LOG("WARNING: Unmatched BeginCamRender without EndCamRender at frame end (depth=%d); unwinding stack",
                t_depth);
        }
        for (int i = t_depth - 1; i >= 0; --i) {
            RestoreCameraEntryState(t_stack[i]);
        }
        t_depth = 0;
    }
    const bool inRaceNow = IsInRace();
    const bool inSmNow = !inRaceNow && IsInShootMania();
    if (inRaceNow || inSmNow || OpenXRManager::Get().IsEditorWorldPickActive()) {
        g_hasLastMenuOrigPick = false;
        g_lastMenuPickCam = nullptr;
    }
    if (!inSmNow) {
        std::lock_guard<std::mutex> lock(g_smMutex);
        if (g_smPlayspaceInited || g_smHasLastDiscontinuity) {
            g_smPlayspaceInited = false;
            g_smHasLastDiscontinuity = false;
            g_smLastDiscontinuityCount = 0;
            g_smLastCharBodyQuat[0] = g_smLastCharBodyQuat[1] = g_smLastCharBodyQuat[2] = 0.0f;
            g_smLastCharBodyQuat[3] = 1.0f;
            g_smPendingYaw = 0.0f;
            g_smPendingPitch = 0.0f;
        }
    }
    if (!inRaceNow) {
        bool clearedModel = false;
        {
            std::lock_guard<std::mutex> lock(g_telemetryMutex);
            const ULONGLONG now = GetTickCount64();
            if (g_vehicleTelemetryMs != 0 && (now - g_vehicleTelemetryMs) > 250) {
                clearedModel = (g_vehicleTelemetry.carModelName[0] != '\0');
                g_vehicleTelemetry.valid = false;
                g_vehicleTelemetry.carModelName[0] = '\0';
                g_vehicleTelemetryMs = 0;
                g_lastLoggedCarModel[0] = '\0';
            }
        }
        if (clearedModel) {
            g_carModelVersion.fetch_add(1, std::memory_order_release);
        }
    }
}

bool GetActiveModeKey(char* outBuf, size_t bufSize) {
    if (!outBuf || bufSize < 2) return false;
    outBuf[0] = '\0';

    void* app = g_app.load(std::memory_order_relaxed);
    if (!app) return false;

    char loadedTitle[96] = {};
    char mapTitle[96] = {};
    char vehicle[64] = {};
    char coll[64] = {};
    bool hasMap = false;

    if (!SafeReadModeComponents(app,
                                loadedTitle, sizeof(loadedTitle),
                                mapTitle, sizeof(mapTitle),
                                vehicle, sizeof(vehicle),
                                coll, sizeof(coll),
                                &hasMap)) {
        return false;
    }

    auto isPlaceholder = [](const char* s) -> bool {
        return !s || s[0] == '\0' ||
               _stricmp(s, "Unassigned") == 0 ||
               _stricmp(s, "Default") == 0 ||
               _stricmp(s, "None") == 0 ||
               _stricmp(s, "ManiaPlanet") == 0;
    };

    if (!hasMap && isPlaceholder(loadedTitle)) {
        return false;
    }

    const char* primary = !isPlaceholder(loadedTitle) ? loadedTitle
                        : (!isPlaceholder(mapTitle) ? mapTitle
                        : (!isPlaceholder(coll) ? coll : ""));
    const char* veh = !isPlaceholder(vehicle) ? vehicle
                    : (!isPlaceholder(coll) ? coll : "");

    if (primary[0] != '\0' && veh[0] != '\0' && _stricmp(primary, veh) != 0) {
        snprintf(outBuf, bufSize, "%s_%s", primary, veh);
    } else if (primary[0] != '\0') {
        snprintf(outBuf, bufSize, "%s", primary);
    } else if (veh[0] != '\0') {
        snprintf(outBuf, bufSize, "%s", veh);
    } else {
        return false;
    }

    return outBuf[0] != '\0';
}

bool GetActiveCarProfileKey(char* outBuf, size_t bufSize, char* outLegacyFallback, size_t fallbackSize) {
    if (outLegacyFallback && fallbackSize > 0) outLegacyFallback[0] = '\0';
    if (!outBuf || bufSize < 2) return false;
    outBuf[0] = '\0';

    char legacy[128] = {};
    bool hasLegacy = GetActiveModeKey(legacy, sizeof(legacy));
    if (hasLegacy && outLegacyFallback && fallbackSize > 1) {
        snprintf(outLegacyFallback, fallbackSize, "%s", legacy);
    }

    auto isGenericCar = [](const char* s) -> bool {
        return !s || s[0] == '\0' ||
               _stricmp(s, "Unassigned") == 0 ||
               _stricmp(s, "Default") == 0 ||
               _stricmp(s, "None") == 0 ||
               _stricmp(s, "ManiaPlanet") == 0 ||
               _stricmp(s, "CarCommon") == 0 ||
               _stricmp(s, "Vehicle") == 0 ||
               _stricmp(s, "MainBody") == 0;
    };

    if (IsInShootMania()) {
        if (hasLegacy) {
            snprintf(outBuf, bufSize, "SM_%s", legacy);
            return true;
        }
        snprintf(outBuf, bufSize, "SM_Default");
        return true;
    }

    if (IsInRace()) {
        char liveModel[64] = {};
        {
            std::lock_guard<std::mutex> lock(g_telemetryMutex);
            const uint64_t now = GetTickCount64();
            if (g_vehicleTelemetry.valid && g_vehicleTelemetryMs != 0 && (now - g_vehicleTelemetryMs) < 1500) {
                snprintf(liveModel, sizeof(liveModel), "%s", g_vehicleTelemetry.carModelName);
            }
        }
        if (!isGenericCar(liveModel)) {
            snprintf(outBuf, bufSize, "Car_%s", liveModel);
            return true;
        }
    }

    void* app = g_app.load(std::memory_order_relaxed);
    if (app) {
        char loadedTitle[96] = {};
        char mapTitle[96] = {};
        char vehicle[64] = {};
        char coll[64] = {};
        bool hasMap = false;
        if (SafeReadModeComponents(app,
                                   loadedTitle, sizeof(loadedTitle),
                                   mapTitle, sizeof(mapTitle),
                                   vehicle, sizeof(vehicle),
                                   coll, sizeof(coll),
                                   &hasMap) &&
            !isGenericCar(vehicle)) {
            snprintf(outBuf, bufSize, "Car_%s", vehicle);
            return true;
        }
    }

    if (hasLegacy) {
        snprintf(outBuf, bufSize, "%s", legacy);
        return true;
    }
    return false;
}

uint32_t GetCarModelVersion() {
    return g_carModelVersion.load(std::memory_order_acquire);
}

void GetLastSceneDepthParams(float& outNearZ, float& outFarZ, uint32_t& outZMode) {
    outNearZ = g_lastSceneNearZ.load(std::memory_order_relaxed);
    outFarZ  = g_lastSceneFarZ.load(std::memory_order_relaxed);
    outZMode = g_lastSceneZMode.load(std::memory_order_relaxed);
}

bool GetLastCameraWorldPos(float outPos[3]) {
    if (!outPos || !g_lastWorldCamValid.load(std::memory_order_relaxed)) {
        return false;
    }
    outPos[0] = g_lastWorldCamX.load(std::memory_order_relaxed);
    outPos[1] = g_lastWorldCamY.load(std::memory_order_relaxed);
    outPos[2] = g_lastWorldCamZ.load(std::memory_order_relaxed);
    return std::isfinite(outPos[0]) && std::isfinite(outPos[1]) && std::isfinite(outPos[2]);
}

uintptr_t GetCurrentRootMapPtr() {
    return g_currentRootMapPtr.load(std::memory_order_relaxed);
}

bool IsDualEyeHookReady() {
    return g_installed.load(std::memory_order_acquire) &&
           g_origRenderFrame != nullptr &&
           g_origEndStereoEye != nullptr;
}

bool IsRearMirrorHookReady() {
    return g_installed.load(std::memory_order_acquire) &&
           g_origRenderFrame != nullptr &&
           g_origRenderOverlaysInner != nullptr &&
           g_origEndStereoEye != nullptr;
}

bool IsRearMirrorPassActive() {
    return g_rearMirrorPassActive.load(std::memory_order_acquire);
}

bool IsSpectatorOrReplay() {
    return g_cachedIsSpectatorOrReplay.load(std::memory_order_relaxed);
}

bool IsTabletopDioramaActive() {
    return g_cachedTabletopActive.load(std::memory_order_relaxed);
}

void ResetTabletopReplayState() {
    std::lock_guard<std::mutex> lock(g_tabletopMutex);
    g_tabletopPan[0] = 0.0f;
    g_tabletopPan[1] = 0.0f;
    g_tabletopPan[2] = 0.0f;
    g_tabletopYaw = 0.0f;
    g_tabletopPitch = -0.48f;
    g_tabletopCockpitOverride = false;
    g_tabletopHasSmoothTarget = false;
    g_tabletopLastFrameMs = 0;
}

void ApplyTabletopCameraDelta(const TabletopCameraDelta& delta) {
    if (!delta.hasInput) return;

    if (delta.toggleCockpitView) {
        bool nextCockpit = false;
        bool enableTabletop = false;
        {
            std::lock_guard<std::mutex> lock(GetVRConfigMutex());
            enableTabletop = GetVRConfig().enableTabletopReplay;
        }
        {
            std::lock_guard<std::mutex> lock(g_tabletopMutex);
            g_tabletopCockpitOverride = !g_tabletopCockpitOverride;
            nextCockpit = g_tabletopCockpitOverride;
        }
        const bool isSpec = g_cachedIsSpectatorOrReplay.load(std::memory_order_relaxed);
        g_cachedTabletopActive.store(enableTabletop && isSpec && !nextCockpit, std::memory_order_relaxed);
        LOG("Tabletop Replay view toggled -> %s", nextCockpit ? "1:1 Cockpit/Normal Cam" : "Tabletop Diorama");
        return;
    }

    if (delta.resetPose) {
        std::lock_guard<std::mutex> lock(g_tabletopMutex);
        g_tabletopPan[0] = 0.0f;
        g_tabletopPan[1] = 0.0f;
        g_tabletopPan[2] = 0.0f;
        g_tabletopYaw = 0.0f;
        g_tabletopPitch = -0.48f;
    }

    {
        std::lock_guard<std::mutex> lock(g_tabletopMutex);
        if (std::isfinite(delta.panX)) g_tabletopPan[0] = std::clamp(g_tabletopPan[0] + delta.panX, -250.0f, 250.0f);
        if (std::isfinite(delta.panY)) g_tabletopPan[1] = std::clamp(g_tabletopPan[1] + delta.panY, -120.0f, 250.0f);
        if (std::isfinite(delta.panZ)) g_tabletopPan[2] = std::clamp(g_tabletopPan[2] + delta.panZ, -250.0f, 250.0f);
        if (std::isfinite(delta.yawDelta)) g_tabletopYaw = WrapAnglePi(g_tabletopYaw + delta.yawDelta);
        if (std::isfinite(delta.pitchDelta)) g_tabletopPitch = std::clamp(g_tabletopPitch + delta.pitchDelta, -1.35f, 0.25f);
    }

    if (std::isfinite(delta.scaleMul) && std::fabs(delta.scaleMul - 1.0f) > 1e-4f) {
        std::lock_guard<std::mutex> lock(GetVRConfigMutex());
        VRConfig& cfg = GetVRConfig();
        cfg.tabletopReplayScale = std::clamp(cfg.tabletopReplayScale * delta.scaleMul, 2.0f, 40.0f);
    }
}

bool IsPhotoModeActive() {
    return g_photoModeActive.load(std::memory_order_relaxed) &&
           g_cachedIsSpectatorOrReplay.load(std::memory_order_relaxed);
}

void SetPhotoModeActive(bool on) {
    if (on && !g_cachedIsSpectatorOrReplay.load(std::memory_order_relaxed)) {
        g_photoModeActive.store(false, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> pl(g_photoCamMutex);
    if (on && !g_photoModeActive.load(std::memory_order_relaxed)) {
        g_photoCamSeeded = false;
    }
    g_photoModeActive.store(on, std::memory_order_relaxed);
    LOG("VR Photo Mode -> %s", on ? "ON (Free 6DoF)" : "OFF");
}

void TogglePhotoMode() {
    SetPhotoModeActive(!IsPhotoModeActive());
}

void ResetPhotoCamToCurrent() {
    std::lock_guard<std::mutex> pl(g_photoCamMutex);
    g_photoCamSeeded = false;
}

void ApplyPhotoCamMove(float rightM, float upM, float fwdM, float deltaYawRad) {
    std::lock_guard<std::mutex> pl(g_photoCamMutex);
    if (!g_photoCamSeeded) return;
    if (std::isfinite(deltaYawRad)) {
        g_photoCamYaw = WrapAnglePi(g_photoCamYaw + deltaYawRad);
    }
    const float cy = std::cos(g_photoCamYaw);
    const float sy = std::sin(g_photoCamYaw);
    if (std::isfinite(rightM)) {
        g_photoCamPos[0] += -cy * rightM;
        g_photoCamPos[2] +=  sy * rightM;
    }
    if (std::isfinite(fwdM)) {
        g_photoCamPos[0] += sy * fwdM;
        g_photoCamPos[2] += cy * fwdM;
    }
    if (std::isfinite(upM)) {
        g_photoCamPos[1] += upM;
    }
}

static bool SafeReadChatFromApp(void* app, uintptr_t exeBase, uintptr_t exeSize, VRChatSnapshot& outSnap) {
    outSnap = {};
    if (!app || exeBase == 0 || exeSize == 0) return false;
    const uintptr_t exeEnd = exeBase + exeSize;
    __try {
        void* net = *reinterpret_cast<void* const*>(static_cast<const char*>(app) + OFF_APP_NETWORK);
        if (!HasExeVtable(net, exeBase, exeEnd)) return false;
        const char* nb = static_cast<const char*>(net);
        const uint32_t cnt = *reinterpret_cast<const uint32_t*>(nb + OFF_NET_CHAT_LINES_CNT);
        if (cnt > 64u) return false;
        if (cnt == 0u) {
            outSnap.valid = true;
            outSnap.lineCount = 0;
            return true;
        }
        const MwStrView* rawLines = *reinterpret_cast<const MwStrView* const*>(nb + OFF_NET_CHAT_LINES_PTR);
        const MwStrView* fmtLines = *reinterpret_cast<const MwStrView* const*>(nb + OFF_NET_CHAT_FMT_PTR);
        const MwStrView* src = (IsCanonAddr(fmtLines)) ? fmtLines : (IsCanonAddr(rawLines) ? rawLines : nullptr);
        if (!src) return false;

        int outIdx = 0;
        const uint32_t start = (cnt > static_cast<uint32_t>(VRChatSnapshot::kMaxLines))
            ? (cnt - static_cast<uint32_t>(VRChatSnapshot::kMaxLines))
            : 0u;
        for (uint32_t i = start; i < cnt && outIdx < VRChatSnapshot::kMaxLines; ++i) {
            const MwStrView& sv = src[i];
            if (!IsCanonAddr(sv.ptr) || sv.len == 0u || sv.len > 512u) {
                if (src == fmtLines && IsCanonAddr(rawLines)) {
                    const MwStrView& rv = rawLines[i];
                    if (IsCanonAddr(rv.ptr) && rv.len > 0u && rv.len <= 512u) {
                        const size_t n = (rv.len < 255u) ? size_t(rv.len) : 255u;
                        memcpy(outSnap.lines[outIdx], rv.ptr, n);
                        outSnap.lines[outIdx][n] = '\0';
                        ++outIdx;
                    }
                }
                continue;
            }
            const size_t n = (sv.len < 255u) ? size_t(sv.len) : 255u;
            memcpy(outSnap.lines[outIdx], sv.ptr, n);
            outSnap.lines[outIdx][n] = '\0';
            ++outIdx;
        }
        outSnap.lineCount = outIdx;
        outSnap.valid = true;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outSnap = {};
        return false;
    }
}

bool GetChatSnapshot(VRChatSnapshot& outChat) {
    const uint64_t nowMs = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_chatMutex);
        if (g_chatLastPollMs != 0 && (nowMs - g_chatLastPollMs) < 100ULL) {
            outChat = g_chatCache;
            return g_chatCache.valid;
        }
    }
    void* app = g_app.load(std::memory_order_relaxed);
    const uintptr_t exeBase = g_exeBase.load(std::memory_order_relaxed);
    const uintptr_t exeSize = g_exeSize.load(std::memory_order_relaxed);
    VRChatSnapshot snap{};
    const bool ok = SafeReadChatFromApp(app, exeBase, exeSize, snap);
    std::lock_guard<std::mutex> lk(g_chatMutex);
    g_chatLastPollMs = nowMs;
    if (ok) {
        uint64_t h = 1469598103934665603ULL;
        h ^= static_cast<uint64_t>(snap.lineCount);
        h *= 1099511628211ULL;
        for (int i = 0; i < snap.lineCount; ++i) {
            for (const char* p = snap.lines[i]; *p; ++p) {
                h ^= static_cast<unsigned char>(*p);
                h *= 1099511628211ULL;
            }
            h ^= 0xFFu;
            h *= 1099511628211ULL;
        }
        if (h != g_chatLastHash) {
            g_chatLastHash = h;
            ++g_chatCache.seq;
            g_chatCache.lastChangeMs = (snap.lineCount > 0) ? nowMs : 0;
        }
        g_chatCache.lineCount = snap.lineCount;
        for (int i = 0; i < snap.lineCount; ++i) {
            memcpy(g_chatCache.lines[i], snap.lines[i], 256);
        }
        g_chatCache.valid = true;
    } else {
        g_chatCache.valid = false;
    }
    outChat = g_chatCache;
    return outChat.valid;
}

bool GetActiveEnvKey(char* outKey, size_t cap, uint32_t* outMapChangeSeq) {
    if (!outKey || cap < 2) return false;
    outKey[0] = '\0';
    uintptr_t curMap = g_currentRootMapPtr.load(std::memory_order_relaxed);
    if (curMap != 0) {
        uintptr_t prev = g_lastSeenMapPtrForSeq.exchange(curMap, std::memory_order_relaxed);
        if (curMap != prev && prev != 0) {
            g_mapChangeSeq.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (outMapChangeSeq) {
        *outMapChangeSeq = g_mapChangeSeq.load(std::memory_order_relaxed);
    }
    if (IsInShootMania()) {
        snprintf(outKey, cap, "Storm");
        return true;
    }
    char loadedTitle[128] = {};
    char mapTitle[128] = {};
    char vehicle[128] = {};
    char coll[128] = {};
    bool hasMap = false;
    void* app = g_app.load(std::memory_order_relaxed);
    if (app) {
        SafeReadModeComponents(app, loadedTitle, sizeof(loadedTitle),
                               mapTitle, sizeof(mapTitle), vehicle, sizeof(vehicle),
                               coll, sizeof(coll), &hasMap);
    }
    const char* src = (coll[0] != '\0') ? coll : (mapTitle[0] != '\0' ? mapTitle : loadedTitle);
    if (!src || src[0] == '\0') return false;
    if (_stricmp(src, "Canyon") == 0 || strstr(src, "Canyon") != nullptr) { snprintf(outKey, cap, "Canyon"); return true; }
    if (_stricmp(src, "Valley") == 0 || strstr(src, "Valley") != nullptr) { snprintf(outKey, cap, "Valley"); return true; }
    if (_stricmp(src, "Lagoon") == 0 || strstr(src, "Lagoon") != nullptr) { snprintf(outKey, cap, "Lagoon"); return true; }
    if (_stricmp(src, "Stadium") == 0 || strstr(src, "Stadium") != nullptr) { snprintf(outKey, cap, "Stadium"); return true; }
    if (_stricmp(src, "Storm") == 0 || strstr(src, "SMStorm") != nullptr || strstr(src, "ShootMania") != nullptr) { snprintf(outKey, cap, "Storm"); return true; }
    std::string san = SanitizeProfileKey(src);
    if (san.empty()) return false;
    snprintf(outKey, cap, "%s", san.c_str());
    return true;
}

} // namespace GameHooks
