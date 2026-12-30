#include "vr_autotest.h"

#ifdef TM2VR_NO_AUTOTEST

namespace VRAutotest {

void Initialize() {}
void Shutdown(bool) {}
bool IsActive() { return false; }
bool IsMockHmdEnabled() { return false; }
bool GetOverrideSwapChainSize(uint32_t&, uint32_t&) { return false; }
void OnWindowAttached(HWND) {}
void OnFlatPresent(ID3D11Device*, ID3D11DeviceContext*, IDXGISwapChain*, ID3D11Texture2D*) {}
void OnMockHmdPresent(ID3D11Device*, ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11Texture2D*, bool, bool) {}
void GetMockHmdPose(float& outYawRad, float& outPitchRad, float outPosOffset[3]) {
    outYawRad = 0.0f;
    outPitchRad = 0.0f;
    if (outPosOffset) {
        outPosOffset[0] = 0.0f;
        outPosOffset[1] = 0.0f;
        outPosOffset[2] = 0.0f;
    }
}

} // namespace VRAutotest

#else

#include "tmvs_bridge.h"
#include "vr_rtx.h"
#include "vr_config.h"
#include "game_hooks.h"
#include "log.h"
#include "MinHook.h"
#include "image.h"

#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

// Inline GUID literals so ZERO external ole32/uuid static imports are emitted.
static constexpr GUID kClsidMMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static constexpr GUID kIidIMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static constexpr GUID kIidIAudioSessionManager2 = {
    0x77AA99A0, 0x1BD6, 0x484F, { 0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F }
};
static constexpr GUID kIidIAudioSessionControl2 = {
    0xBFB7FF88, 0x7239, 0x4FC9, { 0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D }
};
static constexpr GUID kIidISimpleAudioVolume = {
    0x87CE5498, 0x68D6, 0x44E5, { 0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8 }
};

constexpr int kAlGainParam = 0x100A; // AL_GAIN
constexpr int kOffscreenX = -32000;
constexpr int kOffscreenY = -32000;
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

using PFN_ShowWindow          = BOOL(WINAPI*)(HWND, int);
using PFN_SetForegroundWindow = BOOL(WINAPI*)(HWND);
using PFN_BringWindowToTop    = BOOL(WINAPI*)(HWND);
using PFN_SetWindowPos        = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using PFN_AlListenerf         = void(__cdecl*)(int, float);
using PFN_CoInitializeEx      = HRESULT(WINAPI*)(LPVOID, DWORD);
using PFN_CoCreateInstance    = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using PFN_CoUninitialize      = void(WINAPI*)(void);

struct ScriptedInput {
    double triggerSec = 0.0;
    double holdEndSec = 0.0;
    bool isClick = false;
    bool isHold = false;
    bool pressed = false;
    float u = 0.5f;
    float v = 0.5f;
    UINT vk = 0;
    bool fired = false;
};

struct ShotSpec {
    const char* name;
    int skyMode;
    float skyRotDeg;
    float fogDensity;
    float bhMoon;
    float headlights;
    bool keepStaleAurora;
    int rtxMode;     // 1 = Voxel, 2 = DXR
    int rtxQuality;  // 0..2
    float giStrength;
    float reflStrength;
    float shadowStrength;
    float maxRange;
    int debugView;   // 0..4
    int warmupFrames;
    bool triggerSelfTest;
    float yawDeg;
    float pitchDeg;
    int stylePreset;   // 0=Classic, 1=Photoreal, 2=Cinematic Neon
    int toneCurve;     // 0=Engine, 1=TMVS, 2=ACES, 3=AgX
    float contrast;
    float saturation;
    float vibrance;
    float bloom;
    int reflectQuality; // 0=Low, 1=Medium, 2=High
    float temperature;
    float shadowTint;
};

struct ImageStats {
    float meanLuma = 0.0f;
    float maxLuma = 0.0f;
    float meanR = 0.0f;
    float meanG = 0.0f;
    float meanB = 0.0f;
    float pctDark = 0.0f;
    float pctClipped = 0.0f;
    float pctGreenDom = 0.0f;
};

// Global state
std::atomic<bool> g_initialized{ false };
std::atomic<bool> g_active{ false };
std::atomic<bool> g_mockHmd{ false };
std::atomic<bool> g_muteStop{ false };
std::atomic<bool> g_oalHooked{ false };
std::atomic<bool> g_winHooksInstalled{ false };
std::atomic<bool> g_exiting{ false };
std::atomic<HWND> g_gameHwnd{ nullptr };

HANDLE g_muteThread = nullptr;
std::wstring g_outDir;
std::string g_scenario;
uint32_t g_overrideW = 1280;
uint32_t g_overrideH = 720;
double g_maxSec = 75.0;
std::vector<ScriptedInput> g_scriptedInputs;

// Mock HMD pose atomics
std::atomic<float> g_mockYawRad{ 0.0f };
std::atomic<float> g_mockPitchRad{ 0.0f };

// Win32 & OpenAL originals
PFN_ShowWindow          g_origShowWindow = nullptr;
PFN_SetForegroundWindow g_origSetForegroundWindow = nullptr;
PFN_BringWindowToTop    g_origBringWindowToTop = nullptr;
PFN_SetWindowPos        g_origSetWindowPos = nullptr;
PFN_AlListenerf         g_origAlListenerf = nullptr;

// Scenario state machine (render thread)
std::mutex g_capMutex;
bool g_clockStarted = false;
ULONGLONG g_startTickMs = 0;
ULONGLONG g_lastDiagTickMs = 0;
int g_diagCount = 0;
bool g_ready = false;
int g_readyStreak = 0;
int g_carWaitFrames = 0;
int g_shotIdx = -1;
int g_shotWarmup = 0;
int g_perfFrames = 0;
ULONGLONG g_perfStartMs = 0;
bool g_selfTestFiredForShot = false;
bool g_flatWaitLogged = false;

// Cached staging/resolve textures for PNG readback
ID3D11Texture2D* g_stagingTex = nullptr;
ID3D11Texture2D* g_resolveTex = nullptr;
UINT g_stageW = 0, g_stageH = 0;
DXGI_FORMAT g_stageFmt = DXGI_FORMAT_UNKNOWN;
UINT g_resolveSamples = 1;

bool IsOwnProcessTopLevel(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return false;
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    return (style & WS_CHILD) == 0;
}

bool IsOwnProcessWindow(HWND hwnd) {
    if (!hwnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid == GetCurrentProcessId();
}

void ForceWindowBackgroundAndOffscreen(HWND hwnd) {
    if (!IsOwnProcessTopLevel(hwnd)) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    LONG_PTR wantedEx = (ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) & ~LONG_PTR(WS_EX_APPWINDOW);
    if (wantedEx != ex) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, wantedEx);
    }
    const UINT flags = SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_NOZORDER;
    if (g_origSetWindowPos) {
        g_origSetWindowPos(hwnd, HWND_BOTTOM, kOffscreenX, kOffscreenY, 0, 0,
                           SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER);
    } else {
        SetWindowPos(hwnd, HWND_BOTTOM, kOffscreenX, kOffscreenY, 0, 0,
                     SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER);
    }
    (void)flags;
}

