#pragma once

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's slots for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo") and its "SceneMotionVectors" config. The second vertex shader run reads the previous frame's per-draw
// constants (vc4: view projection, world matrix, bone palette) from another slot.
namespace MotionVectorPatches
{
   // vc4: view projection c0-c3, camera position c4, world matrix c5-c8 (skinned: bones c5-c229, world matrix c230-c233). Row vector
   // matrices (UE3's). No translated vertex shader declares a resource. Every dumped pixel shader writes o0 only.
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::object_slot;
   using SceneMotionVectors::reactive_slot;
   using SceneMotionVectors::target_slot;
   // The first vc4 row of the view projection (c0). Vertex shaders that never read it (shadow and LocalToView projections, the 29 of
   // 420 in the shader cache that don't place vertices with it) are refused: they don't draw the scene's camera view.
   constexpr uint32_t view_projection_row = object_row_offset;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout(view_projection_row);
   // One camera kind (the layout already requires its first row; the camera position c4 moves with it, for camera facing vertices)
   constexpr std::array<SceneMotionVectors::Camera, 1> cameras = {{
      {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = view_projection_row, .rows_read = 1, .row_vectors = true, .camera_rows = 5},
   }};
   // The world matrix rows a vertex shader reads, to tell draws apart: dgVoodoo uploads every D3D9 register, so a row it doesn't read
   // holds another draw's data. Skinned first: their bones cover c5-c8. A vertex shader reading neither is drawn untransformed (camera
   // motion only).
   constexpr std::array<SceneMotionVectors::TieBreakRow, 2> tie_break_rows = {{
      {.row = object_row_offset + 230, .row_vectors = true},
      {.row = object_row_offset + 5, .row_vectors = true},
   }};
   constexpr SceneMotionVectors::Camera frame_camera = cameras[0];
} // namespace MotionVectorPatches
