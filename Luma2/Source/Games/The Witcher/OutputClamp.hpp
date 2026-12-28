#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace OutputClamp {
// Restores the clamp the vanilla UNORM targets applied to a pixel shader's outputs before blending, which the fp16 mirrors drop. o0's
// color is floored at 0, as its highlights above 1 are the HDR. Its alpha and the other targets (the depth of field CoC) are saturated:
// alpha is the weight of the SRC_ALPHA / INV_SRC_ALPHA blend Aurora draws everything with, and above 1 it pushes the color below 0.
// Outputs can't be read, so they are written to temps and clamped into the outputs before the final ret.
// dgVoodoo ends every ps_1_x translation (and no ps_2_x/3_0 one) with "mov_sat o0.xyzw, rN.xyzw", the D3D9 ps_1_x output clamp, which
// clips the highlights the fp16 mirrors keep. Its saturate goes (the floor still applies) unless the shader is one of KEEP_CLAMP_HASHES.
// `code`: the program's instructions, `container`: the whole shader, as a bytecode patcher gets them. Nothing for a shader that isn't one
// of dgVoodoo's translations of the game's, or can't be patched.
std::optional<std::vector<uint8_t>> Patch(std::span<const uint8_t> code, std::span<const uint8_t> container, uint32_t hash);

// The whole vanilla clamp, for the GUI over the display mapped scene: o0 saturated. `container` is the whole shader. Empty, with the
// reason, for one of dgVoodoo's own (its copies can carry the scene) or one that can't be patched.
std::vector<uint8_t> PatchSaturate(std::span<const uint8_t> container, std::string* error);
} // namespace OutputClamp