BOOL WINAPI Hooked_ShowWindow(HWND hwnd, int nCmdShow) {
    if (IsOwnProcessTopLevel(hwnd)) {
        if (nCmdShow == SW_SHOW || nCmdShow == SW_SHOWNORMAL ||
            nCmdShow == SW_SHOWMAXIMIZED || nCmdShow == SW_RESTORE ||
            nCmdShow == SW_SHOWDEFAULT || nCmdShow == SW_SHOWMINIMIZED) {
            nCmdShow = SW_SHOWNOACTIVATE;
        }
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        LONG_PTR wantedEx = (ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) & ~LONG_PTR(WS_EX_APPWINDOW);
        if (wantedEx != ex) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, wantedEx);
        }
        BOOL r = g_origShowWindow ? g_origShowWindow(hwnd, nCmdShow) : FALSE;
        if (g_origSetWindowPos) {
            g_origSetWindowPos(hwnd, HWND_BOTTOM, kOffscreenX, kOffscreenY, 0, 0,
                               SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOOWNERZORDER);
        }
        return r;
    }
    return g_origShowWindow ? g_origShowWindow(hwnd, nCmdShow) : FALSE;
}

BOOL WINAPI Hooked_SetForegroundWindow(HWND hwnd) {
    if (IsOwnProcessWindow(hwnd)) return TRUE;
    return g_origSetForegroundWindow ? g_origSetForegroundWindow(hwnd) : FALSE;
}

BOOL WINAPI Hooked_BringWindowToTop(HWND hwnd) {
    if (IsOwnProcessWindow(hwnd)) return TRUE;
    return g_origBringWindowToTop ? g_origBringWindowToTop(hwnd) : FALSE;
}

BOOL WINAPI Hooked_SetWindowPos(HWND hwnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags) {
    if (IsOwnProcessTopLevel(hwnd)) {
        hWndInsertAfter = HWND_BOTTOM;
        uFlags |= (SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (!(uFlags & SWP_NOMOVE)) {
            X = kOffscreenX;
            Y = kOffscreenY;
        }
    }
    return g_origSetWindowPos ? g_origSetWindowPos(hwnd, hWndInsertAfter, X, Y, cx, cy, uFlags) : FALSE;
}

void __cdecl Hooked_AlListenerf(int param, float value) {
    if (!g_muteStop.load(std::memory_order_acquire) && param == kAlGainParam) {
        value = 0.0f;
    }
    if (g_origAlListenerf) {
        g_origAlListenerf(param, value);
    }
}

void EnsureWindowHooksInstalled() {
    if (g_winHooksInstalled.exchange(true)) return;
    MH_STATUS ms = MH_Initialize();
    if (ms != MH_OK && ms != MH_ERROR_ALREADY_INITIALIZED) {
        LOG("AUTOTEST: MH_Initialize returned %d", static_cast<int>(ms));
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;

    auto hookApi = [&](const char* name, void* detour, void** orig) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(u32, name));
        if (!fn) return;
        if (MH_CreateHook(fn, detour, orig) == MH_OK) {
            MH_EnableHook(fn);
        }
    };
    hookApi("ShowWindow",          reinterpret_cast<void*>(Hooked_ShowWindow),          reinterpret_cast<void**>(&g_origShowWindow));
    hookApi("SetForegroundWindow", reinterpret_cast<void*>(Hooked_SetForegroundWindow), reinterpret_cast<void**>(&g_origSetForegroundWindow));
    hookApi("BringWindowToTop",    reinterpret_cast<void*>(Hooked_BringWindowToTop),    reinterpret_cast<void**>(&g_origBringWindowToTop));
    hookApi("SetWindowPos",        reinterpret_cast<void*>(Hooked_SetWindowPos),        reinterpret_cast<void**>(&g_origSetWindowPos));
}

void TryHookAndMuteOpenAL() {
    HMODULE oal = GetModuleHandleA("OpenAL64_bundled.dll");
    if (!oal) oal = GetModuleHandleA("OpenAL32_bundled.dll");
    if (!oal) return;

    if (!g_oalHooked.load(std::memory_order_acquire)) {
        void* fn = reinterpret_cast<void*>(GetProcAddress(oal, "alListenerf"));
        if (fn && MH_CreateHook(fn, reinterpret_cast<void*>(Hooked_AlListenerf),
                                reinterpret_cast<void**>(&g_origAlListenerf)) == MH_OK) {
            MH_EnableHook(fn);
            g_oalHooked.store(true, std::memory_order_release);
            LOG("AUTOTEST: Hooked OpenAL alListenerf (AL_GAIN forced to 0.0)");
        }
    }
    if (g_origAlListenerf) {
        g_origAlListenerf(kAlGainParam, 0.0f);
    }
}

void SetSessionMuteOnDevice(IMMDevice* pDev, DWORD myPid, bool mute) {
    if (!pDev) return;
    IAudioSessionManager2* pMgr = nullptr;
    if (SUCCEEDED(pDev->Activate(kIidIAudioSessionManager2, CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&pMgr))) && pMgr) {
        IAudioSessionEnumerator* pSessions = nullptr;
        if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSessions)) && pSessions) {
            int count = 0;
            if (SUCCEEDED(pSessions->GetCount(&count))) {
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* pCtrl = nullptr;
                    if (SUCCEEDED(pSessions->GetSession(i, &pCtrl)) && pCtrl) {
                        IAudioSessionControl2* pCtrl2 = nullptr;
                        if (SUCCEEDED(pCtrl->QueryInterface(kIidIAudioSessionControl2,
                                                            reinterpret_cast<void**>(&pCtrl2))) && pCtrl2) {
                            DWORD sessPid = 0;
                            if (SUCCEEDED(pCtrl2->GetProcessId(&sessPid)) && sessPid == myPid) {
                                ISimpleAudioVolume* pVol = nullptr;
                                if (SUCCEEDED(pCtrl->QueryInterface(kIidISimpleAudioVolume,
                                                                    reinterpret_cast<void**>(&pVol))) && pVol) {
                                    pVol->SetMute(mute ? TRUE : FALSE, nullptr);
                                    pVol->SetMasterVolume(mute ? 0.0f : 1.0f, nullptr);
                                    pVol->Release();
                                }
                            }
                            pCtrl2->Release();
                        }
                        pCtrl->Release();
                    }
                }
            }
            pSessions->Release();
        }
        pMgr->Release();
    }
}

