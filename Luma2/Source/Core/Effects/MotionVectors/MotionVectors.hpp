#pragma once

#include <cstdint>

// A scene's motion vectors from the game's own mesh draws, for a game that renders none: each draw's vertex shader runs a second
// time with the previous frame's per-draw constants of the same object (MotionVectorPatch.hpp), found by its draw key and tie-break
// transform. D3D11/D3D11MotionVectors.hpp holds what a game calls.
namespace Luma {
namespace Effects {
namespace MotionVectors {
// Column vector matrices in the per-draw constants (one row per clip space component), or row vector ones (`row_vectors`: UE3's).
// Rows are absolute (dgVoodoo: include Patch::DgVoodoo::OBJECT_ROW_OFFSET).
enum class CameraType : uint8_t
{
   ViewProjection, // `row`: the product
   WorldViewProjection, // `row`: the product
   ViewAndProjection, // `row`: the view (3x4, or 4x4), `projection_row`
   WorldViewAndProjection, // `row`: the world view, `projection_row`
};

struct Camera
{
   CameraType type = CameraType::ViewProjection;
   uint32_t row = 0;
   uint32_t projection_row = 0;
   // How many rows of each matrix a vertex shader must read to be of this kind (a position uses all 4 of a product, a view may
   // have 3)
   uint32_t rows_read = 4;
   bool row_vectors = false; // The transpose (ViewProjection and WorldViewProjection only)
   // The rows compared and swapped with the camera (ViewProjection only): its matrix, and the rows after it that move with it
   // (UE3's camera position, which camera facing vertices read)
   uint32_t camera_rows = 4;
   // The matrix' rows (both matrices' for the two matrix kinds) must feed SV_Position (Dxbc::GetPositionConstantDependencies), and
   // so must `also_position_row` (UINT32_MAX: none). For games whose packed scalar constants fill whole rows next to the matrices,
   // so that reading 4 rows tells nothing (Dead Space 3).
   bool position_rows = false;
   uint32_t also_position_row = UINT32_MAX;

   constexpr bool operator==(const Camera&) const = default;
};

// The tie-break transform between the draws sharing a key: the 3x4 at `row` (a `relative` index: a bone palette's first bone), or
// with `row_vectors` the 4x4 row vector matrix there
struct TieBreakRow
{
   uint32_t row = 0; // 0: none
   bool relative = false;
   bool row_vectors = false;
};

// What a pixel shader is patched to write
enum class PixelPatch : uint8_t
{
   MotionVectors, // An opaque draw
   MaskAlpha, // The reactive masks of an alpha blended draw
   MaskAdditive, // SRC_ALPHA / ONE
   MaskAdditiveOne, // ONE / ONE
   MaskPremultiplied, // ONE / INV_SRC_ALPHA (Config::masks_only and get_mask_patch)
   Blended, // An alpha blended draw's own motion vectors
   BlendedMask, // And its reactive masks
   // Of the game, through Config::patch_pixel_shader
   Game0,
   Game1,
   Game2,
   Game3,
   Count,
};

// For the log and the dev tools
constexpr const char* GetName(PixelPatch patch)
{
   switch (patch)
   {
   case PixelPatch::MotionVectors: return "motion vectors";
   case PixelPatch::MaskAlpha: return "mask (alpha blended)";
   case PixelPatch::MaskAdditive: return "mask (additive)";
   case PixelPatch::MaskAdditiveOne: return "mask (ONE / ONE)";
   case PixelPatch::MaskPremultiplied: return "mask (premultiplied)";
   case PixelPatch::Blended: return "blended motion vectors";
   case PixelPatch::BlendedMask: return "blended motion vectors and mask";
   case PixelPatch::Game0: return "game patch 0";
   case PixelPatch::Game1: return "game patch 1";
   case PixelPatch::Game2: return "game patch 2";
   case PixelPatch::Game3: return "game patch 3";
   case PixelPatch::Count: break;
   }
   return "?";
}

// Why a draw got no motion vectors
enum class Reject : uint8_t
{
   ExtraTarget, // Another target past the game's
   NoScene, // Not open, or no color or depth bound
   DepthTest,
   Blend,
   OtherDepthColor, // Not the scene's
   Format, // Config::accept_scene_color
   Size,
   Create,
   Shaders, // One can't be patched
   NoCamera, // The vertex shader reads none of the cameras
   OtherCamera, // Config::frame_camera_only
   Count,
};

// A frame's counts
struct Stats
{
   uint32_t motion_vector_draws = 0;
   uint32_t jitter_draws = 0;
   uint32_t reactive_draws = 0;
   uint32_t matched = 0; // Of the motion vector draws, those with last frame's constants of their object
   uint32_t previous_palettes = 0; // Of the matched ones, those reading last frame's palette (Config::palette_slot)
   uint32_t camera_only = 0;
   uint32_t other_camera = 0; // Zero motion
   uint32_t uncopied = 0; // No upload of their constants seen yet
   uint32_t maps = 0;
   uint32_t updates = 0;
   uint32_t other_maps = 0; // A partial or appending write of a tracked buffer: the copies miss it
   uint32_t untransformed = 0; // Vertex shaders without a tie-break transform (camera motion only)
   uint32_t unmatched_new_key = 0; // No object of last frame had their key
   uint32_t unmatched_candidates = 0; // Some had it, none was accepted (Development builds)
   uint32_t inexact_matches = 0; // Found by the nearest scan, not an equal transform
   uint32_t tiebreak_collisions = 0; // Objects sharing a key and a transform with other constants (Development builds)
   uint32_t view_restarts = 0; // RestartView
   // The previous vertices (Config::previous_vertices_slot)
   uint32_t cpu_vertex_draws = 0; // Draws from a vertex buffer the CPU wrote, and of them the matched ones
   uint32_t cpu_vertex_matched = 0;
   uint32_t previous_vertices = 0; // Draws reading their previous vertices
   uint32_t vertex_writes = 0;
   uint32_t vertex_copies = 0;
   uint32_t vertex_copies_clipped = 0; // Of them, cut at the limit per draw
   uint32_t no_input_position = 0; // Their input layout has no known POSITION
   uint32_t vertex_stream_bytes = 0; // Config::streamed_vertices: refused appends included
   uint32_t vertex_stream_full = 0; // Draws the full stream refused (it grows at the next frame)
   uint32_t vertex_runs_lost = 0; // Batched copies dropped: their source was discarded before they were issued
   uint32_t vertex_source_discards = 0; // WRITE_DISCARD maps of this frame's copy sources
   uint32_t run_place_misses = 0; // Matched draws without last frame's vertices at their run place
   uint32_t rejected[size_t(Reject::Count)] = {};
};
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
