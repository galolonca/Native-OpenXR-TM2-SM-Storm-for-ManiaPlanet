#pragma once

#include <cstddef>
#include <cstdint>

struct GmIso4 {
    float xx, xy, xz;
    float yx, yy, yz;
    float zx, zy, zz;
    float tx, ty, tz;
};
static_assert(sizeof(GmIso4) == 48, "GmIso4 size mismatch");

struct GmFrustum {
    uint32_t isOrtho;
    float tanLeft;
    float tanBottom;
    float nearZ;
    float tanRight;
    float tanTop;
    float farZ;
};
static_assert(sizeof(GmFrustum) == 28, "GmFrustum size mismatch");

enum EditorKind : int {
    EDITOR_NONE = 0,
    EDITOR_MAP = 1,
    EDITOR_PAINTER = 2,
    EDITOR_MESH = 3,
    EDITOR_ITEM_VEHICLE = 4,
    EDITOR_MEDIATRACKER = 5,
    EDITOR_OTHER = 6
};

struct EditorCameraDelta {
    float panFwd = 0.0f;      // meters in camera horizontal forward
    float panRight = 0.0f;    // meters in camera horizontal right
    float panUp = 0.0f;       // meters vertical
    float orbitYaw = 0.0f;    // radians
    float orbitPitch = 0.0f;  // radians
    float zoomScale = 1.0f;   // multiplicative (>1 zooms out, <1 zooms in)
    bool  resetPan = false;   // reset turntable pan/height offset
    bool  hasInput = false;
};

struct PainterCommand {
    float scaleDelta = 0.0f;       // Painter_AdjustScale (0xA1EBA0)
    float rollDelta = 0.0f;        // Painter_AdjustRoll (0xA1E7E0), radians
    float opacityDelta = 0.0f;     // Painter_AdjustOpacity (0xA1E830)
    float shininessDelta = 0.0f;   // Painter_AdjustShininess (0xA1E860)
    bool  toggleSymmetry = false;  // Painter_ToggleSymmetry (0xA221D0)
    bool  toggleEyedropper = false;// Painter_ToggleColorPicker (0xA21750)
    bool  undo = false;            // Painter_Undo (0xA26DE0)
    bool  redo = false;            // Painter_Redo (0xA26E80)
    bool  resetRoll = false;       // Reset [painter + 0x404] = 0.0f
    bool  hasCommand = false;
};

struct PainterLiveState {
    bool valid = false;
    int  mode = 0;            // [painter + 0x18]: 1=Fill, 2=Brush, 3=Sticker, 4=Layer, 6=Team
    bool symmetryOn = false;  // [painter + 0x4D0] != 0
    bool eyedropperOn = false;// [painter + 0x4C8] != 0
};

struct WheelTelemetry {
    bool     contact = false;
    uint32_t materialId = 0;
    float    slipCoef = 0.0f;
    bool     skidding = false;
    bool     offRoad = false;
};

struct VehicleTelemetry {
    bool  valid = false;
    float speedMs = 0.0f;          // signed forward m/s (vis + 0x528)
    int   displaySpeedKmh = 0;     // abs(speedMs) * 3.6f
    float inputSteer = 0.0f;       // [-1..+1] (vis + 0x4C0)
    float inputGas = 0.0f;         // [0..1] (vis + 0x4C4)
    bool  isBraking = false;       // (vis + 0x4CC) != 0
    float engineRpm = 0.0f;        // RPM (vis + 0x5E8)
    int   engineGear = 1;          // 0=R/N, 1..5 (vis + 0x5F4)
    bool  isTurbo = false;         // (vis + 0x604) != 0
    float turboRatio = 0.0f;       // [0..1] (1.0f - *(vis + 0x608))
    bool  isSliding = false;       // (vis + 0x610) != 0
    int   wheelsContact = 0;       // 0..4
    int   wheelsSkidding = 0;      // 0..4
    float maxWheelSlip = 0.0f;     // max slip coef across contacting wheels
    bool  offRoadSurface = false;  // contacting wheel on dirt/grass/sand/snow/rock/wood/grate
    WheelTelemetry wheels[4];      // per-wheel contact, material, slip & skid
    uint32_t primarySurfaceMat = 0;
    float gForceLatM = 0.0f;       // integrated cockpit G-force offset (meters @ strength=1.0)
    float gForceVertM = 0.0f;
    float gForceLonM = 0.0f;
    float lookToApexYawRad = 0.0f; // integrated look-to-apex yaw (radians @ strength=1.0)
    float carAngVelMag = 0.0f;     // rad/s chassis angular velocity (for Comfort Vignette)
    float carImpactG = 0.0f;       // sudden speed/landing shock magnitude [0..1]
    bool  justLanded = false;      // wheelsContact 0 -> >0 transition
    bool  justShiftedGear = false; // gear changed while moving
    uint64_t lastLandMs = 0;
    uint64_t lastShiftMs = 0;
    uint64_t lastImpactMs = 0;
    float lastImpactStrength = 0.0f;
    char  carModelName[64] = {};   // sanitized live 3D car model name
};