void MuteOwnCoreAudioSessions(PFN_CoCreateInstance pfnCoCreateInstance, bool mute) {
    if (!pfnCoCreateInstance) return;
    IMMDeviceEnumerator* pEnum = nullptr;
    if (FAILED(pfnCoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                   kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&pEnum))) || !pEnum) {
        return;
    }
    const DWORD myPid = GetCurrentProcessId();
    IMMDeviceCollection* pCol = nullptr;
    if (SUCCEEDED(pEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &pCol)) && pCol) {
        UINT devCount = 0;
        if (SUCCEEDED(pCol->GetCount(&devCount))) {
            for (UINT d = 0; d < devCount; ++d) {
                IMMDevice* pDev = nullptr;
                if (SUCCEEDED(pCol->Item(d, &pDev)) && pDev) {
                    SetSessionMuteOnDevice(pDev, myPid, mute);
                    pDev->Release();
                }
            }
        }
        pCol->Release();
    } else {
        IMMDevice* pDev = nullptr;
        if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDev)) && pDev) {
            SetSessionMuteOnDevice(pDev, myPid, mute);
            pDev->Release();
        }
    }
    pEnum->Release();
}

DWORD WINAPI AutotestAudioMuteThread(LPVOID) {
    HMODULE ole32 = LoadLibraryA("ole32.dll");
    PFN_CoInitializeEx pCoInit = ole32 ? reinterpret_cast<PFN_CoInitializeEx>(GetProcAddress(ole32, "CoInitializeEx")) : nullptr;
    PFN_CoCreateInstance pCoCreate = ole32 ? reinterpret_cast<PFN_CoCreateInstance>(GetProcAddress(ole32, "CoCreateInstance")) : nullptr;
    PFN_CoUninitialize pCoUninit = ole32 ? reinterpret_cast<PFN_CoUninitialize>(GetProcAddress(ole32, "CoUninitialize")) : nullptr;

    HRESULT hrCo = E_FAIL;
    if (pCoInit) {
        hrCo = pCoInit(nullptr, 0x0 /* COINIT_MULTITHREADED */);
    }

    while (!g_muteStop.load(std::memory_order_acquire)) {
        TryHookAndMuteOpenAL();
        if (pCoCreate && (SUCCEEDED(hrCo) || hrCo == S_FALSE)) {
            MuteOwnCoreAudioSessions(pCoCreate, true);
        }
        Sleep(50);
    }

    // Restore persisted Windows Core Audio session mute/volume before exit
    if (pCoCreate && (SUCCEEDED(hrCo) || hrCo == S_FALSE)) {
        MuteOwnCoreAudioSessions(pCoCreate, false);
    }

    if (pCoUninit && (hrCo == S_OK || hrCo == S_FALSE)) {
        pCoUninit();
    }
    return 0;
}

void CreateDirsRecursive(const std::wstring& dir) {
    if (dir.empty()) return;
    std::wstring cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        wchar_t ch = dir[i];
        cur.push_back(ch);
        if ((ch == L'\\' || ch == L'/') && cur.size() > 3) {
            CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

std::string ReadEnvStr(const char* name) {
    char buf[1024] = {};
    DWORD n = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) return {};
    return std::string(buf, n);
}

std::wstring ReadEnvWStr(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(MAX_PATH * 2));
    if (n == 0 || n >= MAX_PATH * 2) return {};
    return std::wstring(buf, n);
}

void ParseClickScript(const std::string& raw) {
    g_scriptedInputs.clear();
    if (raw.empty()) return;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t semi = raw.find(';', pos);
        std::string tok = (semi == std::string::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
        pos = (semi == std::string::npos) ? raw.size() : semi + 1;

        size_t at = tok.find('@');
        if (at == std::string::npos) continue;
        std::string cmd = tok.substr(0, at);
        double sec = std::atof(tok.substr(at + 1).c_str());

        ScriptedInput ev{};
        ev.triggerSec = (std::max)(0.0, sec);
        if (cmd.rfind("click:", 0) == 0) {
            float u = 0.5f, v = 0.5f;
            if (sscanf_s(cmd.c_str() + 6, "%f,%f", &u, &v) == 2) {
                ev.isClick = true;
                ev.u = std::clamp(u, 0.0f, 1.0f);
                ev.v = std::clamp(v, 0.0f, 1.0f);
                g_scriptedInputs.push_back(ev);
            }
        } else if (cmd.rfind("hold:", 0) == 0) {
            std::string keyName = cmd.substr(5);
            double dur = 4.0;
            std::string secStr = tok.substr(at + 1);
            size_t comma = secStr.find(',');
            if (comma != std::string::npos) {
                sec = std::atof(secStr.substr(0, comma).c_str());
                dur = (std::max)(0.2, std::atof(secStr.substr(comma + 1).c_str()));
            }
            UINT vk = 0;
            if (keyName == "up") vk = VK_UP;
            else if (keyName == "w") vk = 'W';
            else if (keyName == "down") vk = VK_DOWN;
            else if (keyName == "s") vk = 'S';
            if (vk != 0) {
                ev.triggerSec = (std::max)(0.0, sec);
                ev.holdEndSec = ev.triggerSec + dur;
                ev.isHold = true;
                ev.vk = vk;
                g_scriptedInputs.push_back(ev);
            }
        } else if (cmd == "enter") {
            ev.vk = VK_RETURN;
            g_scriptedInputs.push_back(ev);
        } else if (cmd == "space") {
            ev.vk = VK_SPACE;
            g_scriptedInputs.push_back(ev);
        } else if (cmd == "esc") {
            ev.vk = VK_ESCAPE;
            g_scriptedInputs.push_back(ev);
        }
    }
    LOG("AUTOTEST: Loaded %zu scripted PostMessage inputs", g_scriptedInputs.size());
}

