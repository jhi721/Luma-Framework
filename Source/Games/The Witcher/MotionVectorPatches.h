#pragma once

#include <array>

#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// Motion vectors for a game that renders none, by patching whole DXBC containers (see Core's "motion_vector_patch.h"). This file
// holds the game's rows for Core's "SceneMotionVectors". Vertex shaders run twice: the second run reads the previous frame's per-draw
// constants from another slot, and only its SV_Position is kept, as an extra output. Pixel shaders write the UV space delta from the
// current to the previous position to an extra target. The slots are dgVoodoo 2.87.3's ("MotionVectorPatch::DgVoodoo"), as in Mass
// Effect 2007, which uses the same wrapper. Validated offline on every dumped and generated vertex shader.
namespace MotionVectorPatches
{
   // D3DX assigns the vc4 registers per effect, so no row filters the vertex shaders that project with the camera. Each one's matrices
   // come from "VertexShaderRegisters.h" by its hash (see "FindShaderMatrices" in main.cpp). No translated vertex shader declares a resource.
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::reactive_slot;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout();
   // No fixed rows (see above)
   constexpr std::array<SceneMotionVectors::Camera, 0> cameras = {};
   constexpr std::array<SceneMotionVectors::TieBreakRow, 0> tie_break_rows = {};
   // The frame's view projection (column vectors), which no draw reads alone. main.cpp builds it from the scene's first perspective draw
   // ("TakeFrameCamera") and keeps it at D3D9 c256, past the 256 constants a D3D9 vertex shader can read (the game's highest is c90).
   constexpr SceneMotionVectors::Camera frame_camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = object_row_offset + 256};
} // namespace MotionVectorPatches
