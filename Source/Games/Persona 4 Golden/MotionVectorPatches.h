#pragma once

#include <cstdint>
#include <utility>

#include "..\..\Core\includes\motion_vector_patch.h"

// Motion vectors for a game that renders none, by patching whole DXBC containers (see Core's "motion_vector_patch.h"). This file holds the
// slots and registers for this game.
// Vertex shaders run twice. The second run reads the previous frame's globalParam (cb0) and the resources from t64 on (the previous joint
// matrices of a matched skinned object, or the current ones). We only keep its SV_Position, as an extra output. Pixel shaders write the UV
// space delta from the current to the previous position to an extra target.
// The slots come from all the 18 shaders the game creates.
namespace MotionVectorPatches
{
   // globalParam. The uber vertex shader "custom_vs_Prim3D_Flat" (0xA8595F94) reads MatViewProj (rows 0-3) and MatTransform (rows 4-7) from
   // it, as row vectors: clip = position * MatTransform * MatViewProj. "effect_v" (0x6631BDA4) reads uWorldViewProj (rows 1-4).
   constexpr uint32_t object_slot = 0;
   // The second run reads the current globalParam2 (cb1). It only affects the vertices by its joint count (skining.x), which is the same
   // for an object every frame.
   constexpr std::pair<uint32_t, uint32_t> previous_slots[] = {{object_slot, 10}};
   // The jitter buffer. c0.xy is the projection jitter in NDC, added to SV_Position after we copied it unjittered, so motion vectors never
   // contain it. The game's shaders use cbuffer slots 0-4, and Luma's b12-b13.
   constexpr uint32_t jitter_slot = 9;
   // The second run reads t0-t2 at t64-t66. These are jointMatrices (t0) and blendIndices (t1) for the uber shader, and the vertices for
   // "effect_v" (t0-t2).
   constexpr uint32_t resource_slots = 3;
   constexpr uint32_t previous_resources_slot = 64;
   // Past every register the game uses (its vertex outputs end at o8), and within the 32 of SM5
   constexpr uint32_t current_position_register = 30;
   constexpr uint32_t previous_position_register = 31;
   // Past the game's targets, as every pixel shader only writes o0. Every blend state gets this slot (see
   // "PatchedDraws::OnCreateBlendState").
   constexpr uint32_t target_slot = 1;
   // The masks for FSR and Luma TAA, which the blended scene draws without motion vectors write (see
   // "MotionVectorPatch::PatchPixelShaderReactive")
   constexpr uint32_t reactive_slot = 2;

   // For Core's patches ("motion_vector_patch.h")
   constexpr MotionVectorPatch::Layout layout = {
      .object_slot = object_slot,
      .previous_slots = previous_slots,
      .jitter_slot = jitter_slot,
      .resource_slots = resource_slots,
      .previous_resources_slot = previous_resources_slot,
      .current_position_register = current_position_register,
      .previous_position_register = previous_position_register,
      .target_slot = target_slot,
   };
} // namespace MotionVectorPatches