void DispatchScriptedInputs(double elapsedSec) {
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;
    for (auto& ev : g_scriptedInputs) {
        if (ev.isHold) {
            if (!ev.pressed && elapsedSec >= ev.triggerSec) {
                ev.pressed = true;
                UINT sc = MapVirtualKeyW(ev.vk, MAPVK_VK_TO_VSC);
                LPARAM lpDown = 1 | (static_cast<LPARAM>(sc) << 16);
                PostMessageW(hwnd, WM_KEYDOWN, ev.vk, lpDown);
                LOG("AUTOTEST: Hold START vk=0x%X at %.1fs (until %.1fs)", ev.vk, elapsedSec, ev.holdEndSec);
            } else if (ev.pressed && !ev.fired && elapsedSec >= ev.holdEndSec) {
                ev.fired = true;
                UINT sc = MapVirtualKeyW(ev.vk, MAPVK_VK_TO_VSC);
                LPARAM lpUp = 1 | (static_cast<LPARAM>(sc) << 16) | (1LL << 30) | (1LL << 31);
                PostMessageW(hwnd, WM_KEYUP, ev.vk, lpUp);
                LOG("AUTOTEST: Hold END vk=0x%X at %.1fs", ev.vk, elapsedSec);
            }
            continue;
        }
        if (ev.fired || elapsedSec < ev.triggerSec) continue;
        ev.fired = true;
        if (ev.isClick) {
            RECT rc{};
            if (GetClientRect(hwnd, &rc)) {
                int cw = (std::max)(1L, rc.right - rc.left);
                int ch = (std::max)(1L, rc.bottom - rc.top);
                int cx = static_cast<int>(ev.u * cw);
                int cy = static_cast<int>(ev.v * ch);
                LPARAM lp = MAKELPARAM(cx, cy);
                PostMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
                PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                PostMessageW(hwnd, WM_LBUTTONUP, 0, lp);
                LOG("AUTOTEST: Posted click (%.3f, %.3f -> %d,%d) at %.1fs", ev.u, ev.v, cx, cy, elapsedSec);
            }
        } else if (ev.vk != 0) {
            UINT sc = MapVirtualKeyW(ev.vk, MAPVK_VK_TO_VSC);
            LPARAM lpDown = 1 | (static_cast<LPARAM>(sc) << 16);
            LPARAM lpUp = 1 | (static_cast<LPARAM>(sc) << 16) | (1LL << 30) | (1LL << 31);
            PostMessageW(hwnd, WM_KEYDOWN, ev.vk, lpDown);
            PostMessageW(hwnd, WM_KEYUP, ev.vk, lpUp);
            LOG("AUTOTEST: Posted key vk=0x%X at %.1fs", ev.vk, elapsedSec);
        }
    }
}

void ReleaseCaptureTextures() {
    if (g_stagingTex) { g_stagingTex->Release(); g_stagingTex = nullptr; }
    if (g_resolveTex) { g_resolveTex->Release(); g_resolveTex = nullptr; }
    g_stageW = 0;
    g_stageH = 0;
    g_stageFmt = DXGI_FORMAT_UNKNOWN;
    g_resolveSamples = 1;
}

DXGI_FORMAT ResolveTypedColorFmt(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        default: return fmt;
    }
}

bool CaptureTextureToPng(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                         ID3D11Texture2D* srcTex, const char* fileName, ImageStats& outStats) {
    outStats = {};
    if (!dev || !ctx || !srcTex || !fileName || g_outDir.empty()) return false;

    D3D11_TEXTURE2D_DESC sd{};
    srcTex->GetDesc(&sd);
    if (sd.Width == 0 || sd.Height == 0) return false;

    DXGI_FORMAT typedFmt = ResolveTypedColorFmt(sd.Format);
    if (g_stagingTex == nullptr || g_stageW != sd.Width || g_stageH != sd.Height ||
        g_stageFmt != typedFmt || g_resolveSamples != sd.SampleDesc.Count) {
        ReleaseCaptureTextures();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = sd.Width;
        td.Height = sd.Height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = typedFmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_stagingTex)) || !g_stagingTex) {
            LOG("AUTOTEST: CreateTexture2D staging failed (%ux%u fmt=%d)", sd.Width, sd.Height, static_cast<int>(typedFmt));
            return false;
        }
        if (sd.SampleDesc.Count > 1) {
            td.Usage = D3D11_USAGE_DEFAULT;
            td.CPUAccessFlags = 0;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_resolveTex)) || !g_resolveTex) {
                ReleaseCaptureTextures();
                return false;
            }
        }
        g_stageW = sd.Width;
        g_stageH = sd.Height;
        g_stageFmt = typedFmt;
        g_resolveSamples = sd.SampleDesc.Count;
    }

    if (sd.SampleDesc.Count > 1 && g_resolveTex) {
        ctx->ResolveSubresource(g_resolveTex, 0, srcTex, 0, typedFmt);
        ctx->CopyResource(g_stagingTex, g_resolveTex);
    } else {
        ctx->CopySubresourceRegion(g_stagingTex, 0, 0, 0, 0, srcTex, 0, nullptr);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = ctx->Map(g_stagingTex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        LOG("AUTOTEST: Staging Map failed (hr=0x%08X)", static_cast<unsigned>(hr));
        return false;
    }

    const int w = static_cast<int>(sd.Width);
    const int h = static_cast<int>(sd.Height);
    std::vector<unsigned char> rgb(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);

    const bool isBgra = (typedFmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
                         typedFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                         typedFmt == DXGI_FORMAT_B8G8R8X8_UNORM ||
                         typedFmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
    const bool isR10 = (typedFmt == DXGI_FORMAT_R10G10B10A2_UNORM);

    double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumL = 0.0;
    double maxL = 0.0;
    uint64_t darkCount = 0, clipCount = 0, greenDomCount = 0;
    const uint64_t totalPx = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);

    for (int y = 0; y < h; ++y) {
        const uint8_t* srcRow = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        unsigned char* dstRow = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 3u;
        for (int x = 0; x < w; ++x) {
            unsigned char r = 0, g = 0, b = 0;
            if (isR10) {
                uint32_t packed = 0;
                std::memcpy(&packed, srcRow + x * 4, 4);
                r = static_cast<unsigned char>((packed & 0x3FFu) >> 2);
                g = static_cast<unsigned char>(((packed >> 10) & 0x3FFu) >> 2);
                b = static_cast<unsigned char>(((packed >> 20) & 0x3FFu) >> 2);
            } else if (isBgra) {
                b = srcRow[x * 4 + 0];
                g = srcRow[x * 4 + 1];
                r = srcRow[x * 4 + 2];
            } else {
                r = srcRow[x * 4 + 0];
                g = srcRow[x * 4 + 1];
                b = srcRow[x * 4 + 2];
            }
            dstRow[x * 3 + 0] = r;
            dstRow[x * 3 + 1] = g;
            dstRow[x * 3 + 2] = b;

            const double rf = r / 255.0;
            const double gf = g / 255.0;
            const double bf = b / 255.0;
            const double lum = 0.2126 * rf + 0.7152 * gf + 0.0722 * bf;
            sumR += rf; sumG += gf; sumB += bf; sumL += lum;
            if (lum > maxL) maxL = lum;
            if (lum < 0.05) ++darkCount;
            if (lum > 0.98) ++clipCount;
            if (gf > rf * 1.18 && gf > bf * 1.12 && gf > 0.12) ++greenDomCount;
        }
    }
    ctx->Unmap(g_stagingTex, 0);

    outStats.meanR = static_cast<float>(sumR / totalPx);
    outStats.meanG = static_cast<float>(sumG / totalPx);
    outStats.meanB = static_cast<float>(sumB / totalPx);
    outStats.meanLuma = static_cast<float>(sumL / totalPx);
    outStats.maxLuma = static_cast<float>(maxL);
    outStats.pctDark = static_cast<float>(100.0 * darkCount / totalPx);
    outStats.pctClipped = static_cast<float>(100.0 * clipCount / totalPx);
    outStats.pctGreenDom = static_cast<float>(100.0 * greenDomCount / totalPx);

    std::wstring wName(fileName, fileName + std::strlen(fileName));
    std::wstring fullPath = g_outDir;
    if (!fullPath.empty() && fullPath.back() != L'\\' && fullPath.back() != L'/') fullPath.push_back(L'\\');
    fullPath += wName;

    bool ok = tmshaders::image::writePng(fullPath, rgb.data(), w, h);
    if (!ok) {
        LOG("AUTOTEST: writePng FAILED for %s", fileName);
    }
    return ok;
}

