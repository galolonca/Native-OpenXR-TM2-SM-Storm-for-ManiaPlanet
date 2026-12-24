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
#include <cstdint>

namespace VRAutotest {

// Strictly gated by TM2VR_AUTOTEST=1 environment variable (zero overhead for normal players).
void Initialize();
void Shutdown(bool processTerminating);

bool IsActive();
bool IsMockHmdEnabled();
bool GetOverrideSwapChainSize(uint32_t& outW, uint32_t& outH);

void OnWindowAttached(HWND hwnd);
void OnFlatPresent(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc, ID3D11Texture2D* backBuffer);
void OnMockHmdPresent(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                      ID3D11Texture2D* leftEyeTex, ID3D11Texture2D* rightEyeTex,
                      bool useDualFrame, bool wantFullVR);

void GetMockHmdPose(float& outYawRad, float& outPitchRad, float outPosOffset[3]);

} // namespace VRAutotest
