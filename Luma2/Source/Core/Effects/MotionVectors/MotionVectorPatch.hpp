#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/MotionVectorDxbc.hpp"

// Motion vectors for a game that renders none, by patching whole DXBC containers (their signatures change).
// Vertex shaders run twice: the second run reads the previous frame's per-draw constants (and resources) from other slots, and only
// its SV_Position is kept, as an extra output. The first run's SV_Position is also copied to an extra output (outputs can't be read
// back), then jittered. Pixel shaders write the UV space delta from the current to the previous position to an extra target.
// Each game describes its slots and registers in a `Layout`.
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Patch {
constexpr char SEMANTIC_NAME[] = "LUMAMV";

struct Layout
{
   static constexpr uint32_t NO_ROW = UINT32_MAX;

   // The per-draw buffer every projecting vertex shader declares: the jitter buffer's declaration goes after it. A shader without it
   // is refused.
   uint32_t object_slot;
   // Per-draw constant buffers, and the slots of the previous frame's copies the second run reads
   std::span<const std::pair<uint32_t, uint32_t>> previous_slots;
   // The jitter buffer. c0.xy: the upscaler's projection jitter in NDC, added to SV_Position after its unjittered copy, so motion
   // vectors never contain it.
   uint32_t jitter_slot = 9;
   // The second run reads t0 to t<resource_slots - 1> at t<previous_resources_slot> on
   uint32_t resource_slots = 16;
   uint32_t previous_resources_slot = 64;
   // Past every register the game uses, within the shader model's limit (32 on SM5, 16 vertex outputs on SM4)
   uint32_t current_position_register;
   uint32_t previous_position_register;
   // Past the game's targets
   uint32_t target_slot;
   // If set, the first `object_slot` row of the view projection: vertex shaders that never read it are refused (they don't draw the
   // scene's camera view)
   uint32_t view_projection_row = NO_ROW;

   constexpr uint32_t PreviousSlot(uint32_t slot) const
   {
      for (const auto& [current, previous] : previous_slots)
      {
         if (current == slot)
            return previous;
      }
      return slot;
   }
};

// D3D9 games through dgVoodoo: the slots and registers come from its translation, not the game
namespace DgVoodoo {
// dgVoodoo mirrors every D3D9 vertex shader constant into vc4 (c<N> at cb4[N + 20]); the second run reads the previous
// frame's copy at b10. vc3 holds dgVoodoo's own per-device constants, the same in both runs.
constexpr uint32_t OBJECT_SLOT = 4;
constexpr uint32_t OBJECT_ROW_OFFSET = 20;
constexpr std::pair<uint32_t, uint32_t> PREVIOUS_SLOTS[] = {{OBJECT_SLOT, 10}};
constexpr uint32_t JITTER_SLOT = 9;
// The second run reads t0-t15 at t64-t79
constexpr uint32_t RESOURCE_SLOTS = 16;
constexpr uint32_t PREVIOUS_RESOURCES_SLOT = 64;
// Past every register the translated shaders use (vertex outputs end at o12), within SM4's 16 vertex outputs
// (D3D10_VS_OUTPUT_REGISTER_COUNT), which dgVoodoo 2.81.3 emits
constexpr uint32_t CURRENT_POSITION_REGISTER = 14;
constexpr uint32_t PREVIOUS_POSITION_REGISTER = 15;
// Past D3D9's 4 simultaneous targets, within SM4's 8
constexpr uint32_t TARGET_SLOT = 4;

constexpr Layout MakeLayout(uint32_t view_projection_row = Layout::NO_ROW)
{
   return {
      .object_slot = OBJECT_SLOT,
      .previous_slots = PREVIOUS_SLOTS,
      .jitter_slot = JITTER_SLOT,
      .resource_slots = RESOURCE_SLOTS,
      .previous_resources_slot = PREVIOUS_RESOURCES_SLOT,
      .current_position_register = CURRENT_POSITION_REGISTER,
      .previous_position_register = PREVIOUS_POSITION_REGISTER,
      .target_slot = TARGET_SLOT,
      .view_projection_row = view_projection_row,
   };
}
} // namespace DgVoodoo

// The previous frame's vertex positions for vertices the CPU rewrites every frame (a fixed world matrix, the motion is in the
// vertices): a copy of last frame's vertex buffer as a raw buffer at t<slot>, from the draw's first vertex. The second run reads its
// POSITION input there, at SV_VertexID * stride + offset (3 or 4 floats; past the copy's end it keeps the current one). An SM4
// shader is raised to SM5 for the raw load.
struct PreviousVertices
{
   uint32_t slot;
   uint32_t stride;
   uint32_t offset;
   uint32_t components; // 3 (w = 1, as the input assembler fills it) or 4
   // The buffer holds a whole frame's vertices instead: the draw's first vertex is at the byte offset in the jitter buffer's c0.z
   // (uint bits), added to the address
   bool per_draw_base = false;
};

// The vertex shader with the second run, or empty if unpatchable (the draw then keeps the original shaders). `declares_resources`:
// whether it reads resources, which its second run reads at `previous_resources_slot` (the game binds them there).
std::vector<uint8_t> PatchVertexShader(const uint8_t* code, size_t size, const Layout& layout, std::string* error, bool* declares_resources = nullptr, const PreviousVertices* previous_vertices = nullptr);

// The pixel shader with the motion vector target, or empty if unpatchable. `targets_only`: refuses a shader with other outputs, such as a depth writer (a target
// declared after oDepth stays after it otherwise).
std::vector<uint8_t> PatchPixelShader(const uint8_t* code, size_t size, const Layout& layout, std::string* error, bool targets_only = false);

// FSR's reactive and transparency & composition masks from a game's alpha blended draws (first written for Mass Effect 2007).
// The pixel shader with the mask target: the color goes to a temp, copied to the target before each ret (an early one too, as
// Saints Row: The Third Remastered's particle upsample, whose edge test samples and returns inside a branch), then the draw's
// mask to `reactive_slot`: `additive` (blended ONE onto the scene) x = reactivity max(r, g, b) * a (the color part tonemapped
// x / (1 + x) so HDR stays within 0-1) and y = 0 (an unwritten component is undefined; the max blend keeps what another draw
// wrote), else (blended INV_SRC_ALPHA) x and y = a, reactivity (thresholded by the fill: water, fountains) and transparency &
// composition (faint glass and haze). Empty if unpatchable.
// `Premultiplied` (blended ONE / INV_SRC_ALPHA, the color already multiplied by its coverage): x = max(a, max(r, g, b) tonemapped as
// `additive`'s), y = a, so glows whose alpha goes to 0 while their color still adds (Saints Row IV's particles) stay reactive.
// `AlphaMotionVectors` (blended INV_SRC_ALPHA, the vertex shader patched too): the draw also writes its motion vector to
// `target_slot` with a weight in w, for a blend state that blends that target like the color (`OnCreateBlendState`'s
// `blend_alpha_blended_target`): opaque texels (a chain link fence's wires, Mirror's Edge) move with the draw and keep their history,
// empty ones keep what's behind. The weight is the alpha thresholded around 0.5 (0 up to 0.4, 1 from 0.6): faint texels (a dirty or
// cracked windshield, Bayonetta) would otherwise pull the motion of the background seen through them toward their own.
// A mask too (x and y = a) only with a `reactive_slot`: FSR's masks are for content without motion vectors, so it is for the draws
// whose motion vectors are only the camera's (Mass Effect Legendary Edition's particles).
enum class ReactiveMode : uint8_t
{
   Alpha,
   Additive,
   AlphaMotionVectors,
   Premultiplied,
   AdditiveOne, // Additive for a ONE / ONE blend: its alpha isn't a blend factor, the color alone sets the mask
};

// `targets_only`: as `PatchPixelShader`. A shader that also writes oDepth (Thief Remastered's water) keeps it after the added targets.
std::vector<uint8_t> PatchPixelShaderReactive(const uint8_t* code, size_t size, const Layout& layout, uint32_t reactive_slot, ReactiveMode mode, std::string* error, bool targets_only = true);
} // namespace Patch
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
