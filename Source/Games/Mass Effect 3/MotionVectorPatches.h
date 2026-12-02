#pragma once

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's slots for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo") and its "SceneMotionVectors" config. The second vertex shader run reads the previous frame's per-draw
// constants (vc4: view projection, world matrix, bone palette) from another slot.
namespace MotionVectorPatches
{
   // vc4 rows, from a CTAB census of the 3614 vs_3_0 in "GlobalShaderCache-PC-D3D-SM3.bin" and "RefShaderCache-PC-D3D-SM3.upk"
   // (NOTES.md "Depth, AA, AO"). UE3 2012 draws in translated world space: view projection c0-c3 (all 3047 that read it, row vectors,
   // without the camera translation), camera position c4, "PreViewTranslation" c5 (574), world matrix c6-c9 (2158; decals: their
   // "DecalMatrix" c6, the world matrix c10), skinned: bones c6-c230, world matrix c231-c234 (347). ME2's layout has no "PreViewTranslation"
   // row (its world matrix starts at c5), so its rows don't apply.
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::reactive_slot;
   // The first vc4 row of the view projection (c0). Vertex shaders that never read it are refused, as they don't draw the scene's
   // camera view: 567 of 3614, the shadow and LocalToView projections, canvas and post-process.
   constexpr uint32_t view_projection_row = object_row_offset;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout(view_projection_row);
   // One camera kind. The camera position c4 moves with it (camera facing vertices read it).
   constexpr std::array<SceneMotionVectors::Camera, 1> cameras = {{
      {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = view_projection_row, .rows_read = 1, .row_vectors = true, .camera_rows = 5},
   }};
   // "PreViewTranslation" (minus the camera position). Not one of the camera's rows: a vertex shader not reading it holds an older
   // frame's (D3D9 registers keep their values), so comparing it would split the frame's camera mid frame. Every world matrix includes it,
   // and instanced foliage's "InstancedViewTranslation" (212 vertex shaders, c6-c13, no world matrix) is taken to move with it.
   constexpr uint32_t pre_view_translation_row = object_row_offset + 5;
   // The world matrix rows a vertex shader reads, to tell draws apart: dgVoodoo uploads every D3D9 register, so a row it doesn't read
   // holds another draw's data. Skinned first: their bones cover c6-c9. A vertex shader reading neither is drawn untransformed (camera
   // motion only, e.g. instanced foliage). Decals tie-break on their "DecalMatrix" at c6, which is as unique per draw.
   constexpr std::array<SceneMotionVectors::TieBreakRow, 2> tie_break_rows = {{
      {.row = object_row_offset + 231, .row_vectors = true},
      {.row = object_row_offset + 6, .row_vectors = true},
   }};
   constexpr SceneMotionVectors::Camera frame_camera = cameras[0];
} // namespace MotionVectorPatches