struct RaceHudData {
    bool     valid = false;
    bool     isCleanRacing = false;      // Safe to hide standard 2D race UI (auto-shows on finish/intro/pause/tab/podium)
    int32_t  uiSequence = 0;             // EUISequence (1 = Playing)
    int32_t  raceState = 0;              // ERaceState (0=BeforeStart, 1=Running, 2=Finished, 3=Eliminated)
    int32_t  scoreTableVis = 0;          // EVisibility (4 = ForcedVisible)
    bool     tabScoreboardHeld = false;
    uint32_t inGameMenuFlags = 0;        // bit0=InGameMenuDisplayed, bit1=DialogFrame0..2, bit2=ClassicDialog

    int32_t  arenaNowMs = 0;
    int32_t  raceStartTimeMs = 0;
    int32_t  lapStartTimeMs = 0;
    int32_t  curRaceTimeMs = 0;          // <0 during countdown (-remMs), >=0 while running
    int32_t  curLapTimeMs = 0;

    int32_t  curCpIndex = 0;             // Number of checkpoints crossed in current race/lap
    int32_t  totalCheckpoints = 0;       // From RootMap->Blocks (EWayPointType == 2), cached per map
    int32_t  lastCpTimeMs = -1;
    bool     hasSplitDelta = false;
    int32_t  lastCpDeltaMs = 0;          // curCpTime - bestRaceCpTime (negative = faster/cyan, positive = slower/red)
    uint64_t lastCpCrossMs = 0;          // GetTickCount64() when curCpIndex changed (for 3s split flash)

    bool     hasCompassTarget = false;
    bool     compassTargetIsFinish = false;
    float    compassBearingRad = 0.0f;   // 0=ahead, +right, -left, +/-pi=behind
    float    compassDistMeters = 0.0f;
    float    compassDeltaY = 0.0f;

    bool     isLapRace = false;
    int32_t  curLap = 1;
    int32_t  totalLaps = 1;
    int32_t  nbRespawns = 0;

    int32_t  rank = 0;                   // 1-based continuous rank (0 if unavailable)
    int32_t  playerCount = 0;            // Players buffer count
    int32_t  bestRaceTimeMs = -1;
    int32_t  prevRaceTimeMs = -1;
    int32_t  authorTimeMs = -1;
    int32_t  goldTimeMs = -1;
    int32_t  silverTimeMs = -1;
    int32_t  bronzeTimeMs = -1;
};

enum SmWeaponId : int {
    SM_WPN_NONE    = 0,
    SM_WPN_LASER   = 1,
    SM_WPN_ROCKET  = 2,
    SM_WPN_NUCLEUS = 3,
    SM_WPN_ARROW   = 5,
    SM_WPN_MISSILE = 6
};

struct ShootManiaLiveState {
    bool active = false;
    bool inGameMenu = false;
    bool inFirstPerson = true;
    bool hasCharVis = false;
    float charAimYaw = 0.0f;
    float charAimPitch = 0.0f;
    float playspaceYaw = 0.0f;
};

struct ShootManiaHudData {
    bool     valid = false;
    bool     isCleanCombat = false;
    bool     isSpawned = false;
    int32_t  uiSequence = 0;
    int32_t  scoreTableVis = 0;
    bool     tabScoreboardHeld = false;
    uint32_t inGameMenuFlags = 0;

    int32_t  armor = 0;
    int32_t  armorMax = 0;
    bool     hasShield = false;

    int32_t  stamina = 0;
    int32_t  staminaMax = 10000;
    float    staminaRatio = 1.0f;
    int32_t  energy = 0;
    float    energyLevel = 0.0f;
    bool     isUsingStamina = false;

