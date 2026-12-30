#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// The clamp a UNORM render target gave a game's pixel shader for free, put back in its bytecode for when that target is upgraded to
// float (dgVoodoo drops the SM3 _sat, so most of its UI passes rely on it). For Options::patching's callbacks.
namespace Luma {
namespace Shaders {
namespace Patching {
enum class OutputClamp : uint8_t
{
   Saturate,
   // Also rounded to the 8 bit target's 1/255 steps: consumers that decode around 128/255 (an encoded 0.5 stores as that) read a
   // written 0.5 as a small offset otherwise
   Unorm8,
   // Only what blending needs: rgb >= 0 and alpha in [0, 1] (an alpha above 1 makes INV_SRC_ALPHA negative). Color above 1 stays.
   BlendInput,
   // What an R11G11B10_FLOAT target can't hold, alpha included, for passes over an HDR scene whose upper clamp would clip it: negatives and NaN give 0,
   // infinity LARGEST_FLOAT11. An upscaler never gets rid of an infinity in its history.
   Floor,
};

inline constexpr float LARGEST_FLOAT11 = 65024.f; // The largest finite value of 11 bits

// `code`: the program's instructions, or the whole SPIR-V module, as a BytecodePatcher gets them. `components`: the target's signature mask (x = 1). `locations`: a bit for each
// target to clamp, of SPIR-V alone. Nothing for a program with nothing to clamp, or a D3D one with another return, a relatively indexed output or other `locations`.
std::optional<std::vector<uint8_t>> ClampOutput0(std::span<const uint8_t> code, OutputClamp clamp = OutputClamp::Saturate, uint32_t components = 0xF, uint32_t locations = 1);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
