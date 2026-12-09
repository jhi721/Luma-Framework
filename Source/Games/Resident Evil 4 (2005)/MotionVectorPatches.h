#pragma once

#include <array>
#include <cstdint>

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's rows for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo"). The second vertex shader run reads the previous frame's per-draw constants (vc4) from another slot.
namespace MotionVectorPatches
{
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::reactive_slot;

   // vc4 rows (c<N> at row N + 20). All 65 D3D9 vertex shaders place the position with matWVP c0..c3 alone, a row vector matrix (mul/mad
   // chain, translation in the 4th row) the GX layer builds on the CPU per draw: model-view x projection x aspect (its product builder,
   // 0x9327e0 in bio4.exe 1.1.0). No camera row and no bone palette in any of them.
   constexpr uint32_t world_view_projection_row = object_row_offset + 0;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout();

   // Core's "SceneMotionVectors" config. Its rows must feed SV_Position: the screen passes read matWVP too (orthographic), "main.cpp"
   // keeps them out per draw.
   constexpr std::array<SceneMotionVectors::Camera, 1> cameras = {{
      {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = world_view_projection_row, .row_vectors = true, .position_rows = true},
   }};
   // The tie-break transform: the product itself (no world matrix exists), per object and per frame; a frame's camera step keeps the
   // nearest candidate the same object (Kung Fu Panda's)
   constexpr std::array<SceneMotionVectors::TieBreakRow, 1> tie_break_rows = {{
      {.row = world_view_projection_row, .row_vectors = true},
   }};
   // No draw reads a camera alone: "main.cpp" lays the exe's view projection out at matWVP's rows when the scene opens
   constexpr SceneMotionVectors::Camera frame_camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = world_view_projection_row, .row_vectors = true};
   // CPU skinned characters (no bone palette, so skinned meshes are drawn per matrix or rewritten in dynamic vertex buffers): their opaque
   // draws read last frame's vertices here, past the second run's resource slots (as Mirror's Edge and Dead Space)
   constexpr uint32_t previous_vertices_slot = layout.previous_resources_slot + layout.resource_slots;
} // namespace MotionVectorPatches