const ShotSpec kFlatFullShots[] = {
    { "01_bh_dxr_final.png",           3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 40, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "02_bh_dxr_split_ab.png",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 1, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "03_bh_dxr_dbg_refl.png",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 2, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "04_bh_dxr_dbg_gi.png",          3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 3, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "05_bh_dxr_dbg_shadow.png",      3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "06_bh_dxr_motion.png",          3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "07_bh_voxel_final.png",         3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "08_bh_voxel_dbg_gi.png",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 3, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "09_aurora_dxr_final.png",       4, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "10_bh_stale_aurora_check.png",  3, 150.0f, 0.35f, 1.0f, 0.0f, true,  2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "11_day_sun_dxr_final.png",      1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "12_day_sun_dxr_dbg_shadow.png", 1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 15, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
};

const ShotSpec kFlatQuickShots[] = {
    kFlatFullShots[0],
    kFlatFullShots[3],
    kFlatFullShots[4],
    kFlatFullShots[6],
    kFlatFullShots[10],
};

const ShotSpec kShowcaseShots[] = {
    { "01_bh_dxr_classic.png",           3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 40, true,  0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 2,  0.08f, 0.25f },
    { "02_bh_dxr_photoreal_high.png",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,  0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "03_bh_dxr_cinematic_high.png",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "04_bh_dxr_photoreal_low.png",     3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, false, 0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 0,  0.04f, 0.15f },
    { "05_bh_dxr_cinematic_refl.png",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 2, 15, false, 0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "06_bh_vox_photoreal_med.png",     3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 1,  0.04f, 0.15f },
    { "07_bh_vox_cinematic_high.png",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "08_day_dxr_photoreal_high.png",   1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,  0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "09_day_dxr_cinematic_high.png",   1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "10_aurora_dxr_cinematic_high.png",4, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
};

const ShotSpec kMockVrShots[] = {
    { "vr_01_bh_dxr_yaw0",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 40, true,   0.0f,  0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "vr_02_bh_dxr_yawP25",  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 25.0f,  5.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "vr_03_bh_dxr_yawM25",  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false,-25.0f, -5.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "vr_04_bh_voxel_yaw0",  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,   0.0f,  0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
    { "vr_05_day_dxr_yaw0",   1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,   0.0f,  0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 1, 0.08f, 0.25f },
};

const ShotSpec kShowcaseVrShots[] = {
    { "vr_01_bh_dxr_photoreal_high",     3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 40, true,   0.0f,  0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "vr_02_bh_dxr_cinematic_high",     3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "vr_03_bh_dxr_cinematic_med_yaw25",3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 25.0f,  5.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "vr_04_bh_vox_cinematic_med",      3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "vr_05_day_dxr_photoreal_high",    1, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,   0.0f,  0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
};

const ShotSpec kFoliageShots[] = {
    { "fol_01_rtx_off.png",              3, 150.0f, 0.35f, 1.0f, 0.0f, false, 0, 0, 0.0f, 0.0f, 0.0f, 96.0f, 0, 25, false,  0.0f,  0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 0,  0.08f, 0.25f },
    { "fol_02_dxr_cinematic_high.png",   3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "fol_03_dxr_photoreal_high.png",   3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false,  0.0f,  0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "fol_04_dxr_dbg_shadow.png",       3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 15, false,  0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "fol_05_dxr_dbg_refl.png",         3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 2, 15, false,  0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
};

const ShotSpec kMovingCarShots[] = {
    { "move_01_t0.png",                  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "move_02_t1.png",                  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "move_03_t2.png",                  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "move_04_t3.png",                  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "move_05_dbg_shadow.png",          3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 15, true,   0.0f,  0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
};

const ShotSpec kPerfVrShots[] = {
    { "perf_01_dxr_high_rhigh", 3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "perf_02_dxr_bal_rmed",   3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 1, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "perf_03_dxr_perf_rlow",  3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 0, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 0, -0.06f, 0.55f },
    { "perf_04_vox_bal_rlow",   3, 150.0f, 0.35f, 1.0f, 0.0f, false, 1, 1, 1.0f, 1.0f, 1.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 0, -0.06f, 0.55f },
    { "perf_05_rtx_off",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 0, 0, 0.0f, 0.0f, 0.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 0, 1, 1.06f, 1.08f, 0.25f, 0.09f, 0,  0.08f, 0.25f },
};

const ShotSpec kPitchFlickerShots[] = {
    { "pf_01_pitch0_f0",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f,   0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "pf_02_pitch0_f1",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0,  2, false, 0.0f,   0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "pf_03_pitchUp",          3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, false, 0.0f,  28.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "pf_04_pitchDown",        3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 20, false, 0.0f, -22.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
    { "pf_05_dbg_shadow",       3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 15, false, 0.0f, -10.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 1, -0.06f, 0.55f },
};

const ShotSpec kPhotorealShots[] = {
    { "pr_01_day_dxr_photoreal.png",   1, 150.0f, 0.28f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 50, true,  0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_02_day_dxr_split_ab.png",    1, 150.0f, 0.28f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 1, 20, false, 0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_03_day_dxr_dbg_refl.png",    1, 150.0f, 0.28f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 2, 20, false, 0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_04_day_dxr_dbg_gi.png",      1, 150.0f, 0.28f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 3, 20, false, 0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_05_day_dxr_dbg_shadow.png",  1, 150.0f, 0.28f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 4, 20, false, 0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_06_sunset_dxr_photoreal.png",1, 230.0f, 0.35f, 0.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 30, true,  0.0f, 0.0f, 1, 3, 1.06f, 1.08f, 0.26f, 0.10f, 2,  0.14f, 0.28f },
    { "pr_07_bh_dxr_cinematic.png",    3, 150.0f, 0.35f, 1.0f, 0.0f, false, 2, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f, 0.0f, 2, 3, 1.11f, 1.18f, 0.36f, 0.16f, 2, -0.06f, 0.55f },
    { "pr_08_day_vox_photoreal.png",   1, 150.0f, 0.28f, 0.0f, 0.0f, false, 1, 2, 1.0f, 1.0f, 1.0f, 96.0f, 0, 35, true,  0.0f, 0.0f, 1, 3, 1.04f, 1.05f, 0.22f, 0.06f, 2,  0.04f, 0.15f },
    { "pr_09_day_rtx_off.png",         1, 150.0f, 0.28f, 0.0f, 0.0f, false, 0, 0, 0.0f, 0.0f, 0.0f, 96.0f, 0, 25, false, 0.0f, 0.0f, 0, 1, 1.04f, 1.05f, 0.22f, 0.06f, 0,  0.04f, 0.15f },
};

void ApplyShotSpec(const ShotSpec& spec) {
    TMVSBridge::ApplyAutotestLook(spec.skyMode, spec.skyRotDeg, spec.fogDensity,
                                  spec.bhMoon, spec.headlights, spec.keepStaleAurora,
                                  spec.toneCurve, spec.contrast, spec.saturation,
                                  spec.vibrance, spec.bloom, spec.temperature, spec.shadowTint);
    VRRtxSettings rs{};
    rs.mode = spec.rtxMode;
    rs.quality = spec.rtxQuality;
    rs.reflectQuality = spec.reflectQuality;
    rs.giStrength = spec.giStrength;
    rs.reflectStrength = spec.reflStrength;
    rs.shadowStrength = spec.shadowStrength;
    rs.maxRange = spec.maxRange;
    rs.debugView = spec.debugView;
    ApplyRtxStylePreset(rs, spec.stylePreset);
    TMVSBridge::SetAutotestRtxOverride(rs);

    g_mockYawRad.store(spec.yawDeg * kDegToRad, std::memory_order_relaxed);
    g_mockPitchRad.store(spec.pitchDeg * kDegToRad, std::memory_order_relaxed);
    g_selfTestFiredForShot = false;
    g_shotWarmup = spec.warmupFrames;
    g_perfFrames = 0;
    g_perfStartMs = 0;
    LOG("AUTOTEST: ApplyShot '%s' (sky=%d stale=%d rtx=%d rq=%d style=%d tc=%d dbg=%d yaw=%.0f pitch=%.0f warmup=%d)",
        spec.name, spec.skyMode, spec.keepStaleAurora ? 1 : 0, spec.rtxMode, spec.reflectQuality, spec.stylePreset,
        spec.toneCurve, spec.debugView, spec.yawDeg, spec.pitchDeg, spec.warmupFrames);
}

void FinishAutotest(const char* reason) {
    if (g_exiting.exchange(true)) return;
    LOG("AUTOTEST_COMPLETE reason=%s", reason ? reason : "done");
    g_muteStop.store(true, std::memory_order_release);
    if (g_muteThread) {
        if (WaitForSingleObject(g_muteThread, 600) == WAIT_OBJECT_0) {
            CloseHandle(g_muteThread);
            g_muteThread = nullptr;
        }
    }
    ReleaseCaptureTextures();
    ExitProcess(0);
}

void LogSceneDiag(const char* tag, double elapsedSec) {
    bool fx = false, cam = false, dep = false, car = false;
    float ms0 = 0.0f, ms1 = 0.0f;
    TMVSBridge::GetAutotestSceneInfo(fx, cam, dep, car, ms0, ms1);
    VRRtxStatus rtxSt{};
    VRRtx::GetStatus(rtxSt);
    VehicleTelemetry tel{};
    if (GameHooks::IsInstalled()) GameHooks::GetVehicleTelemetry(tel);
    LOG("AUTOTEST[%s] t=%.1fs fx=%d cam=%d dep=%d car=%d inRace=%d replay=%d menus=%d spd=%d rtx=%d(%s) gpu=%.1f/%.1fms",
        tag, elapsedSec, fx ? 1 : 0, cam ? 1 : 0, dep ? 1 : 0, car ? 1 : 0,
        GameHooks::IsInstalled() && GameHooks::IsInRace() ? 1 : 0,
        GameHooks::IsInstalled() && GameHooks::IsSpectatorOrReplay() ? 1 : 0,
        GameHooks::IsInstalled() && GameHooks::HasActiveMenus() ? 1 : 0,
        tel.displaySpeedKmh, rtxSt.activeMode, rtxSt.statusText, ms0, ms1);
}

void TickCommonWatchdogAndDiag(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                               ID3D11Texture2D* captureTex, double& outElapsedSec) {
    const ULONGLONG now = GetTickCount64();
    if (!g_clockStarted) {
        g_clockStarted = true;
        g_startTickMs = now;
        g_lastDiagTickMs = now;
        LOG("AUTOTEST: First Present received (scenario=%s mockHmd=%d maxSec=%.0f outDir=%ls)",
            g_scenario.c_str(), g_mockHmd.load() ? 1 : 0, g_maxSec, g_outDir.c_str());
    }
    outElapsedSec = static_cast<double>(now - g_startTickMs) / 1000.0;
    DispatchScriptedInputs(outElapsedSec);

    if (outElapsedSec >= g_maxSec) {
        ImageStats st{};
        if (captureTex) CaptureTextureToPng(dev, ctx, captureTex, "timeout_diag.png", st);
        LogSceneDiag("TIMEOUT", outElapsedSec);
        LOG("AUTOTEST: timeout_diag stats luma=%.3f max=%.3f dark=%.1f%% clip=%.1f%% green=%.1f%%",
            st.meanLuma, st.maxLuma, st.pctDark, st.pctClipped, st.pctGreenDom);
        FinishAutotest("timeout");
    }

    if (g_scenario == "diag") {
        if ((now - g_lastDiagTickMs) >= 3000ULL) {
            g_lastDiagTickMs = now;
            ++g_diagCount;
            char name[64] = {};
            snprintf(name, sizeof(name), "diag_%02d.png", g_diagCount);
            ImageStats st{};
            CaptureTextureToPng(dev, ctx, captureTex, name, st);
            LogSceneDiag(name, outElapsedSec);
            LOG("AUTOTEST: Shot %s stats luma=%.3f max=%.3f rgb=(%.3f,%.3f,%.3f) dark=%.1f%% clip=%.1f%% green=%.1f%%",
                name, st.meanLuma, st.maxLuma, st.meanR, st.meanG, st.meanB, st.pctDark, st.pctClipped, st.pctGreenDom);
            if (g_diagCount >= 5) {
                FinishAutotest("diag_done");
            }
        }
    }
}

} // namespace

namespace VRAutotest {

void Initialize() {
    if (g_initialized.exchange(true)) return;
    std::string en = ReadEnvStr("TM2VR_AUTOTEST");
    if (en != "1") return;

    g_active.store(true, std::memory_order_release);
    std::string mk = ReadEnvStr("TM2VR_MOCK_HMD");
    g_mockHmd.store(mk == "1", std::memory_order_release);

    g_outDir = ReadEnvWStr(L"TM2VR_AUTOTEST_DIR");
    if (g_outDir.empty()) {
        g_outDir = L"tm2vr_autotest_out";
    }
    CreateDirsRecursive(g_outDir);

    g_scenario = ReadEnvStr("TM2VR_AUTOTEST_SCENARIO");
    if (g_scenario.empty()) {
        g_scenario = g_mockHmd.load() ? "mock_vr" : "full";
    }

    std::string ws = ReadEnvStr("TM2VR_AUTOTEST_W");
    std::string hs = ReadEnvStr("TM2VR_AUTOTEST_H");
    if (!ws.empty()) g_overrideW = std::clamp(static_cast<uint32_t>(std::atoi(ws.c_str())), 640u, 2560u);
    if (!hs.empty()) g_overrideH = std::clamp(static_cast<uint32_t>(std::atoi(hs.c_str())), 360u, 1440u);

    std::string ms = ReadEnvStr("TM2VR_AUTOTEST_MAX_SEC");
    if (!ms.empty()) g_maxSec = std::clamp(std::atof(ms.c_str()), 10.0, 300.0);

    ParseClickScript(ReadEnvStr("TM2VR_AUTOTEST_CLICK"));

    EnsureWindowHooksInstalled();
    g_muteStop.store(false, std::memory_order_release);
    g_muteThread = CreateThread(nullptr, 0, AutotestAudioMuteThread, nullptr, 0, nullptr);
    LOG("AUTOTEST: Active (scenario=%s mockHmd=%d size=%ux%u maxSec=%.0f)",
        g_scenario.c_str(), g_mockHmd.load() ? 1 : 0, g_overrideW, g_overrideH, g_maxSec);
}

void Shutdown(bool processTerminating) {
    if (!g_active.load(std::memory_order_relaxed)) return;
    TMVSBridge::ClearAutotestRtxOverride();
    g_muteStop.store(true, std::memory_order_release);
    if (!processTerminating && g_muteThread) {
        WaitForSingleObject(g_muteThread, 1000);
        CloseHandle(g_muteThread);
        g_muteThread = nullptr;
    }
    if (!processTerminating) {
        ReleaseCaptureTextures();
    }
}

bool IsActive() {
    return g_active.load(std::memory_order_relaxed);
}

bool IsMockHmdEnabled() {
    return g_active.load(std::memory_order_relaxed) && g_mockHmd.load(std::memory_order_relaxed);
}

bool GetOverrideSwapChainSize(uint32_t& outW, uint32_t& outH) {
    if (!g_active.load(std::memory_order_relaxed)) return false;
    outW = g_overrideW;
    outH = g_overrideH;
    return true;
}

void OnWindowAttached(HWND hwnd) {
    if (!g_active.load(std::memory_order_relaxed) || !hwnd) return;
    HWND prev = g_gameHwnd.exchange(hwnd, std::memory_order_acq_rel);
    if (prev != hwnd) {
        LOG("AUTOTEST: Attached game HWND=%p (forcing background/offscreen/noactivate)", hwnd);
    }
    ForceWindowBackgroundAndOffscreen(hwnd);
}

void GetMockHmdPose(float& outYawRad, float& outPitchRad, float outPosOffset[3]) {
    outYawRad = g_mockYawRad.load(std::memory_order_relaxed);
    outPitchRad = g_mockPitchRad.load(std::memory_order_relaxed);
    if (outPosOffset) {
        outPosOffset[0] = 0.0f;
        outPosOffset[1] = 0.0f;
        outPosOffset[2] = 0.0f;
    }
}

void OnFlatPresent(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain*, ID3D11Texture2D* backBuffer) {
    if (!g_active.load(std::memory_order_relaxed) || g_exiting.load(std::memory_order_relaxed)) return;
    if (!dev || !ctx || !backBuffer) return;

    std::lock_guard<std::mutex> lk(g_capMutex);
    double elapsedSec = 0.0;
    TickCommonWatchdogAndDiag(dev, ctx, backBuffer, elapsedSec);
    if (g_scenario == "diag") return;

    const ShotSpec* shots = kFlatFullShots;
    int shotCount = static_cast<int>(sizeof(kFlatFullShots) / sizeof(kFlatFullShots[0]));
    if (g_scenario == "quick") {
        shots = kFlatQuickShots;
        shotCount = static_cast<int>(sizeof(kFlatQuickShots) / sizeof(kFlatQuickShots[0]));
    } else if (g_scenario == "showcase") {
        shots = kShowcaseShots;
        shotCount = static_cast<int>(sizeof(kShowcaseShots) / sizeof(kShowcaseShots[0]));
    } else if (g_scenario == "foliage") {
        shots = kFoliageShots;
        shotCount = static_cast<int>(sizeof(kFoliageShots) / sizeof(kFoliageShots[0]));
    } else if (g_scenario == "moving_car") {
        shots = kMovingCarShots;
        shotCount = static_cast<int>(sizeof(kMovingCarShots) / sizeof(kMovingCarShots[0]));
    } else if (g_scenario == "photoreal") {
        shots = kPhotorealShots;
        shotCount = static_cast<int>(sizeof(kPhotorealShots) / sizeof(kPhotorealShots[0]));
    }

    bool fx = false, cam = false, dep = false, car = false;
    float ms0 = 0.0f, ms1 = 0.0f;
    TMVSBridge::GetAutotestSceneInfo(fx, cam, dep, car, ms0, ms1);

    if (!g_ready) {
        if (fx && cam && dep) {
            ++g_readyStreak;
            if (!car) ++g_carWaitFrames;
            if (g_readyStreak >= 60 && (car || g_carWaitFrames >= 60)) {
                g_ready = true;
                g_shotIdx = 0;
                ApplyShotSpec(shots[0]);
                LogSceneDiag("READY", elapsedSec);
            }
        } else {
            g_readyStreak = 0;
            if (!g_flatWaitLogged && elapsedSec >= 8.0) {
                g_flatWaitLogged = true;
                LogSceneDiag("WAITING_SCENE", elapsedSec);
            }
        }
        return;
    }

    if (g_shotIdx < 0 || g_shotIdx >= shotCount) {
        FinishAutotest("shots_done");
        return;
    }

    const ShotSpec& cur = shots[g_shotIdx];
    if (g_shotWarmup > 0) {
        if (cur.triggerSelfTest && !g_selfTestFiredForShot && g_shotWarmup <= 2) {
            VRRtx::TriggerSelfTestLog();
            g_selfTestFiredForShot = true;
        }
        --g_shotWarmup;
        return;
    }

    ImageStats st{};
    CaptureTextureToPng(dev, ctx, backBuffer, cur.name, st);
    VRRtxStatus rtxSt{};
    VRRtx::GetStatus(rtxSt);
    VehicleTelemetry tel{};
    if (GameHooks::IsInstalled()) GameHooks::GetVehicleTelemetry(tel);
    LOG("AUTOTEST: Shot %s | spd=%d luma=%.3f max=%.3f rgb=(%.3f,%.3f,%.3f) dark=%.1f%% clip=%.1f%% green=%.1f%% | rtx=%d(%s) gpu=%.1fms",
        cur.name, tel.displaySpeedKmh, st.meanLuma, st.maxLuma, st.meanR, st.meanG, st.meanB,
        st.pctDark, st.pctClipped, st.pctGreenDom, rtxSt.activeMode, rtxSt.statusText, ms0);

    ++g_shotIdx;
    if (g_shotIdx >= shotCount) {
        FinishAutotest("flat_all_shots_done");
    } else {
        ApplyShotSpec(shots[g_shotIdx]);
    }
}

void OnMockHmdPresent(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                      ID3D11Texture2D* leftEyeTex, ID3D11Texture2D* rightEyeTex,
                      bool useDualFrame, bool wantFullVR) {
    if (!IsMockHmdEnabled() || g_exiting.load(std::memory_order_relaxed)) return;
    if (!dev || !ctx || !rightEyeTex) return;

    std::lock_guard<std::mutex> lk(g_capMutex);
    double elapsedSec = 0.0;
    TickCommonWatchdogAndDiag(dev, ctx, rightEyeTex, elapsedSec);
    if (g_scenario == "diag") return;

    bool fx = false, cam = false, dep = false, car = false;
    float ms0 = 0.0f, ms1 = 0.0f;
    TMVSBridge::GetAutotestSceneInfo(fx, cam, dep, car, ms0, ms1);

    const ShotSpec* vrShots = (g_scenario == "showcase_vr") ? kShowcaseVrShots
                            : ((g_scenario == "perf_vr") ? kPerfVrShots
                            : ((g_scenario == "pitch_flicker") ? kPitchFlickerShots : kMockVrShots));
    const int shotCount = (g_scenario == "showcase_vr")
        ? static_cast<int>(sizeof(kShowcaseVrShots) / sizeof(kShowcaseVrShots[0]))
        : ((g_scenario == "perf_vr")
            ? static_cast<int>(sizeof(kPerfVrShots) / sizeof(kPerfVrShots[0]))
            : ((g_scenario == "pitch_flicker")
                ? static_cast<int>(sizeof(kPitchFlickerShots) / sizeof(kPitchFlickerShots[0]))
                : static_cast<int>(sizeof(kMockVrShots) / sizeof(kMockVrShots[0]))));
    if (!g_ready) {
        if (wantFullVR && useDualFrame && fx && cam && dep) {
            ++g_readyStreak;
            if (!car) ++g_carWaitFrames;
            if (g_readyStreak >= 60 && (car || g_carWaitFrames >= 60)) {
                g_ready = true;
                g_shotIdx = 0;
                ApplyShotSpec(vrShots[0]);
                LogSceneDiag("MOCK_VR_READY", elapsedSec);
            }
        } else {
            g_readyStreak = 0;
            if (!g_flatWaitLogged && elapsedSec >= 10.0) {
                g_flatWaitLogged = true;
                LOG("AUTOTEST[MOCK_VR_WAIT] t=%.1fs wantFullVR=%d dual=%d fx=%d cam=%d dep=%d",
                    elapsedSec, wantFullVR ? 1 : 0, useDualFrame ? 1 : 0, fx ? 1 : 0, cam ? 1 : 0, dep ? 1 : 0);
            }
        }
        return;
    }

    if (g_shotIdx < 0 || g_shotIdx >= shotCount) {
        FinishAutotest("mock_vr_done");
        return;
    }

    const ShotSpec& cur = vrShots[g_shotIdx];
    if (g_shotWarmup > 0) {
        if (cur.triggerSelfTest && !g_selfTestFiredForShot && g_shotWarmup <= 2) {
            VRRtx::TriggerSelfTestLog();
            g_selfTestFiredForShot = true;
        }
        --g_shotWarmup;
        return;
    }

    if (g_scenario == "perf_vr") {
        const ULONGLONG nowMs = GetTickCount64();
        if (g_perfFrames == 0) {
            g_perfStartMs = nowMs;
            g_perfFrames = 1;
            return;
        }
        ++g_perfFrames;
        if (g_perfFrames < 40) return;
        const double spanMs = static_cast<double>((std::max)(1ULL, nowMs - g_perfStartMs));
        const double avgMs = spanMs / static_cast<double>(g_perfFrames - 1);
        const double fps = 1000.0 / avgMs;
        if (!useDualFrame || !leftEyeTex) return;
        char nameL[96] = {}, nameR[96] = {};
        snprintf(nameL, sizeof(nameL), "%s_L.png", cur.name);
        snprintf(nameR, sizeof(nameR), "%s_R.png", cur.name);
        ImageStats stL{}, stR{};
        CaptureTextureToPng(dev, ctx, leftEyeTex, nameL, stL);
        CaptureTextureToPng(dev, ctx, rightEyeTex, nameR, stR);
        VRRtxStatus rtxSt{};
        VRRtx::GetStatus(rtxSt);
        LOG("AUTOTEST_PERF %s | avg=%.2fms (%.1f FPS over %d dual-eye frames) | LR_diff=%.4f | rtx=%d(%s) tmvs=%.1f/%.1fms",
            cur.name, avgMs, fps, g_perfFrames - 1, std::fabs(stL.meanLuma - stR.meanLuma),
            rtxSt.activeMode, rtxSt.statusText, ms0, ms1);
        ++g_shotIdx;
        if (g_shotIdx >= shotCount) {
            FinishAutotest("perf_vr_done");
        } else {
            ApplyShotSpec(vrShots[g_shotIdx]);
        }
        return;
    }

    if (!useDualFrame || !leftEyeTex) {
        // Wait for a valid same-frame L+R dual-eye capture before snapping
        return;
    }

    char nameL[96] = {}, nameR[96] = {};
    snprintf(nameL, sizeof(nameL), "%s_L.png", cur.name);
    snprintf(nameR, sizeof(nameR), "%s_R.png", cur.name);
    ImageStats stL{}, stR{};
    CaptureTextureToPng(dev, ctx, leftEyeTex, nameL, stL);
    CaptureTextureToPng(dev, ctx, rightEyeTex, nameR, stR);
    VRRtxStatus rtxSt{};
    VRRtx::GetStatus(rtxSt);
    const float lrDiff = std::fabs(stL.meanLuma - stR.meanLuma);
    LOG("AUTOTEST: StereoShot %s | L(luma=%.3f dark=%.1f%% clip=%.1f%% green=%.1f%%) R(luma=%.3f dark=%.1f%% clip=%.1f%% green=%.1f%%) | LR_diff=%.4f | rtx=%d(%s) gpu=%.1f/%.1fms",
        cur.name, stL.meanLuma, stL.pctDark, stL.pctClipped, stL.pctGreenDom,
        stR.meanLuma, stR.pctDark, stR.pctClipped, stR.pctGreenDom, lrDiff,
        rtxSt.activeMode, rtxSt.statusText, ms0, ms1);

    ++g_shotIdx;
    if (g_shotIdx >= shotCount) {
        FinishAutotest("mock_vr_all_shots_done");
    } else {
        ApplyShotSpec(vrShots[g_shotIdx]);
    }
}

} // namespace VRAutotest

#endif // TM2VR_NO_AUTOTEST
