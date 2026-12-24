#include "xinput_hook.h"
#include "openxr_manager.h"
#include "vr_config.h"
#include "log.h"
#include "MinHook.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace {

using PFN_XInputGetState = DWORD(WINAPI*)(DWORD dwUserIndex, XINPUT_STATE* pState);
using PFN_XInputSetState = DWORD(WINAPI*)(DWORD dwUserIndex, XINPUT_VIBRATION* pVibration);

PFN_XInputGetState g_origXInputGetState = nullptr;
PFN_XInputSetState g_origXInputSetState = nullptr;

std::atomic<bool> g_installed{ false };
std::atomic<bool> g_loggedFirstMerge{ false };
std::atomic<bool> g_loggedVirtualPadReady{ false };
std::atomic<uint64_t> g_lastSlot0PollMs{ 0 };

std::mutex     g_stateMutex;
XINPUT_GAMEPAD g_lastMergedPad{};
DWORD          g_packetNumber = 1;
bool           g_hasLastPad = false;

SHORT FloatToThumb(float v) {
    float c = std::clamp(v, -1.0f, 1.0f);
    int val = static_cast<int>(std::lround(c * 32767.0f));
    return static_cast<SHORT>(std::clamp(val, -32767, 32767));
}

SHORT MergeThumbAxis(SHORT existing, float vrNorm) {
    SHORT vrVal = FloatToThumb(vrNorm);
    int absEx = (existing < 0) ? -static_cast<int>(existing) : static_cast<int>(existing);
    int absVr = (vrVal < 0) ? -static_cast<int>(vrVal) : static_cast<int>(vrVal);
    return (absVr >= absEx) ? vrVal : existing;
}

BYTE FloatToTrigger(float v) {
    float c = std::clamp(v, 0.0f, 1.0f);
    int val = static_cast<int>(std::lround(c * 255.0f));
    return static_cast<BYTE>(std::clamp(val, 0, 255));
}

DWORD WINAPI Hooked_XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState) {
    DWORD res = g_origXInputGetState ? g_origXInputGetState(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
    if (dwUserIndex != 0 || !pState) {
        return res;
    }

    g_lastSlot0PollMs.store(GetTickCount64(), std::memory_order_relaxed);

    VRControllerInput in{};
    OpenXRManager::Get().GetControllerInput(in);
    const bool hadPhysicalPad = (res == ERROR_SUCCESS);
    const bool enableCtrl = GetEnableControllersAtomic().load(std::memory_order_relaxed);

    auto notifyPhysicalActivity = [&]() {
        if (hadPhysicalPad) {
            const XINPUT_GAMEPAD& rawGp = pState->Gamepad;
            if (rawGp.wButtons != 0 ||
                rawGp.bLeftTrigger > 25 || rawGp.bRightTrigger > 25 ||
                std::abs(static_cast<int>(rawGp.sThumbLX)) > 5500 ||
                std::abs(static_cast<int>(rawGp.sThumbLY)) > 5500 ||
                std::abs(static_cast<int>(rawGp.sThumbRX)) > 5500 ||
                std::abs(static_cast<int>(rawGp.sThumbRY)) > 5500) {
                OpenXRManager::Get().NotifyNonVrDriveInput();
            }
        }
    };

    if (!in.active && !in.suppressXInput) {
        if (!enableCtrl) {
            return res;
        }
        if (hadPhysicalPad) {
            notifyPhysicalActivity();
            return res;
        }
        std::memset(pState, 0, sizeof(XINPUT_STATE));
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            if (!g_hasLastPad || std::memcmp(&g_lastMergedPad, &pState->Gamepad, sizeof(XINPUT_GAMEPAD)) != 0) {
                g_lastMergedPad = pState->Gamepad;
                g_hasLastPad = true;
                ++g_packetNumber;
            }
            pState->dwPacketNumber = g_packetNumber;
        }
        if (!g_loggedVirtualPadReady.exchange(true, std::memory_order_relaxed)) {
            LOG("Virtual XInput pad 0 kept connected (awaiting active VR controller input)");
        }
        return ERROR_SUCCESS;
    }

    notifyPhysicalActivity();
    if (in.suppressXInput) {
        if (hadPhysicalPad) {
            return res;
        }
        std::memset(pState, 0, sizeof(XINPUT_STATE));
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            if (!g_hasLastPad || std::memcmp(&g_lastMergedPad, &pState->Gamepad, sizeof(XINPUT_GAMEPAD)) != 0) {
                g_lastMergedPad = pState->Gamepad;
                g_hasLastPad = true;
                ++g_packetNumber;
            }
            pState->dwPacketNumber = g_packetNumber;
        }
        return ERROR_SUCCESS;
    }
    if (!hadPhysicalPad) {
        std::memset(pState, 0, sizeof(XINPUT_STATE));
    }

    XINPUT_GAMEPAD& gp = pState->Gamepad;

    gp.sThumbLX = MergeThumbAxis(gp.sThumbLX, in.steerX);
    gp.sThumbLY = MergeThumbAxis(gp.sThumbLY, in.leftStickY);
    gp.sThumbRX = MergeThumbAxis(gp.sThumbRX, in.rightStickX);
    gp.sThumbRY = MergeThumbAxis(gp.sThumbRY, in.rightStickY);

    if (in.inRace) {
        gp.bRightTrigger = (std::max)(gp.bRightTrigger, FloatToTrigger(in.gasTrigger));
        gp.bLeftTrigger  = (std::max)(gp.bLeftTrigger,  FloatToTrigger(in.brakeTrigger));
    }

    WORD btns = gp.wButtons;
    if (in.btnA)    btns |= XINPUT_GAMEPAD_A;
    if (in.btnB)    btns |= XINPUT_GAMEPAD_B;
    if (in.btnX)    btns |= XINPUT_GAMEPAD_X;
    if (in.btnMenu) btns |= XINPUT_GAMEPAD_START;
    if (!in.suppressGripButtons) {
        if (in.leftGrip > 0.65f)  btns |= XINPUT_GAMEPAD_LEFT_SHOULDER;
        if (in.rightGrip > 0.65f) btns |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
    }

    // Right thumbstick deflection doubles as D-Pad for menu & camera navigation
    if (!in.suppressRightStickDpad) {
        if (in.rightStickY > 0.55f)  btns |= XINPUT_GAMEPAD_DPAD_UP;
        if (in.rightStickY < -0.55f) btns |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (in.rightStickX < -0.55f) btns |= XINPUT_GAMEPAD_DPAD_LEFT;
        if (in.rightStickX > 0.55f)  btns |= XINPUT_GAMEPAD_DPAD_RIGHT;
    }
    gp.wButtons = btns;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (!g_hasLastPad || std::memcmp(&g_lastMergedPad, &gp, sizeof(XINPUT_GAMEPAD)) != 0) {
            g_lastMergedPad = gp;
            g_hasLastPad = true;
            ++g_packetNumber;
        }
        pState->dwPacketNumber = hadPhysicalPad ? (pState->dwPacketNumber + g_packetNumber) : g_packetNumber;
    }

    if (!g_loggedFirstMerge.exchange(true, std::memory_order_relaxed)) {
        LOG("VR controller -> XInput bridge active (physicalPad=%d, keyboard bindings unaffected)",
            hadPhysicalPad ? 1 : 0);
    }

    return ERROR_SUCCESS;
}

