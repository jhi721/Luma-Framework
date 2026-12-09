#pragma once

#include <array>
#include <cstdint>

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

namespace KFP
{
   // The game's rows for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
   // "MotionVectorPatch::DgVoodoo"). The second vertex shader run reads the previous frame's per-draw constants (vc4) from another slot.
   namespace MotionVectorPatches
   {
      using MotionVectorPatch::DgVoodoo::object_row_offset;
      using SceneMotionVectors::reactive_slot;

      // vc4 rows (c<N> at row N + 20). CTAB census of the vs_3_0 materials and the exe's vertex shaders: every
      // camera is a product dp4'd against 4 consecutive registers, register base + i = clip component i (column vectors), position from
      // v0. GPU skinning (bones are constants: last frame's come with the previous vc4), so no previous vertices.
      // Skinned: BoneArrayWorld c0-c191 (3 rows per bone, relatively indexed), viewProj c192 or c201. The c201 ones read c192-c195 as
      // something else, and one odd shader names c192 worldViewProj: both are told apart by what feeds SV_Position.
      constexpr uint32_t skinned_view_projection_row = object_row_offset + 192;
      constexpr uint32_t skinned_view_projection_after_row = object_row_offset + 201;
      // Lit statics (LuxLightSet_Irradiance c0-c8 first): worldViewProj c9, world c13-c15. One worldView c13 + proj c9 shader reads the same
      // rows (classified here too).
      constexpr uint32_t irradiance_world_view_projection_row = object_row_offset + 9;
      constexpr uint32_t irradiance_world_row = object_row_offset + 13;
      // worldViewProj c0 (alone, or with world c4 or c7, or localWorld c7), worldView c4 + proj c0 (the projection is the product's last
      // factor: reprojected like one), and the exe's LOCAL_TO_SCREEN / WORLD_TO_SCREEN / LocalToScreen c0 (particles, 2D)
      constexpr uint32_t world_view_projection_row = object_row_offset + 0;
      constexpr uint32_t world_row = object_row_offset + 4;
      constexpr uint32_t local_world_row = object_row_offset + 7;
      // Grass (worldViewProj c59) and an unknown one (c50), with relatively indexed instance arrays from c0
      constexpr uint32_t grass_world_view_projection_row = object_row_offset + 59;
      constexpr uint32_t other_world_view_projection_row = object_row_offset + 50;
      // Not patched: no camera (blurFrame, the water simulation splats, MaterialColor, 6 without constants): screen passes

      // No camera row filter: shadow, Z, reflection and screen passes are told apart by their bound targets
      constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout();

      // Core's "SceneMotionVectors" config, in priority order (the first kind whose rows a vertex shader reads and feeds to SV_Position
      // wins: the irradiance statics read c0-c3 too, the c201 skinned c192-c195). Each is reprojected as a product ending in the camera's
      // projection (a skinned view projection too): the frame camera can't be read from the exe (see "frame_camera").
      constexpr std::array<SceneMotionVectors::Camera, 6> cameras = {{
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = skinned_view_projection_after_row, .position_rows = true},
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = skinned_view_projection_row, .position_rows = true},
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = irradiance_world_view_projection_row, .position_rows = true},
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = grass_world_view_projection_row, .position_rows = true},
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = other_world_view_projection_row, .position_rows = true},
         {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = world_view_projection_row, .position_rows = true},
      }};
      // The tie-break transform (3x4, column vectors): the irradiance statics' world c13, then world c4 and c7, then c0 as a relative base
      // (the first bone, the instance arrays) or read directly (a worldViewProj c0 alone: its product, per object). Ten world c4 and five
      // c0 shaders also read c13 (Diffuse_Color, viewInv), and some c0 ones read c4 or c7 (material constants): shared by a mesh's copies,
      // which then match by their draw order.
      constexpr std::array<SceneMotionVectors::TieBreakRow, 4> tie_break_rows = {{
         {.row = irradiance_world_row},
         {.row = world_row},
         {.row = local_world_row},
         {.row = object_row_offset + 0, .relative = true},
      }};
      // The frame camera: no shader reads a camera alone that every scene draws, and the exe's camera cycles through the reflection and
      // shadow views. "main.cpp" derives the view projection from the scene's draws and lays it out here.
      constexpr SceneMotionVectors::Camera frame_camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = object_row_offset};
   } // namespace MotionVectorPatches
} // namespace KFP
