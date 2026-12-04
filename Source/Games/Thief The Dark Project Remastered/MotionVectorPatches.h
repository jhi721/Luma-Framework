#pragma once

#include <cstdint>
#include <utility>

#include "..\..\Core\includes\motion_vector_patch.h"

// Motion vectors for a game that renders none, by patching whole DXBC containers (Core's "motion_vector_patch.h"): this file holds
// the game's slots and registers. Vertex shaders run twice: the second run reads the previous frame's RenderView (cb0, the camera)
// and DarkParams (cb1, the model's per-frame draw index) and the resources at t64 on (the models' previous draw commands, nodes and
// quaternions), and only its SV_Position is kept, as an extra output. Pixel shaders write the UV space delta from the current to the
// previous position to an extra target.
namespace MotionVectorPatches
{
   // RenderView: every scene vertex shader projects with its uProjectionMatrix (rows 0-3) and uModelViewMatrix (rows 4-7), row vectors
   constexpr uint32_t object_slot = 0;
   // DarkParams' nDrawIndex picks the model's draw command (t1), whose nTransformStart picks its nodes (t2): a per-frame index, so the
   // second run reads it from the previous frame's copy. NewSky and Star read cb1 as their inline constants: the current ones then.
   constexpr std::pair<uint32_t, uint32_t> previous_slots[] = {{object_slot, 10}, {1, 11}};
   // The jitter buffer. c0.xy: the upscaler's projection jitter in NDC, added to SV_Position after its unjittered copy, so motion
   // vectors never contain it. Game shaders use cbuffer slots 0-7.
   constexpr uint32_t jitter_slot = 9;
   // The second run reads t0-t15 at t64-t79: the current resources, or a matched model's previous t1-t3 copies
   constexpr uint32_t resource_slots = 16;
   constexpr uint32_t previous_resources_slot = 64;
   // Past every register the game uses (vertex outputs end at o8), within SM5's 32
   constexpr uint32_t current_position_register = 30;
   constexpr uint32_t previous_position_register = 31;
   // Past the game's targets: the scene writes o0-o1, but the SSAO and post passes write up to o3, and every blend state gets these
   // slots ("PatchedDraws::OnCreateBlendState")
   constexpr uint32_t target_slot = 4;
   // FSR's and Luma TAA's masks, written by the blended scene draws ("MotionVectorPatch::PatchPixelShaderReactive")
   constexpr uint32_t reactive_slot = 5;

   // For Core's patches ("motion_vector_patch.h")
   constexpr MotionVectorPatch::Layout layout = {object_slot, previous_slots, jitter_slot, resource_slots, previous_resources_slot,
      current_position_register, previous_position_register, target_slot};
} // namespace MotionVectorPatches
