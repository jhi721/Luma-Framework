#pragma once

#include <array>
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;

// What the module runs in place of the game's draw or dispatch, on D3D11 and on Vulkan
enum class EffectCase : int
{
   Off, // Luma is off
   Rcas,
   RcasHdr, // The peak of the source, 8
   RcasNone, // Zero sharpness
   Smaa,
   SmaaSharpU,
   SmaaLuma, // Luma edges, gamma 2.2 encoded
   SmaaInputs, // An edge source and the depth as predication: the attachment of the game's pass on Vulkan
   SmaaMissing, // No source
   SmaaWrongSize,
   T2xFirst, // Each reads the history of the one before
   T2xSecond,
   T2xThird,
   T2xCut,
   Bloom,
   BloomOptions, // Karis, a sigma per level, a threshold, lerp
   BloomPrefilter, // A shader of the module's, with constants at b4
   BloomPyramid, // Its second level, scaled to the target
   BloomWrong, // A threshold that isn't a number
   Ao,
   AoReversed,
   AoLinear,
   AoNormals, // Without denoising
   AoGtvbao, // Three denoise passes
   AoGtvbaoNormals, // Ultra, one denoise pass, thin, another radius near the camera
   AoHistory, // Three frames of a camera that moves
   AoHistoryMotion, // The left half comes from outside, the right half stays on the screen
   AoWrongSize,
   AoWrongMotion, // Motion vectors of another size
   Last, // All the effects in one frame, for Check.py
   Count,
};

struct EffectInfo
{
   const char* name;
   bool refused = false; // The game's own call runs
   // The largest difference to D3D11's texels. Of up to 8 in the draws' target, of 1 in the dispatches'.
   float tolerance = 0.f;
   size_t flips = 0; // Texels that may be farther off
};

inline constexpr float AO_TOLERANCE = 1.01f / 255.f; // One step of its format
inline constexpr std::array<EffectInfo, size_t(EffectCase::Count)> EFFECTS = {{
   {"Luma off", true},
   {"RCAS", false, 0.01f},
   {"RCAS with an HDR peak", false, 0.01f},
   {"RCAS without sharpness", true},
   {"SMAA", false, 0.01f},
   {"SMAA, sharp U shapes", false, 0.01f},
   {"SMAA, luma edges and gamma", false, 0.01f},
   {"SMAA, an edge source and predication", false, 0.01f},
   {"SMAA without a source", true},
   {"SMAA with a source of another size", true},
   {"SMAA T2x, the first frame", false, 0.01f},
   {"SMAA T2x, the second frame", false, 0.01f},
   {"SMAA T2x, the third frame", false, 0.01f},
   {"SMAA T2x after a cut", false, 0.01f},
   {"bloom", false, 0.01f},
   {"bloom, all the options", false, 0.01f},
   {"bloom, the module's prefilter", false, 0.01f},
   {"bloom, the pyramid alone", false, 0.01f},
   {"bloom with a wrong threshold", true},
   {"XeGTAO", false, AO_TOLERANCE},
   {"XeGTAO, reversed depth", false, AO_TOLERANCE},
   {"XeGTAO, linear depth", false, AO_TOLERANCE},
   {"XeGTAO, normals", false, 2.f * AO_TOLERANCE}, // Without denoising a step of the working texture is 1.5 steps
   {"GTVBAO", false, 2.f * AO_TOLERANCE}, // Rounding moves an angle to the next of its 32 sectors: two steps in 13 channels on AMD
   {"GTVBAO, normals", false, 2.f * AO_TOLERANCE}, // Two steps in one channel on AMD, as above
   {"XeGTAO, three frames of a history", false, 2.f * AO_TOLERANCE, 20}, // A tap at the limit of the depth test goes either way: 9 on NVIDIA, 0 without the test
   {"GTVBAO, a history with motion vectors", false, 2.f * AO_TOLERANCE, 20},
   {"XeGTAO of another size", true},
   {"XeGTAO, motion vectors of another size", true},
   {"all the effects", false, 0.01f},
}};

constexpr bool IsDispatch(EffectCase effect) { return effect >= EffectCase::Ao && effect <= EffectCase::AoWrongMotion; }

// The game's set on Vulkan
enum EffectBinding : uint32_t
{
   SOURCE, // Up to 8
   ENCODED, // The same in gamma 2.2, of 8 bits
   DEPTH,
   NORMALS,
   VELOCITY, // In pixels
   SMALL,
   AO,
   BINDING_COUNT
};

inline constexpr std::array<float, 4> PREFILTER = {0.5f, 1.f, 0.25f, 2.f}; // At b4 of the module's bloom shader

// The app's D3D11 views of the same data
struct D3D11Frame
{
   ID3D11DeviceContext* context = nullptr;
   std::array<ID3D11ShaderResourceView*, AO> inputs = {};
   ID3D11RenderTargetView* target = nullptr;
   ID3D11UnorderedAccessView* ao = nullptr;
   uint32_t width = 0;
   uint32_t height = 0;
};
