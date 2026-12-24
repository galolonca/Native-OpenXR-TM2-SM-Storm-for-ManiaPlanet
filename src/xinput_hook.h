#pragma once

#include <cstdint>

struct VRControllerInput {
    bool active = false;
    bool inRace = false;
    bool suppressXInput = false;
    bool suppressGripButtons = false;
    bool suppressRightStickDpad = false;
    float steerX = 0.0f;       // Left thumbstick or Air Wheel [-1..+1]
    float leftStickY = 0.0f;   // Left thumbstick Y [-1..+1]
    float rightStickX = 0.0f;  // Right thumbstick X [-1..+1]
    float rightStickY = 0.0f;  // Right thumbstick Y [-1..+1]
    float gasTrigger = 0.0f;   // Right trigger [0..1]
    float brakeTrigger = 0.0f; // Left trigger [0..1]
    float leftGrip = 0.0f;     // Left squeeze [0..1]
    float rightGrip = 0.0f;    // Right squeeze [0..1]
    bool btnA = false;
    bool btnB = false;
    bool btnX = false;
    bool btnY = false;
    bool btnMenu = false;
};

namespace XInputHook {
    bool Install();
    void Uninstall();
    bool IsInstalled();
    uint64_t GetLastSlot0PollMs();
}
