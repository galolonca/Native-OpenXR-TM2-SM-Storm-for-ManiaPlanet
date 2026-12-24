#pragma once
#include <cstddef>
#include <cstdint>

namespace tmvs_mp {

// What an engine pixel shader is for. Only the tone map and the post effects after it matter for
// placing the mod's pass; the rest is for the frame trace.
enum class Role : uint8_t { Unknown = 0, Scene = 1, ToneMap = 2, Post = 3, Ui = 4, Other = 5 };

// Engine textures the mod reads, found by their binding name in each shader (tools/gen_shaderdb.py).
enum Slot : int { kSlotNormal = 0, kSlotDiffuse, kSlotSpecular, kSlotLightMask, kSlotMotion, kSlotDeferredDepth, kSlotCount };
constexpr uint8_t kNoSlot = 255;

struct ShaderEntry {
    uint64_t hi, lo;   // DXBC checksum (bytes 4..19 of the blob)
    uint16_t name;     // index into the name table
    uint8_t role;
    uint8_t slots[kSlotCount]; // texture slot of each Slot in this shader, kNoSlot if not read
};

constexpr uint8_t kShaderFlagShadowPssm  = 1u << 0;
constexpr uint8_t kShaderFlagCarSkin     = 1u << 1;
constexpr uint8_t kShaderFlagWaterFog    = 1u << 2;
constexpr uint8_t kShaderFlagEffectsTone = 1u << 3;
constexpr uint8_t kShaderFlagRtxExclude    = 1u << 4;
constexpr uint8_t kShaderFlagRtxDynamic    = 1u << 5;
constexpr uint8_t kShaderFlagRtxDefRead    = 1u << 6;
constexpr uint8_t kShaderFlagRtxHasDiscard = 1u << 7;

struct ShaderInfo {
    Role role = Role::Unknown;
    const char* name = nullptr; // null: not one of the engine's cached shaders
    uint8_t slots[kSlotCount] = {kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot};
    // The texture slot of the material's own light (TMapSelfIllum, TMapAdvert: the screens,
    // TMapIllum), kNoSlot if it has none (EngineLightDraws, engine_lights.cpp).
    uint8_t lightSlot = kNoSlot;
    // The water fog's linear depth (TMapDepth, Tech3/DeferredWaterFog_p: water11.cpp), kNoSlot if none.
    uint8_t depthSlot = kNoSlot;
    // The water surface's normal map (TMapNormal, Tech3/Sea*: watercalm11.cpp), kNoSlot if none.
    uint8_t waterNormalSlot = kNoSlot;
    // The diffuse/opacity texture slot for RTX albedo & cutout probing, kNoSlot if none.
    uint8_t rtxDiffuseSlot = kNoSlot;
    uint8_t flags = 0;
    bool reads(Slot s) const { return slots[s] != kNoSlot; }
};

namespace shaderdb {

// Looks up DXBC bytecode by its checksum.
ShaderInfo identify(const void* bytecode, size_t size);
// The slot the bytecode binds a texture of the self-illumination's names at (its RDEF chunk), or
// kNoSlot.
uint8_t lightTextureSlot(const void* bytecode, size_t size);
// The slot the bytecode binds the texture `name` at, or kNoSlot.
uint8_t textureSlot(const void* bytecode, size_t size, const char* name);
// The slot the bytecode binds a diffuse/albedo texture at (its RDEF chunk), or kNoSlot.
uint8_t diffuseTextureSlot(const void* bytecode, size_t size);
// True if the SHDR/SHEX instruction stream contains D3D10_SB_OPCODE_DISCARD (alpha-cutout test).
bool hasDiscardOpcode(const void* bytecode, size_t size);
const char* roleName(Role role);
size_t count();

} // namespace shaderdb
} // namespace tmvs_mp