DWORD WINAPI Hooked_XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVibration) {
    DWORD res = g_origXInputSetState ? g_origXInputSetState(dwUserIndex, pVibration) : ERROR_DEVICE_NOT_CONNECTED;
    if (dwUserIndex != 0 || !pVibration) {
        return res;
    }

    VRControllerInput in{};
    OpenXRManager::Get().GetControllerInput(in);
    if (!in.active && !in.suppressXInput) {
        if (GetEnableControllersAtomic().load(std::memory_order_relaxed) && res != ERROR_SUCCESS) {
            return ERROR_SUCCESS;
        }
        return res;
    }
    if (in.suppressXInput) {
        return ERROR_SUCCESS;
    }

    float left  = static_cast<float>(pVibration->wLeftMotorSpeed) / 65535.0f;
    float right = static_cast<float>(pVibration->wRightMotorSpeed) / 65535.0f;
    OpenXRManager::Get().SetGameVibration(left, right);
    return ERROR_SUCCESS;
}

} // namespace

namespace XInputHook {

bool Install() {
    if (g_installed.load()) return true;

    HMODULE hXInput = GetModuleHandleA("XINPUT9_1_0.dll");
    if (!hXInput) {
        hXInput = LoadLibraryA("XINPUT9_1_0.dll");
    }
    if (!hXInput) {
        LOG("WARNING: XINPUT9_1_0.dll not found; VR controller driving disabled");
        return false;
    }

    void* pGetState = reinterpret_cast<void*>(GetProcAddress(hXInput, "XInputGetState"));
    void* pSetState = reinterpret_cast<void*>(GetProcAddress(hXInput, "XInputSetState"));
    if (!pGetState || !pSetState) {
        LOG("WARNING: XInputGetState/XInputSetState missing from XINPUT9_1_0.dll");
        return false;
    }

    MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        LOG("WARNING: MH_Initialize failed in XInputHook (%d)", static_cast<int>(mhInit));
        return false;
    }

    if (MH_CreateHook(pGetState, reinterpret_cast<void*>(Hooked_XInputGetState),
                      reinterpret_cast<void**>(&g_origXInputGetState)) != MH_OK ||
        MH_EnableHook(pGetState) != MH_OK) {
        LOG("WARNING: Failed to hook XInputGetState");
        return false;
    }

    if (MH_CreateHook(pSetState, reinterpret_cast<void*>(Hooked_XInputSetState),
                      reinterpret_cast<void**>(&g_origXInputSetState)) != MH_OK ||
        MH_EnableHook(pSetState) != MH_OK) {
        LOG("WARNING: Failed to hook XInputSetState (vibration forwarding disabled)");
    }

    g_installed.store(true);
    LOG("Hooked XINPUT9_1_0.dll (XInputGetState=%p, XInputSetState=%p)", pGetState, pSetState);
    return true;
}

void Uninstall() {
    g_installed.store(false);
    g_loggedFirstMerge.store(false);
    g_loggedVirtualPadReady.store(false);
    g_lastSlot0PollMs.store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_hasLastPad = false;
    g_packetNumber = 1;
}

bool IsInstalled() {
    return g_installed.load(std::memory_order_relaxed);
}

uint64_t GetLastSlot0PollMs() {
    return g_lastSlot0PollMs.load(std::memory_order_relaxed);
}

} // namespace XInputHook