    int32_t  curWeapon = 0;
    bool     isActionWeapon = false;
    int32_t  curAmmo = 0;
    int32_t  curAmmoMax = 0;
    int32_t  curAmmoUnit = 1000;
    int32_t  ammoShots = 0;
    int32_t  ammoMaxShots = 0;
    float    ammoChargeFrac = 0.0f;

    int32_t  arenaNowMs = 0;
    int32_t  startTimeMs = -1;
    int32_t  endTimeMs = -1;
    int32_t  remainingMs = 0;
    bool     isCountdown = false;
    int32_t  clan = 0;
    int32_t  playerCount = 0;
    int32_t  points = 0;
    int32_t  roundPoints = 0;
    int32_t  eliminations = 0;
    int32_t  deaths = 0;
    int32_t  damageInflicted = 0;
    int32_t  damageTaken = 0;

    uint64_t lastShotMs = 0;
    int32_t  lastShotWeapon = 0;
    uint32_t shotEventSeq = 0;
    uint64_t lastHitTakenMs = 0;
    int32_t  lastDamageTakenDelta = 0;
    uint32_t hitTakenEventSeq = 0;
    uint64_t lastHitInflictedMs = 0;
    uint32_t hitInflictedEventSeq = 0;
    uint64_t lastElimMs = 0;
    uint32_t elimEventSeq = 0;

    bool     lastHitHasDir = false;
    float    lastHitWorldDir[3] = { 0.0f, 0.0f, 0.0f };
    float    camFwdW[3] = { 0.0f, 0.0f, 1.0f };
    float    camLeftW[3] = { 1.0f, 0.0f, 0.0f };
};

struct VRChatSnapshot {
    static constexpr int kMaxLines = 8;
    char     lines[kMaxLines][256] = {};
    int      lineCount = 0;
    uint32_t seq = 0;
    uint64_t lastChangeMs = 0;
    bool     valid = false;
};

struct TabletopCameraDelta {
    float panX = 0.0f;
    float panY = 0.0f;
    float panZ = 0.0f;
    float yawDelta = 0.0f;
    float pitchDelta = 0.0f;
    float scaleMul = 1.0f;
    bool  resetPose = false;
    bool  toggleCockpitView = false;
    bool  hasInput = false;
};

namespace GameHooks {
    bool Install();
    void Uninstall();
    bool IsInstalled();
    bool IsDualEyeHookReady();
    bool IsRearMirrorHookReady();
    bool IsRearMirrorPassActive();
    bool IsInRace();
    bool IsInShootMania();
    bool IsInEditor();
    bool IsSpectatorOrReplay();
    bool IsTabletopDioramaActive();
    void ApplyTabletopCameraDelta(const TabletopCameraDelta& delta);
    void ResetTabletopReplayState();
    bool IsPhotoModeActive();
    void SetPhotoModeActive(bool on);
    void TogglePhotoMode();
    void ResetPhotoCamToCurrent();
    void ApplyPhotoCamMove(float rightM, float upM, float fwdM, float deltaYawRad);
    bool GetChatSnapshot(VRChatSnapshot& outChat);
    bool GetActiveEnvKey(char* outKey, size_t cap, uint32_t* outMapChangeSeq = nullptr);
    EditorKind GetEditorKind();
    bool HasActiveMenus();
    bool GetActiveEditorClassName(char* outBuf, size_t bufSize);
    bool GetPainterLiveState(PainterLiveState& outState);
    bool GetVehicleTelemetry(VehicleTelemetry& outTel);
    bool GetRaceHudData(RaceHudData& outData);
    bool GetShootManiaLiveState(ShootManiaLiveState& outState);
    bool GetShootManiaHudData(ShootManiaHudData& outData);
    void OnFrameEnd();
    bool GetActiveModeKey(char* outBuf, size_t bufSize);
    bool GetActiveCarProfileKey(char* outBuf, size_t bufSize, char* outLegacyFallback, size_t fallbackSize);
    uint32_t GetCarModelVersion();
    void GetLastSceneDepthParams(float& outNearZ, float& outFarZ, uint32_t& outZMode);
    bool GetLastCameraWorldPos(float outPos[3]);
    uintptr_t GetCurrentRootMapPtr();
}
