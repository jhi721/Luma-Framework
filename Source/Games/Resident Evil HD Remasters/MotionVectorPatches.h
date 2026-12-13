#pragma once

#include <array>
#include <cstdint>

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's rows for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo"). RE1's MT Framework vertex shaders (CTAB census of its 274 VS):
// fViewProj c1-c4 (row vectors) in 244, fWorld c5-c7 (3x4) in 47, and in 137 the world (or bone) rows from the "tMatrixMap" texture
// (t0) at a per draw base ("CBSkinning"): their second run reads the previous frame's map at t64, which "main.cpp" binds.
// RE0's 261 VS share the layout (fViewProj c1 in 226, "tMatrixMap" in 117); the offline mvcheck passes on both games' shaders.
namespace MotionVectorPatches
{
   using MotionVectorPatch::DgVoodoo::object_row_offset;

   // fViewProj's first row (c1): vertex shaders that never read it (screen passes, GUI, shadow casters with their own projection) are
   // refused. c1 also holds fScreenHalfPixelOffset and others in the screen passes (CTAB): "main.cpp" tells the scene draws apart by
   // their targets, not by this row.
   constexpr uint32_t view_projection_row = object_row_offset + 1;
   // fWorld's first row (c5), the 47 vertex shaders that place an object with constants
   constexpr uint32_t world_row = object_row_offset + 5;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout(view_projection_row);

   // Core's "SceneMotionVectors" config. fViewProj is the camera alone in every scene vertex shader, so it is also the frame camera
   // (taken from the scene's first draw that reads it): no exe read. Its rows must feed SV_Position.
   constexpr SceneMotionVectors::Camera view_projection = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = view_projection_row, .row_vectors = true, .position_rows = true};
   constexpr std::array<SceneMotionVectors::Camera, 1> cameras = {view_projection};
   constexpr SceneMotionVectors::Camera frame_camera = view_projection;
   // The tie-break transform: fWorld (3 dp4 rows, translation in w). The "tMatrixMap" vertex shaders have none in constants: unmatched,
   // they keep their own vc4 (their map base) with last frame's camera, and run 2 reads last frame's map at that base, which is their
   // object's motion while the base stays put (one static draw's base held over 3 frames, live 2026-12-12).
   constexpr std::array<SceneMotionVectors::TieBreakRow, 1> tie_break_rows = {{
      {.row = world_row},
   }};
} // namespace MotionVectorPatches
