#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "motion_vector_patch.h"
#include "patched_draws.h"

// A scene's motion vectors from the game's own mesh draws (dgVoodoo D3D9 games): each draw's vertex shader runs a second time with the
// previous frame's vc4 of the same object ("motion_vector_patch.h"), found by its draw key and tie-break transform ("patched_draws.h").
// The state machine: the CPU copies of vc4, the patched shader caches, the draw key and previous frame match, the
// camera-only fallback, the motion vector target and the reactive mask target, the jitter. A game decides when its scene opens and
// ends (OpenScene's refusals, the fill, the upscaler); it calls "BeginFrame", "DrawWithMotionVectors" and "DrawWithJitter".
// Include after "core.hpp", with the game defining LUMA_PATCH_BYTECODE_SYNC (the shaders are read from the patch context). A game provides a "Game" type (template argument) with:
//   static constexpr const char* log_tag;
//   static constexpr MotionVectorPatch::Layout layout;
//   static constexpr std::array<Camera, N> cameras;           // Ordered: the first one a vertex shader reads wins
//   static constexpr std::array<TieBreakRow, N> tie_break_rows; // Ordered likewise
//   static constexpr Camera frame_camera;                      // VIEW_PROJECTION or VIEW_AND_PROJECTION
//   static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)];
//   static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc);
//   static bool ReactiveMaskUsed(const DeviceData& device_data);     // The upscaler reads the reactive masks
//   static bool CanFill(DeviceData& device_data);                    // The fill can run this frame (its depth and shader exist)
//   static std::vector<uint8_t> PatchPixelShader(PixelShaderPatch patch, const uint8_t* code, size_t code_size, std::string* error);
//   optional: static bool IsExcludedPixelShader(uint32_t pixel_shader_hash); // Alpha blended draws with it keep what's behind them
//   optional: static void FillMarkersBeforeBlend(ID3D11Device*, ID3D11DeviceContext*, DeviceData&);
//   optional: static bool AcceptFrameCamera(const std::vector<uint8_t>& constants); // A draw's vc4 can be the frame's camera (else
//                                                                                     // the next draw of its kind is asked)
//   optional: static constexpr bool second_scene_color = true;       // A second color target "AcceptSceneColor" passes (the first one
//                                                                     // accepted stays "scene_color"), with the same scene depth
//   optional: static constexpr bool latest_second_scene_color = true; // With "second_scene_color": another target with the scene depth
//                                                                     // replaces it (Resident Evil 0's pass between the prepass and the
//                                                                     // scene color), else it's refused ("other_depth_color")
//   optional: static constexpr bool second_scene_reactive = true;    // The alpha blended draws into "second_scene_color" write the
//                                                                     // reactive masks too (else only the ones into "scene_color")
//   optional: static constexpr PixelShaderPatch blended_mask_patch;  // "BLENDED" plus the reactive mask, for the unmatched alpha blended
//   optional: static bool MaskUnmatchedBlended(DeviceData&);   // draws into "reactive_target" (their own motion is unknown)
//   optional: static constexpr PixelShaderPatch additive_one_mask_patch; // The reactive mask of the ONE / ONE draws without a
//                                                                         // stencil test (UE3 2009's BLEND_Additive translucents, not its
//                                                                         // stencil tested light passes), "ReactiveMode::ADDITIVE_ONE"
//   optional: static bool PatchesReplacement(uint32_t pixel_shader_hash); // Its pixel shaders are patched from their replacement file
//                                                                          // (when loaded), not from the game's code
//   optional: static constexpr uint32_t previous_vertices_slot;      // A free VS resource slot: the opaque draws from dynamic vertex
//                                                                     // buffers move by their previous vertices too (see
//                                                                     // "MotionVectorPatch::PreviousVertices")
//   optional: static constexpr bool streamed_vertices = true;        // Every draw streams its vertices into shared dynamic buffers, at
//                                                                     // other offsets each frame (a GX port): the draw key leaves out the
//                                                                     // buffers, their offsets and the first vertex and index, so the
//                                                                     // tie-break transform alone tells apart the objects sharing shaders
//                                                                     // and counts. A WORLD_VIEW_PROJECTION draw whose tie-break is its
//                                                                     // product takes the product's world part (snapped) instead, from
//                                                                     // the frame camera (a 4x4 VIEW_PROJECTION), so it holds still
//                                                                     // while the camera moves
//   optional: static bool FindShaderMatrices(const uint8_t* code, size_t code_size, Camera* camera, TieBreakRow* tie_break);
//             A vertex shader's camera and tie-break transform (row 0: none) from its bytecode, for engines whose compiler places them
//             per shader (UE3 2007's D3D9 parameters). Asked before "cameras" and "tie_break_rows", which decide when it's false. Its
//             camera is of the frame camera's kind when it matches the "frame_camera"'s type, "row_vectors" and "camera_rows"
//             (VIEW_PROJECTION only), at any row: the frame camera then keeps it at "frame_camera.row" (see "ReadSceneDrawConstants").
//   optional: static constexpr uint32_t pre_view_translation_row; // UE3 2011's translated world: the vc4 row of "PreViewTranslation"
//             (absolute, outside the frame camera's "camera_rows"), for a row vector VIEW_PROJECTION frame camera. Its view projection
//             and world matrices leave out the camera's translation, which the shaders reading this row add themselves, so the
//             camera-only draws and the fill also move by the translation's change (see "State::pre_view_translation").
//   optional: static constexpr uint32_t game_target_count; // The game's own targets of a scene draw (slots below it, at most
//             "target_slot"), kept bound with the added ones (a depth of field CoC at o1); else the scene target alone
//   optional: static bool DrawnWithFrameCamera(const std::vector<uint8_t>& constants, const PatchedShader<ID3D11VertexShader>&,
//             const std::vector<uint8_t>& frame_camera); // A WORLD_VIEW_PROJECTION draw's product has the frame camera in it (else
//             every one is taken as such): the camera-only fallback skips the others (a sky with its own projection)
//   optional: static constexpr bool unmasked_depth_writes = true; // The blended draws that write depth write no reactive mask
//             (engines drawing their opaque materials and additive light passes blended, with depth writes)
namespace SceneMotionVectors
{
   namespace Dg = MotionVectorPatch::DgVoodoo;

   constexpr uint32_t object_slot = Dg::object_slot;
   constexpr uint32_t jitter_slot = Dg::jitter_slot;
   constexpr uint32_t target_slot = Dg::target_slot;
   // The reactive masks, written by the scene's alpha blended draws (their pixel shaders patched with "PatchPixelShaderReactive")
   constexpr uint32_t reactive_slot = target_slot + 1;
   // The game's own targets of a scene draw ("Game::game_target_count", else the scene target alone)
   template <typename Game>
   constexpr uint32_t GameTargetCount()
   {
      if constexpr (requires { Game::game_target_count; })
      {
         static_assert(Game::game_target_count >= 1 && Game::game_target_count <= target_slot);
         return Game::game_target_count;
      }
      else
      {
         return 1;
      }
   }
   // A camera matrix' 4 rows in vc4
   constexpr UINT CAMERA_SIZE = 4 * 16;
   static_assert(sizeof(PatchedDraws::ObjectTransform) == 3 * 16);

   // Column vector matrices in vc4 (one row per clip space component), or row vector ones ("row_vectors": UE3's). Rows are absolute
   // (include "Dg::object_row_offset").
   enum class CameraType : uint8_t
   {
      VIEW_PROJECTION,           // "row": the product
      WORLD_VIEW_PROJECTION,     // "row": the product
      VIEW_AND_PROJECTION,       // "row": the view (3x4, or 4x4), "projection_row"
      WORLD_VIEW_AND_PROJECTION, // "row": the world view, "projection_row"
   };
   struct Camera
   {
      CameraType type;
      uint32_t row;
      uint32_t projection_row = 0;
      // How many rows of each matrix a vertex shader must read to be of this kind (a position uses all 4 of a product, a view may
      // have 3)
      uint32_t rows_read = 4;
      bool row_vectors = false; // The transpose (VIEW_PROJECTION and WORLD_VIEW_PROJECTION only)
      // The rows compared and swapped with the camera (VIEW_PROJECTION only): its matrix, and the rows after it that move with it
      // (UE3's camera position, which camera facing vertices read)
      uint32_t camera_rows = 4;
      // The matrix' rows (both matrices' for the two matrix kinds) must feed SV_Position ("DXBC::GetPositionConstantDependencies"), and
      // so must "also_position_row" (UINT32_MAX: none). For games whose packed scalar constants fill whole rows next to the matrices,
      // so that reading 4 rows tells nothing (Dead Space 3).
      bool position_rows = false;
      uint32_t also_position_row = UINT32_MAX;
      constexpr bool operator==(const Camera&) const = default;
   };
   // The tie-break transform between the draws sharing a key: the 3x4 at "row" (a "relative" index: a bone palette's first bone), or
   // with "row_vectors" the 4x4 row vector matrix there ("PatchedDraws::ReadRowVectorTransform")
   struct TieBreakRow
   {
      uint32_t row;
      bool relative = false;
      bool row_vectors = false;
   };

   // "DrawWithMotionVectors" refusals, counted per frame in DEVELOPMENT ("mv.rejected.*")
   enum MotionVectorReject
   {
      REJECT_EXTRA_TARGET,
      REJECT_NO_SCENE,
      REJECT_DEPTH_TEST,
      REJECT_BLEND,
      REJECT_OTHER_DEPTH_COLOR,
      REJECT_FORMAT,
      REJECT_SIZE,
      REJECT_CREATE,
      REJECT_SHADERS,
      REJECT_NO_CAMERA,
      REJECT_COUNT
   };
#if DEVELOPMENT
   constexpr const char* MOTION_VECTOR_REJECT_NAMES[REJECT_COUNT] = {"extra_target", "no_scene", "depth_test", "blend", "other_depth_color", "format", "size", "create", "shaders", "no_camera"};
#endif

   // A draw's blend for the reactive masks (see "ClassifyBoundBlend")
   enum class ReactiveBlend : uint8_t
   {
      NONE,
      ALPHA,
      ADDITIVE,
   };

   // A pixel shader's patch: the motion vector target, the mask target of an alpha blended or additive draw, or an alpha blended
   // draw's own motion vectors; the game's own patches (its "PatchPixelShader") follow
   enum class PixelShaderPatch : uint8_t
   {
      MOTION_VECTORS,
      MASK_ALPHA,
      MASK_ADDITIVE,
      BLENDED,
      GAME_0,
      GAME_1,
      GAME_2,
      GAME_3,
      COUNT
   };

   // An offline motion vector check reads a game's config above without the rest of core.hpp
#ifndef SCENE_MOTION_VECTORS_CONFIG_ONLY
   using ConstantsCopy = PatchedDraws::ObjectConstants::Copy;
   using BoundStates = PatchedDraws::BoundStates<object_slot, jitter_slot, MotionVectorPatch::DgVoodoo::previous_slots[0].second>;

   // A game shader's patched version (null if refused), patched on first use, by its hash; a vertex shader's with the bytes of vc4 it
   // reads ("DXBC::ConstantBufferBytes": the previous frame's copy uploads only those), its camera kind and the vc4 byte offsets of
   // its matrices (0 for none: no motion vectors) and of its tie-break transform (0 for none)
   template <typename T>
   struct PatchedShader
   {
      com_ptr<T> shader;
      UINT read_size = 0;
      UINT camera_offset = 0;
      UINT projection_offset = 0;     // The second matrix of the two matrix kinds
      UINT camera_end = 0;            // The bytes of vc4 the camera needs
      UINT camera_size = CAMERA_SIZE; // A VIEW_PROJECTION camera's bytes ("Camera::camera_rows")
      UINT translation_offset = 0;
      bool row_vector_transform = false; // Its tie-break's "row_vectors"
      CameraType camera_type = CameraType::VIEW_PROJECTION;
      bool camera_row_vectors = false;         // Its camera's "row_vectors"
      bool frame_camera = false;               // Of the game's "frame_camera" kind
      bool reads_pre_view_translation = false; // Of the frame camera's kind, reading "Game::pre_view_translation_row"
#if DEVELOPMENT
      std::string refusal; // Why "shader" is null ("luma_mv_patches")
#endif
   };

   // Motion vector draws by draw key (shaders, buffers, arguments), with their tie-break transform and vc4. A draw takes the previous
   // frame's vc4 of its key's nearest draw (same object, a frame earlier), its camera included.
   struct MotionVectorObject
   {
      PatchedDraws::ObjectTransform transform;
      ConstantsCopy constants;
      // A dynamic vertex buffer's vertices as drawn, from the draw's first vertex (raw view): taken over by the draw matching the object
      // a frame later, which reads them and copies its own over them (mutable: matches are found in last frame's const list)
      mutable com_ptr<ID3D11Buffer> vertices;
      mutable com_ptr<ID3D11ShaderResourceView> vertices_srv;
      uint32_t run_place = 0; // See "PatchedDraws::FrameObjects::SameRunPlace"
      // A "streamed_vertices" game's instead: where its frame's vertex stream holds its vertices, from its first vertex (bytes,
      // UINT32_MAX: none), and their stride (see "State::vertex_streams")
      uint32_t vertices_offset = UINT32_MAX;
      uint32_t vertices_stride = 0;
   };

   // An input layout's POSITION (semantic index 0) of 3 or 4 floats, for the previous vertices
   struct InputPosition
   {
      UINT slot;
      UINT offset;
      UINT components;
   };
   // The previous vertices' copy limit per draw: an indexed draw's last vertex isn't known, it copies to its buffer's end
   constexpr UINT PREVIOUS_VERTICES_MAX_BYTES = 256 * 1024;

#if DEVELOPMENT
   // Per frame counts for the MCP (the last complete frame's)
   struct MotionVectorStats
   {
      uint32_t motion_vector_draws = 0, jitter_draws = 0, reactive_draws = 0, matched = 0, camera_only = 0, other_camera = 0, uncopied = 0, maps = 0, updates = 0, other_maps = 0, sr_draws = 0;
      uint32_t tiebreak_collisions = 0; // Objects sharing a key and a transform with other constants ("PatchedDraws::CountTieBreakCollisions")
      uint32_t untransformed = 0;       // Motion vector draws of vertex shaders without a tie-break transform (camera motion only)
      uint32_t bound_state_mismatches = 0;
      uint32_t constants_pool = 0;
      uint32_t prepass_drawn = 0;
      uint32_t previous_vertices = 0;      // Draws reading their previous vertices
      uint32_t vertex_copies = 0;          // Dynamic vertex buffer copies (the previous vertices of the next frame)
      uint32_t vertex_copies_clipped = 0;  // Of them, cut at "PREVIOUS_VERTICES_MAX_BYTES"
      uint32_t vertex_writes = 0;          // Vertex buffer writes recorded
      uint32_t no_input_position = 0;      // Opaque draws whose input layout has no known POSITION
      uint32_t vertex_stream_bytes = 0;    // "streamed_vertices": the frame's vertex stream bytes, refused appends included
      uint32_t vertex_stream_full = 0;     // Candidate draws the full stream refused (it grows at the next frame)
      uint32_t vertex_runs_lost = 0;       // Batched copies dropped: their source was discarded before they were issued
      uint32_t vertex_source_discards = 0; // WRITE_DISCARD maps of this frame's copy sources (how often dgVoodoo's rings wrap)
      uint32_t run_place_misses = 0;       // Matched candidate draws without last frame's vertices at their run place
      uint32_t cpu_vertex_draws = 0;       // Opaque draws from a vertex buffer the CPU wrote, and of them the matched ones
      uint32_t cpu_vertex_matched = 0;
      uint32_t unmatched_new_key = 0;    // Transformed draws without a match: no object of last frame had their key, or some had
      uint32_t unmatched_candidates = 0; // but none was accepted
      uint32_t inexact_matches = 0;      // Matches found by the nearest scan, not an equal transform
      uint32_t view_restarts = 0;        // Scenes reopened for a later view (see "RestartView")
      uint32_t ended_by = 0;             // The ending pass's PS hash
      uint32_t rejected[REJECT_COUNT] = {};
   };
#endif

   struct State
   {
      // Motion vectors and jitter this frame: an upscaler or a development toggle (set at present by the game)
      std::atomic<bool> active = false;
      std::shared_mutex mutex;
      // By the shader hash, and the replacement's version above it for "Game::PatchesReplacement" (see "GetPatchedShader")
      std::unordered_map<uint64_t, PatchedShader<ID3D11VertexShader>> vertex_shaders;
      // By "PixelShaderPatch"
      std::unordered_map<uint64_t, PatchedShader<ID3D11PixelShader>> patched_pixel_shaders[size_t(PixelShaderPatch::COUNT)];
      // The motion vector target (sized like the scene; the alpha blending states blend it like their color, the others write it
      // unblended, see "PatchedDraws::OnCreateBlendState")
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav; // Null without typed UAV loads of its format (then no upscaler)
      // The upscaler's depth, built by the game's fill
      com_ptr<ID3D11Texture2D> device_depth;
      com_ptr<ID3D11UnorderedAccessView> device_depth_uav;
      // The reactive and transparency & composition masks (FSR, Luma TAA), written by the fill from "reactive_target"
      com_ptr<ID3D11Texture2D> reactive;
      com_ptr<ID3D11UnorderedAccessView> reactive_uav;
      com_ptr<ID3D11Texture2D> transparency;
      com_ptr<ID3D11UnorderedAccessView> transparency_uav;
      // The additive draws' mask of the previous frame, which the fill reads and replaces: a laser that went out wrote nothing this
      // frame but is still in the upscaler's history (R32_FLOAT: typed UAV loads of other formats are optional in D3D11)
      com_ptr<ID3D11Texture2D> reactive_previous;
      com_ptr<ID3D11UnorderedAccessView> reactive_previous_uav;
      // What the alpha blended draws wrote (x reactive, y transparency & composition; max blended), read by the fill. Created when a
      // mask user first runs, gone after the game's idle frames.
      com_ptr<ID3D11Texture2D> reactive_target;
      com_ptr<ID3D11RenderTargetView> reactive_target_rtv;
      com_ptr<ID3D11ShaderResourceView> reactive_target_srv;
      uint32_t sr_reactive_frame = 0;
      // A frame opens at its first mesh draw into the scene, starts at its first motion vector draw (the target is cleared) and
      // ends at the game's first post pass, once per present.
      bool scene_open = false;
      bool scene_done = false;
      bool frame_ended = true;
      bool fill_pending = false;
      // The scene's size, the one of its depth. Everything the upscaler reads is this size.
      uint2 scene_size = {};
      com_ptr<ID3D11Resource> depth; // The scene depth (the depth view's resource)
      // The scene color the motion vector draws write, and the game's view of it
      com_ptr<ID3D11Resource> scene_color;
      com_ptr<ID3D11RenderTargetView> scene_rtv;
      // The game's "second_scene_color" (e.g. the translucents' color target when "scene_color" is a depth prepass' target)
      com_ptr<ID3D11Resource> second_scene_color;
      com_ptr<ID3D11RenderTargetView> second_scene_rtv;
      com_ptr<ID3D11Buffer> fill_buffer;
      // The projection jitter (pixels, +y down), chosen when the scene opens; its NDC offset is at the VS "jitter_slot" of every
      // mesh draw depth tested against the scene
      std::array<float, 2> jitter = {};
      std::array<float, 2> jitter_ndc = {}; // The same offset in NDC (y up), as the jitter buffer holds it
      com_ptr<ID3D11Buffer> jitter_buffer;
      // Per-draw lookups kept for the next draw (reset when the scene opens): the jitter path's last depth view and whether it's the
      // scene depth, the motion vector path's last accepted targets and the last blend state's opacity, the last vertex and pixel
      // shader's patched versions (owned by the maps above, never erased)
      ID3D11DepthStencilView* jitter_dsv = nullptr;
      bool jitter_dsv_scene = false;
      ID3D11DepthStencilView* accepted_dsv = nullptr;
      ID3D11BlendState* blend_state = nullptr; // See "ClassifyBoundBlend"
      bool blend_opaque = true;
      bool alpha_blended = false;
      ReactiveBlend reactive_blend = ReactiveBlend::NONE;
      bool additive_one = false; // ONE / ONE (lights and additive translucents alike, see "additive_one_mask_patch")
      uint32_t last_vertex_shader_hash = 0;
      const PatchedShader<ID3D11VertexShader>* last_vertex_shader = nullptr;
      uint32_t last_pixel_shader_hash = 0;
      ID3D11PixelShader* last_pixel_shader = nullptr;
      uint32_t last_blended_pixel_shader_hash = 0;
      ID3D11PixelShader* last_blended_pixel_shader = nullptr;
      PatchedDraws::BoundShader<ID3D11VertexShader> bound_vertex_shader;
      PatchedDraws::BoundShader<ID3D11PixelShader> bound_pixel_shader;
      // The scene's targets refused by "DrawWithMotionVectors" (other depth or color, format, size) and the reason; reset when the
      // scene opens. The shadow maps and the prepass' targets are refused once per frame, not per draw.
      ID3D11RenderTargetView* refused_rtv = nullptr;
      ID3D11DepthStencilView* refused_dsv = nullptr;
      MotionVectorReject refused_reason = REJECT_COUNT;
      // The marker texels got their camera motion before the frame's first alpha blended motion vector draw
      bool markers_filled = false;
      // The immediate context's bindings as the game last bound them (see "PatchedDraws::BoundStates"); the jitter buffer's at
      // "jitter_slot" ("BindJitter")
      BoundStates bound_states;
      // CPU copies of the vc4 buffers the motion vector draws bind (see "PatchedDraws::ObjectConstants"). Not always from one thread
      // (a D3D9 Reset maps from the game's window thread). Restarted at present when motion vectors restart.
      PatchedDraws::ObjectConstants constants;
      // Previous frame constants of the motion vector draws (see "PatchedDraws::PreviousConstants")
      PatchedDraws::PreviousConstants previous_constants;
      PatchedDraws::FrameObjects<MotionVectorObject, PatchedDraws::KeyHash> objects;
      // The frame's camera (vc4 of its first scene depth writing draw of the "frame_camera" kind, or the game's "SetFrameCamera") and the
      // previous frame's
      ConstantsCopy camera;
      ConstantsCopy previous_camera;
      // Current clip space to the previous frame's (column vectors), identity without a previous camera: the fill's, and the world view
      // projection of a draw without a previous one
      Math::Matrix44D reprojection;
      // A "streamed_vertices" game's frame camera, solved once for its world view projection draws' world part (see
      // "DrawWithMotionVectors"): as row vectors, the inverse of the clip x, y and w columns of its first three rows (upper 3x3), and
      // its translation row's. Valid while "camera" is the copy it was solved from. Clip z is left out: next to w (z = 1.0001 w - 100
      // in RE4's projection) it only adds the float rounding of a near collinear column (simulated with RE4's matrices: translation
      // off by up to 4.8 units with it, 0.016 without).
      struct WorldSolve
      {
         static constexpr std::array<size_t, 3> clip_columns = {0, 1, 3};
         ConstantsCopy camera;
         Math::Matrix44D inverse_axes;
         std::array<double, 3> translation;
      };
      std::optional<WorldSolve> world_solve;
      // The last draw's solved world part, its constants and vertex shader: the draws sharing an upload skip the solve
      ConstantsCopy solved_constants;
      const void* solved_vertex_shader = nullptr;
      PatchedDraws::ObjectTransform solved_transform = {};
      // The matched constants bound at the previous slot while "bound_states.previous_bound", and the bytes of them uploaded
      const std::vector<uint8_t>* bound_previous_upload = nullptr;
      UINT bound_previous_read_size = 0;
      // A "pre_view_translation_row" game's PreViewTranslation this frame and last frame, from the first scene draw reading it (a D3D9
      // register keeps its value: the draws not reading it hold an older one), and previous - current, kept from last frame until
      // this frame's is read (zero without both)
      std::optional<std::array<float, 3>> pre_view_translation;
      std::optional<std::array<float, 3>> previous_pre_view_translation;
      std::array<double, 3> pre_view_translation_delta = {};
      // The delta as the frame opened (last frame's), which a restarted view starts from again (see "RestartView")
      std::array<double, 3> frame_start_pre_view_translation_delta = {};
      bool view_restarted = false;           // "RestartView" ran: the next "BeginFrame" reopens this frame
      uint32_t frame_index = 0;              // The Luma frame index of the last motion vector frame
      std::vector<uint8_t> camera_only_copy; // An unmatched draw's constants with last frame's camera (reused)
      // By input layout (under "mutex"), see "OnInitInputLayout"
      std::unordered_map<const void*, InputPosition> input_positions;
      // The previous vertices: the vertex buffers the CPU wrote, by resource, with the Luma frame index of their last write (under
      // "mutex"). Recorded once a game draw opted in. A destroyed buffer's address can come back: its stale frame index never matches.
      std::atomic<bool> track_vertex_writes = false;
      std::unordered_map<uint64_t, uint32_t> vertex_writes;
      // Input layouts created ("OnInitInputLayout"), and the last bound layout's POSITION (components 0: none) as of a count: a new
      // layout at a destroyed one's address is created before it's bound
      std::atomic<uint32_t> input_layout_inits = 0;
      const void* last_input_layout = nullptr;
      uint32_t last_input_layout_inits = 0;
      InputPosition last_input_position = {};
      // A "streamed_vertices" game's previous vertices (see "MotionVectorPatch::PreviousVertices::per_draw_base"): its candidate draws
      // append their vertices to this frame's stream ("vertex_stream_index"), their matches a frame later read them from it as last
      // frame's. Swapped at "BeginFrame", created at the first candidate draw, regrown (both) there past last frame's need.
      struct VertexStream
      {
         com_ptr<ID3D11Buffer> buffer;
         com_ptr<ID3D11ShaderResourceView> srv; // Raw
      };
      std::array<VertexStream, 2> vertex_streams;
      uint32_t vertex_stream_index = 0;
      UINT vertex_stream_size = 2 << 20; // Each one's bytes
      UINT vertex_stream_used = 0;       // This frame's, refused appends included
      bool previous_vertex_stream_valid = false;
      ID3D11ShaderResourceView* bound_vertex_stream_srv = nullptr; // Left bound at "previous_vertices_slot" (reset by "BeginFrame")
      // The previous vertices variant of the last stream draw's shader and vertex layout (by "DrawWithMotionVectors"' key)
      uint64_t stream_variant_key = 0;
      const PatchedShader<ID3D11VertexShader>* stream_variant = nullptr;
      std::vector<uint8_t> stream_base_upload = std::vector<uint8_t>(16); // The jitter slot's c0 of a stream draw (see "BeginFrame")
      // The candidates' copies wait here, a draw continuing the last one's source and stream ranges extending it, and are issued
      // together at the scene end ("FlushVertexCopies"): a copy between draws costs about 14 us of GPU drain on RE4 (4420 a frame).
      // "map_buffer_region" comes after the Map, so a WRITE_DISCARD of a waiting copy's source already lost its bytes: the stream
      // isn't read next frame ("vertex_copies_lost"). Off (a development A/B): a copy at each candidate draw.
      bool vertex_copy_batch = true;
      // Off (a development A/B): the stream draws keep their current vertices (their object's motion only); they still append
      bool stream_previous_vertices = true;
      struct PendingVertexCopy
      {
         com_ptr<ID3D11Buffer> source;
         D3D11_BOX box = {};
         UINT destination = 0;
      };
      std::vector<PendingVertexCopy> pending_vertex_copies;
      std::vector<const ID3D11Buffer*> vertex_copy_sources; // This frame's distinct sources (identity only), for the discard check
      bool vertex_copies_lost = false;
      // Off (a development A/B): the draws keep their own constants with last frame's camera, no object motion
      bool object_motion = true;
#if DEVELOPMENT
      MotionVectorStats stats, last_stats;
      MotionVectorReject draw_reject = REJECT_COUNT; // The current draw's refusal ("REJECT_COUNT" for none), for the MCP trace note
      // "stats.tiebreak_collisions" as last counted, and the Luma frame index it was counted at ("BeginFrame")
      uint32_t tiebreak_collisions = 0;
      uint32_t tiebreak_frame = 0;
#endif

      // The motion vector target and the device depth the fill writes, recreated at their next use
      void ReleaseMotionVectorTargets()
      {
         texture.reset();
         rtv.reset();
         srv.reset();
         uav.reset();
         device_depth.reset();
         device_depth_uav.reset();
         ReleaseReactiveMasks();
      }

      // The reactive masks and what the draws wrote for them, recreated at their next use
      void ReleaseReactiveMasks()
      {
         reactive.reset();
         reactive_uav.reset();
         transparency.reset();
         transparency_uav.reset();
         reactive_previous.reset();
         reactive_previous_uav.reset();
         reactive_target.reset();
         reactive_target_rtv.reset();
         reactive_target_srv.reset();
      }

      // The targets, the object tables' vc4 copies and the fill's buffers, recreated at their next use (caller holds "mutex")
      void ReleaseDrawResources()
      {
         ReleaseMotionVectorTargets();
         objects.Reset();
         fill_buffer.reset();
         previous_constants = {}; // Its 4 MiB dynamic ring is address space too
      }

      // Everything the motion vectors hold (caller holds "mutex"): also the game's scene and depth (taken again at the next scene, so
      // a resize doesn't keep the old ones alive), the cameras, the jitter buffer and the vc4 copies' pool
      void ReleaseSceneResources()
      {
         ReleaseDrawResources();
         depth.reset();
         scene_color.reset();
         scene_rtv.reset();
         second_scene_color.reset();
         second_scene_rtv.reset();
         scene_size = {};
         camera.reset();
         previous_camera.reset();
         jitter_buffer.reset();
         vertex_streams = {};
         pending_vertex_copies.clear();
         vertex_copy_sources.clear();
         vertex_copies_lost = false;
         previous_vertex_stream_valid = false;
         constants.ReleasePool();
         bound_states.ResetShadow();
      }
   };

   // The tracked bindings the "PatchedDraws::BoundStates" events update: the immediate context's. "get" gives the game's state of a
   // device (null if it has none yet).
   template <State* (*get)(reshade::api::device*)>
   BoundStates* GetBoundStates(reshade::api::command_list* cmd_list)
   {
      State* const state = get(cmd_list->get_device());
      const CommandListData* const cmd_list_data = cmd_list->get_private_data<CommandListData>();
      return ((state && cmd_list_data && cmd_list_data->is_primary) ? &state->bound_states : nullptr);
   }

   // The streamed previous vertices: issues the waiting copies into this frame's stream (see "State::vertex_copy_batch"). A game calls
   // it at its scene end; "BeginFrame" does too.
   inline void FlushVertexCopies(State* state, ID3D11DeviceContext* native_device_context)
   {
      ID3D11Buffer* const stream = state->vertex_streams[state->vertex_stream_index].buffer.get();
      for (const State::PendingVertexCopy& copy : state->pending_vertex_copies)
      {
         native_device_context->CopySubresourceRegion(stream, 0, copy.destination, 0, 0, copy.source.get(), 0, &copy.box);
      }
#if DEVELOPMENT
      state->stats.vertex_copies += uint32_t(state->pending_vertex_copies.size());
#endif
      state->pending_vertex_copies.clear();
   }

   // The previous vertices: a CPU write to a vertex buffer this frame
   inline void RecordVertexWrite(reshade::api::device* device, State* state, reshade::api::resource resource)
   {
      if (!state->track_vertex_writes || (device->get_resource_desc(resource).usage & reshade::api::resource_usage::vertex_buffer) == 0)
         return;
      const std::unique_lock lock(state->mutex);
      state->vertex_writes.insert_or_assign(resource.handle, cb_luma_global_settings.FrameIndex);
#if DEVELOPMENT
      state->stats.vertex_writes++;
#endif
   }

   // Motion vectors: a registered vc4 buffer mapped for a whole rewrite, remembered until its Unmap
   template <State* (*get)(reshade::api::device*)>
   void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      State* const state = get(device);
      if (!state || !state->active || !data || !*data)
         return;
      // A waiting copy's source discarded (the event comes after the Map): its bytes are gone, so the stream isn't read next frame
      if (access == reshade::api::map_access::write_discard && std::ranges::find(state->vertex_copy_sources, reinterpret_cast<const ID3D11Buffer*>(resource.handle)) != state->vertex_copy_sources.end())
      {
#if DEVELOPMENT
         state->stats.vertex_source_discards++;
#endif
         const size_t waiting = state->pending_vertex_copies.size();
         std::erase_if(state->pending_vertex_copies, [&](const State::PendingVertexCopy& copy)
            { return copy.source.get() == reinterpret_cast<ID3D11Buffer*>(resource.handle); });
         if (state->pending_vertex_copies.size() != waiting)
         {
            state->vertex_copies_lost = true;
#if DEVELOPMENT
            state->stats.vertex_runs_lost += uint32_t(waiting - state->pending_vertex_copies.size());
#endif
         }
      }
      const PatchedDraws::ObjectConstants::Entry* const registered = state->constants.OnMap(resource.handle, offset, access, data);
      if (!registered && access != reshade::api::map_access::read_only)
      {
         RecordVertexWrite(device, state, resource);
      }
#if DEVELOPMENT
      if (registered && !registered->mapped)
      {
         state->stats.other_maps++; // A partial or appending write: the copies would miss it
      }
#endif
   }

   // Motion vectors: a redirected Map of a vc4 buffer writes its data to the buffer, before its Unmap. Not gated on "State::active":
   // dgVoodoo presents from another thread, which can turn it off between the two.
   template <State* (*get)(reshade::api::device*)>
   void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      State* const state = get(device);
      if (!state)
         return;
      if (state->constants.OnUnmap(resource.handle))
      {
#if DEVELOPMENT
         state->stats.maps++;
#endif
      }
   }

   // Motion vectors: the CPU copy of a vc4 buffer from an UpdateSubresource (before it runs). Needs the unsigned "full add-on support"
   // ReShade (the signed build doesn't raise the event).
   template <State* (*get)(reshade::api::device*)>
   bool OnUpdateBufferRegion(reshade::api::device* device, const void* data, reshade::api::resource resource, uint64_t offset, uint64_t size)
   {
      State* const state = get(device);
      if (!state || !state->active || !data)
         return false;
      if (state->constants.OnUpdate(resource.handle, data, offset, size))
      {
#if DEVELOPMENT
         state->stats.updates++;
#endif
      }
      else
      {
         RecordVertexWrite(device, state, resource);
      }
      return false;
   }

   // The previous vertices: an input layout's POSITION, where the vertex buffer holds it (D3D11 can't query a layout's elements)
   template <State* (*get)(reshade::api::device*)>
   void OnInitInputLayout(reshade::api::device* device, reshade::api::pipeline_layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline)
   {
      for (uint32_t i = 0; i < subobject_count; i++)
      {
         if (subobjects[i].type != reshade::api::pipeline_subobject_type::input_layout)
            continue;
         State* const state = get(device);
         if (!state)
            return;
         const auto* const elements = static_cast<const reshade::api::input_element*>(subobjects[i].data);
         for (uint32_t j = 0; j < subobjects[i].count; j++)
         {
            const reshade::api::input_element& element = elements[j];
            const bool float3 = element.format == reshade::api::format::r32g32b32_float;
            if (element.semantic && _stricmp(element.semantic, "POSITION") == 0 && element.semantic_index == 0 && element.instance_step_rate == 0 && element.offset != D3D11_APPEND_ALIGNED_ELEMENT && (float3 || element.format == reshade::api::format::r32g32b32a32_float))
            {
               const std::unique_lock lock(state->mutex);
               // A destroyed layout's address comes back for a new one (UE3 creates layouts every frame)
               state->input_positions.insert_or_assign(reinterpret_cast<const void*>(pipeline.handle), InputPosition{.slot = element.buffer_binding, .offset = element.offset, .components = (float3 ? 3u : 4u)});
               break;
            }
         }
         state->input_layout_inits++; // After the insertion: "last_input_position" is looked up again
         return;
      }
   }

   template <State* (*get)(reshade::api::device*)>
   void OnDestroyInputLayout(reshade::api::device* device, reshade::api::pipeline pipeline)
   {
      State* const state = get(device);
      if (!state)
         return;
      const std::unique_lock lock(state->mutex);
      state->input_positions.erase(reinterpret_cast<const void*>(pipeline.handle));
   }

   template <State* (*get)(reshade::api::device*)>
   void SetEvents(bool enable)
   {
      const auto set = [enable]<reshade::addon_event event>(typename reshade::addon_event_traits<event>::decl callback)
      {
         if (enable)
         {
            reshade::register_event<event>(callback);
         }
         else
         {
            reshade::unregister_event<event>(callback);
         }
      };
      // The motion vector target in every blend state (and dgVoodoo's impossible per-target blends repaired), the tracked bindings
      // (always current, so the first motion vector frame finds them) and the vc4 copies
      set.template operator()<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<target_slot, reactive_slot, true, true>);
      set.template operator()<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates<get>>);
      set.template operator()<reshade::addon_event::bind_render_targets_and_depth_stencil>(PatchedDraws::OnBindRenderTargetsAndDepthStencil<GetBoundStates<get>>);
      set.template operator()<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates<get>>);
      set.template operator()<reshade::addon_event::bind_vertex_buffers>(PatchedDraws::OnBindVertexBuffers<GetBoundStates<get>>);
      set.template operator()<reshade::addon_event::bind_index_buffer>(PatchedDraws::OnBindIndexBuffer<GetBoundStates<get>>);
      // The vc4 copies' events stay registered too: ReShade changes its callback lists without a lock, and dgVoodoo presents from
      // another thread than the frame's (registering them at present would race the frame's events). They return at once while
      // "State::active" is off.
      set.template operator()<reshade::addon_event::map_buffer_region>(OnMapBufferRegion<get>);
      set.template operator()<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion<get>);
      set.template operator()<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion<get>);
      set.template operator()<reshade::addon_event::init_pipeline>(OnInitInputLayout<get>);
      set.template operator()<reshade::addon_event::destroy_pipeline>(OnDestroyInputLayout<get>);
   }

   // A refused "DrawWithMotionVectors": always false
   inline bool Refuse([[maybe_unused]] State* state, [[maybe_unused]] MotionVectorReject reason)
   {
#if DEVELOPMENT
      state->stats.rejected[reason]++;
      state->draw_reject = reason;
#endif
      return false;
   }

   // A matrix of 4 rows (16 floats) from constants
   inline Math::Matrix44D ReadMatrix(const std::vector<uint8_t>& constants, UINT offset)
   {
      Math::Matrix44D matrix;
      std::copy_n(reinterpret_cast<const float*>(constants.data() + offset), 16, matrix.GetData());
      return matrix;
   }

   inline void WriteMatrix(std::vector<uint8_t>* constants, UINT offset, const Math::Matrix44D& matrix)
   {
      float* const destination = reinterpret_cast<float*>(constants->data() + offset);
      for (int i = 0; i < 16; i++)
      {
         destination[i] = float(matrix.GetData()[i]);
      }
   }

   // A view matrix' 4th row isn't read from the constants: affine
   inline Math::Matrix44D ReadAffineMatrix(const std::vector<uint8_t>& constants, UINT offset)
   {
      Math::Matrix44D matrix = ReadMatrix(constants, offset);
      matrix.GetData()[12] = matrix.GetData()[13] = matrix.GetData()[14] = 0.0;
      matrix.GetData()[15] = 1.0;
      return matrix;
   }

   // The frame camera's clip space transform: its product, or the projection of its view
   template <typename Game>
   Math::Matrix44D ReadFrameViewProjection(const std::vector<uint8_t>& constants)
   {
      static_assert(Game::frame_camera.type == CameraType::VIEW_PROJECTION || Game::frame_camera.type == CameraType::VIEW_AND_PROJECTION);
      static_assert(!Game::frame_camera.row_vectors || Game::frame_camera.type == CameraType::VIEW_PROJECTION);
      static_assert(std::ranges::all_of(Game::cameras, [](const Camera& camera)
         { return camera.type == CameraType::VIEW_PROJECTION || ((!camera.row_vectors || camera.type == CameraType::WORLD_VIEW_PROJECTION) && camera.camera_rows == 4); }));
      if constexpr (Game::frame_camera.type == CameraType::VIEW_PROJECTION)
      {
         Math::Matrix44D matrix = ReadMatrix(constants, Game::frame_camera.row * 16);
         if constexpr (Game::frame_camera.row_vectors)
         {
            matrix.Transpose();
         }
         return matrix;
      }
      else
         return ReadMatrix(constants, Game::frame_camera.projection_row * 16) * ReadAffineMatrix(constants, Game::frame_camera.row * 16);
   }

   // Previous clip space from the current: previous * inverse(current), in double (absolute world translation). A translated world's
   // ("pre_view_translation_row") is previous * translation(previous PreViewTranslation - current) * inverse(current).
   template <typename Game>
   void UpdateReprojection(State* state)
   {
      state->reprojection.SetIdentity();
      if (!state->camera || !state->previous_camera)
         return;
      Math::Matrix44D current = ReadFrameViewProjection<Game>(*state->camera);
      current.Invert();
      const Math::Matrix44D previous = ReadFrameViewProjection<Game>(*state->previous_camera);
      if constexpr (requires { Game::pre_view_translation_row; })
      {
         Math::Matrix44D translation;
         translation.SetIdentity();
         translation.m03 = state->pre_view_translation_delta[0];
         translation.m13 = state->pre_view_translation_delta[1];
         translation.m23 = state->pre_view_translation_delta[2];
         state->reprojection = previous * translation * current;
      }
      else
      {
         state->reprojection = previous * current;
      }
   }

   // The frame's camera, vc4 laid out as the "frame_camera" (from a scene draw, or from the game's CPU state for engines whose opaque
   // draws carry only object products: Dead Space 2, call it after "BeginFrame"). False if "AcceptFrameCamera" refused it.
   template <typename Game>
   bool SetFrameCamera(State* state, ConstantsCopy camera)
   {
      if constexpr (requires { Game::AcceptFrameCamera(*camera); })
      {
         if (!camera || !Game::AcceptFrameCamera(*camera))
            return false;
      }
      state->camera = std::move(camera);
      UpdateReprojection<Game>(state);
      if constexpr (requires { Game::streamed_vertices; })
      {
         // A translated world's tie-break is matched in its own world space ("pre_view_translation_row"), not this one
         static_assert(Game::frame_camera.type == CameraType::VIEW_PROJECTION && Game::frame_camera.camera_rows == 4 && !requires { Game::pre_view_translation_row; }, "The world solve needs a 4x4 view projection frame camera");
         state->world_solve.reset();
         if (state->camera && state->camera->size() >= Game::frame_camera.row * 16 + 64)
         {
            Math::Matrix44D view_projection = ReadMatrix(*state->camera, Game::frame_camera.row * 16);
            if constexpr (!Game::frame_camera.row_vectors)
            {
               view_projection.Transpose();
            }
            State::WorldSolve solve = {.camera = state->camera};
            solve.inverse_axes.SetIdentity();
            for (size_t row = 0; row < 3; row++)
            {
               for (size_t k = 0; k < 3; k++)
               {
                  solve.inverse_axes.GetData()[row * 4 + k] = view_projection.GetData()[row * 4 + State::WorldSolve::clip_columns[k]];
               }
            }
            for (size_t k = 0; k < 3; k++)
            {
               solve.translation[k] = view_projection.GetData()[12 + State::WorldSolve::clip_columns[k]];
            }
            solve.inverse_axes.Invert();
            // Not invertible (no frame camera's x, y and w span the world axes): the tie-break stays the product
            if (std::all_of(solve.inverse_axes.GetData(), solve.inverse_axes.GetData() + 16, [](double value)
                   { return std::isfinite(value); }))
            {
               state->world_solve = std::move(solve);
            }
         }
      }
      return true;
   }

   // A game pixel shader's or the bound vertex shader's patched version (null if refused), patched from Core's bytecode copy on first
   // use (null if it can't be, e.g. a vertex shader that doesn't place vertices with a camera). The maps' nodes are never erased.
   template <typename Game, typename T>
   const PatchedShader<T>& GetPatchedShader(State* state, ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline,
      PixelShaderPatch patch = PixelShaderPatch::MOTION_VECTORS, const MotionVectorPatch::PreviousVertices* previous_vertices = nullptr)
   {
      constexpr bool vertex = std::is_same_v<T, ID3D11VertexShader>;
      auto* const shaders = [&]
      {
         if constexpr (vertex)
            return &state->vertex_shaders;
         else
            return &state->patched_pixel_shaders[size_t(patch)];
      }();
      // A shader patched from its replacement is also keyed by the replacement's version, so a replacement that compiles after the first
      // use, or is reloaded, makes new variants. Until it's loaded, the game's code is patched under the plain hash. "replacement" is
      // copied outside "s_mutex_generic", so we never nest it with "s_mutex_shader_objects".
      const auto replacement_key = [&](std::vector<uint8_t>* replacement)
      {
         uint64_t key = hash;
         // A previous vertices variant by its vertex layout (the low bit set)
         if (previous_vertices)
         {
            key |= (1ull | uint64_t(previous_vertices->stride) << 1 | uint64_t(previous_vertices->offset) << 13 | uint64_t(previous_vertices->components == 4) << 25 | uint64_t(previous_vertices->per_draw_base) << 26) << 32;
         }
         if constexpr (!vertex && requires { Game::PatchesReplacement(hash); })
         {
            if (Game::PatchesReplacement(hash))
            {
               const std::shared_lock lock(s_mutex_shader_objects);
               if (const auto it = custom_shaders_cache.find(hash); it != custom_shaders_cache.end() && it->second && !it->second->code.empty())
               {
                  key |= uint64_t(uint32_t(it->second->preprocessed_hash) | 1u) << 32;
                  if (replacement)
                  {
                     *replacement = it->second->code;
                  }
               }
            }
         }
         return key;
      };
      {
         const std::shared_lock lock(state->mutex);
         if (const auto it = shaders->find(replacement_key(nullptr)); it != shaders->end())
            return it->second;
      }
#if DEVELOPMENT
      const auto create_start = std::chrono::steady_clock::now();
#endif
      std::vector<uint8_t> patched;
      std::string error; // Written by a refusal only
      PatchedShader<T> record;
      std::vector<uint8_t> replacement;
      const uint64_t key = replacement_key(&replacement);
      if (!replacement.empty())
      {
         patched = Game::PatchPixelShader(patch, replacement.data(), replacement.size(), &error);
      }
      else
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            // On top of the shader as created (the game's "PatchShaderBytecodeSync" clamps; the pipeline cache keeps the original bytecode)
            const auto sync_patched = device_data.patch_context.GetShaderData(hash);
            const auto* code = (sync_patched ? sync_patched->code.data() : static_cast<const uint8_t*>(desc->code));
            const size_t code_size = (sync_patched ? sync_patched->code.size() : desc->code_size);
            if constexpr (vertex)
            {
               patched = MotionVectorPatch::PatchVertexShader(code, code_size, Game::layout, &error, nullptr, previous_vertices);
               if (!patched.empty())
               {
                  record.read_size = DXBC::ConstantBufferBytes(code, code_size, object_slot);
                  const auto reads = [&](uint32_t row, bool relative_base = false)
                  {
                     return DXBC::ReadsConstantRow(code, code_size, object_slot, row, relative_base);
                  };
                  const auto reads_matrix = [&](uint32_t row, uint32_t rows_read)
                  {
                     for (uint32_t i = 0; i < rows_read; i++)
                     {
                        if (!reads(row + i))
                           return false;
                     }
                     return true;
                  };
                  // What SV_Position depends on, computed for the first kind that asks for it
                  std::optional<DXBC::PositionConstantDependencies> position_dependencies;
                  const auto feeds_position = [&](uint32_t row, uint32_t rows)
                  {
                     if (!position_dependencies)
                     {
                        position_dependencies.emplace();
                        if (!DXBC::GetPositionConstantDependencies(code, code_size, object_slot, &*position_dependencies))
                        {
                           position_dependencies->rows.reset();
                        }
                     }
                     for (uint32_t i = 0; i < rows; i++)
                     {
                        if (row + i >= DXBC::PositionConstantDependencies::max_rows || !position_dependencies->rows.test(row + i))
                           return false;
                     }
                     return true;
                  };
                  const auto take_camera = [&](const Camera& camera, bool frame_camera)
                  {
                     const bool two_matrices = camera.type == CameraType::VIEW_AND_PROJECTION || camera.type == CameraType::WORLD_VIEW_AND_PROJECTION;
                     record.camera_type = camera.type;
                     record.camera_row_vectors = camera.row_vectors;
                     record.camera_offset = camera.row * 16;
                     record.projection_offset = (two_matrices ? camera.projection_row * 16 : 0);
                     record.camera_size = camera.camera_rows * 16;
                     record.camera_end = (std::max)(record.camera_offset, record.projection_offset) + record.camera_size;
                     record.frame_camera = frame_camera;
                  };
                  const auto take_tie_break = [&](const TieBreakRow& tie_break)
                  {
                     record.translation_offset = tie_break.row * 16;
                     record.row_vector_transform = tie_break.row_vectors;
                  };
                  // The game's own rows for this shader ("FindShaderMatrices"), else the first kinds in its order the shader reads
                  bool found_matrices = false;
                  if constexpr (requires(Camera* camera, TieBreakRow* tie_break) { Game::FindShaderMatrices(code, code_size, camera, tie_break); })
                  {
                     Camera camera = {};
                     TieBreakRow tie_break = {};
                     found_matrices = Game::FindShaderMatrices(code, code_size, &camera, &tie_break);
                     if (found_matrices)
                     {
                        constexpr Camera frame = Game::frame_camera;
                        const bool same_kind = camera.type == CameraType::VIEW_PROJECTION && frame.type == CameraType::VIEW_PROJECTION && camera.row_vectors == frame.row_vectors && camera.camera_rows == frame.camera_rows;
                        take_camera(camera, camera == frame || same_kind);
                        take_tie_break(tie_break);
                     }
                  }
                  if (!found_matrices)
                  {
                     for (const Camera& camera : Game::cameras)
                     {
                        const bool two_matrices = camera.type == CameraType::VIEW_AND_PROJECTION || camera.type == CameraType::WORLD_VIEW_AND_PROJECTION;
                        if (!reads_matrix(camera.row, camera.rows_read) || (two_matrices && !reads_matrix(camera.projection_row, camera.rows_read)))
                           continue;
                        if (camera.position_rows && (!feeds_position(camera.row, camera.rows_read) || (two_matrices && !feeds_position(camera.projection_row, camera.rows_read)) ||
                                                       (camera.also_position_row != UINT32_MAX && !feeds_position(camera.also_position_row, 1))))
                           continue;
                        take_camera(camera, camera == Game::frame_camera);
                        break;
                     }
                     // The tie-break transform: the first row the shader reads (a bone palette's first bone indexed relatively, a
                     // world matrix)
                     for (const TieBreakRow& tie_break : Game::tie_break_rows)
                     {
                        if (reads(tie_break.row, tie_break.relative))
                        {
                           take_tie_break(tie_break);
                           break;
                        }
                     }
                  }
                  if constexpr (requires { Game::pre_view_translation_row; })
                  {
                     record.reads_pre_view_translation = record.frame_camera && reads(Game::pre_view_translation_row);
                  }
               }
            }
            else
            {
               patched = Game::PatchPixelShader(patch, code, code_size, &error);
            }
         }
         else
         {
            error = "no bytecode";
         }
      }
      com_ptr<T> shader;
      if (!patched.empty())
      {
         const HRESULT hr = [&]
         {
            if constexpr (vertex)
               return native_device->CreateVertexShader(patched.data(), patched.size(), nullptr, &shader);
            else
               return native_device->CreatePixelShader(patched.data(), patched.size(), nullptr, &shader);
         }();
         if (FAILED(hr))
         {
            error = std::format("create 0x{:08X}", uint32_t(hr));
         }
#if DEVELOPMENT
         else
         {
            Perf::g_shader_creates.AddLuma(std::chrono::steady_clock::now() - create_start);
         }
#endif
      }
      // Every build logs the unexpected failures (bug reports). The expected refusals are a screen space vertex shader and a pixel
      // shader without a clip offered to the coverage patch. Development also logs every patched shader and the other patches' refusals
      // (the game's own patches are expected to refuse).
      const bool expected = error.starts_with("screen space") || error.starts_with("no clip");
      if ((DEVELOPMENT && (shader || patch < PixelShaderPatch::GAME_0)) || (!shader && !expected))
      {
         // A patched shader's note (the coverage's "inward only") follows "patched"
         std::string status = error;
         if (shader)
         {
            status = (error.empty() ? std::string("patched") : "patched, " + error);
            if (!replacement.empty())
            {
               status += " (replacement)";
            }
         }
         reshade::log::message(((shader || expected) ? reshade::log::level::info : reshade::log::level::warning),
            std::format("[{}] {} 0x{:08X} {}", Game::log_tag, (vertex ? (previous_vertices ? "MV VS (previous vertices)" : "MV VS") : Game::patch_names[size_t(patch)]), hash, status).c_str());
      }
      record.shader = shader;
#if DEVELOPMENT
      if (!shader)
      {
         record.refusal = std::move(error);
      }
#endif
      const std::unique_lock lock(state->mutex);
      const auto [entry, inserted] = shaders->try_emplace(key, std::move(record));
      return entry->second;
   }

   // The bound vertex shader's patched version (null shader if refused), looked up again only when the game's shader changes
   template <typename Game>
   const PatchedShader<ID3D11VertexShader>& GetPatchedVertexShader(State* state, ID3D11Device* native_device, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash)
   {
      if (hash != state->last_vertex_shader_hash || !state->last_vertex_shader)
      {
         state->last_vertex_shader = &GetPatchedShader<Game, ID3D11VertexShader>(state, native_device, device_data, hash, cmd_list_data.pipeline_state_original_vertex_shader);
         state->last_vertex_shader_hash = hash;
      }
      return *state->last_vertex_shader;
   }

   // Classifies the bound blend state (cached in "blend_state"): "blend_opaque" for the motion vectors (additive lights, decals and
   // translucents keep the motion vectors of what's behind them, and so do colorless draws: the occlusion query bounding boxes), and
   // "reactive_blend": NONE not alpha blended (opaque, lights ONE/ONE, shadows DEST_COLOR), ALPHA (SRC_ALPHA / INV_SRC_ALPHA:
   // smoke, glass, water; reactive and transparency & composition), ADDITIVE (SRC_ALPHA / ONE: sparks, glows; reactive)
   inline void ClassifyBoundBlend(ID3D11DeviceContext* native_device_context, State* state)
   {
      ID3D11BlendState* const blend_state = state->bound_states.BlendState(native_device_context);
      if (blend_state == state->blend_state)
         return;
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      if (blend_state)
      {
         blend_state->GetDesc(&blend_desc);
      }
      const D3D11_RENDER_TARGET_BLEND_DESC& rt0 = blend_desc.RenderTarget[0];
      state->blend_opaque = rt0.RenderTargetWriteMask != 0 && (!rt0.BlendEnable || (rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_ZERO && rt0.BlendOp == D3D11_BLEND_OP_ADD));
      state->reactive_blend = ((!rt0.BlendEnable || rt0.SrcBlend != D3D11_BLEND_SRC_ALPHA) ? ReactiveBlend::NONE : (rt0.DestBlend == D3D11_BLEND_ONE ? ReactiveBlend::ADDITIVE : ReactiveBlend::ALPHA));
      // Exactly the states whose motion vector target "PatchedDraws::OnCreateBlendState" blends ("blend_alpha_blended_target")
      state->alpha_blended = rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && rt0.BlendOp == D3D11_BLEND_OP_ADD;
      state->additive_one = rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_ONE && rt0.BlendOp == D3D11_BLEND_OP_ADD;
      state->blend_state = blend_state;
   }

   // The bound targets through "bound_states"' cache ("PatchedDraws::BoundStates::Targets"), with what it can't see itself: the
   // context's native binds and which bound views Core replaced with its upgraded mirrors
   inline const PatchedDraws::TargetViews& BoundTargets(State* state, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data)
   {
      uint32_t replaced_views = (cmd_list_data.ps_dsvs_state[0] == CommandListData::SetAndUpgraded ? 1u << D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT : 0u);
      for (uint32_t slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         replaced_views |= uint32_t(cmd_list_data.ps_rtvs_state[slot] == CommandListData::SetAndUpgraded) << slot;
      }
      return state->bound_states.Targets(native_device_context, cmd_list_data.native_state_changes, replaced_views);
   }

   // A game's queried targets as the views the draws take (the overloads for games that hold them referenced)
   inline void ToRawTargets(const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11RenderTargetView* (&targets)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT])
   {
      for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         targets[slot] = rtvs[slot].get();
      }
   }

   // An alpha blending state blends the motion vector target by the alpha written there: a draw that doesn't write it (one
   // "DrawWithMotionVectors" refused) must not have it bound. Drops it from "rtvs" and from the bound targets.
   inline void UnbindBlendedTarget(State* state, ID3D11DeviceContext* native_device_context, ID3D11RenderTargetView* (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      if (!rtvs[target_slot] || rtvs[target_slot] != state->rtv)
         return;
      ClassifyBoundBlend(native_device_context, state);
      if (!state->alpha_blended)
         return;
      rtvs[target_slot] = nullptr;
      state->bound_states.SetRenderTargets(native_device_context, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
   }
   inline void UnbindBlendedTarget(State* state, ID3D11DeviceContext* native_device_context, com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      ToRawTargets(rtvs, targets);
      UnbindBlendedTarget(state, native_device_context, targets, dsv);
      if (!targets[target_slot])
      {
         rtvs[target_slot].reset();
      }
   }

   // The fill's reactive and transparency & composition masks at "size" (R8, shared with the SR bridge's helper when it runs) and,
   // with "previous", the additive draws' mask of the previous frame (R32F, cleared to 0). Recreated on a size change under "mutex",
   // which this takes (the caller must not hold it). True if the masks are writable.
   inline bool EnsureReactiveMasks(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, uint2 size, bool previous)
   {
      D3D11_TEXTURE2D_DESC desc = {};
      if (state->reactive)
      {
         state->reactive->GetDesc(&desc);
      }
      if (desc.Width != size.x || desc.Height != size.y)
      {
         const std::unique_lock lock(state->mutex);
         state->reactive.reset();
         state->reactive_uav.reset();
         state->transparency.reset();
         state->transparency_uav.reset();
         state->reactive_previous.reset();
         state->reactive_previous_uav.reset();
         desc = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R8_UNORM, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         const auto create_mask = [&](ID3D11Texture2D** texture)
         {
            return SRBridge::CreateSharableTexture(native_device, desc, texture);
         };
         if (SUCCEEDED(create_mask(&state->reactive)))
         {
            native_device->CreateUnorderedAccessView(state->reactive.get(), nullptr, &state->reactive_uav);
         }
         if (SUCCEEDED(create_mask(&state->transparency)))
         {
            native_device->CreateUnorderedAccessView(state->transparency.get(), nullptr, &state->transparency_uav);
         }
         if (previous)
         {
            const CD3D11_TEXTURE2D_DESC previous_desc(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(native_device->CreateTexture2D(&previous_desc, nullptr, &state->reactive_previous)) &&
                SUCCEEDED(native_device->CreateUnorderedAccessView(state->reactive_previous.get(), nullptr, &state->reactive_previous_uav)))
            {
               constexpr float zero[4] = {};
               native_device_context->ClearUnorderedAccessViewFloat(state->reactive_previous_uav.get(), zero);
            }
         }
      }
      return state->reactive_uav && state->transparency_uav && (!previous || state->reactive_previous_uav);
   }

   // The common half of a game's scene opening, once the game accepted the scene's targets: the scene's depth and size, last frame's
   // camera and objects rolled over (unless frames without a scene came between) and the jitter ("jitter_px", +y down) the whole scene
   // draws with, written to the jitter buffer. False if that failed: no jitter (the game resets what depends on it).
   // "viewport_size": the scene's viewport when it covers only part of the depth (Resident Evil 0), it scales the jitter to NDC.
   inline bool BeginFrame(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ID3D11DepthStencilView* dsv, const uint2& depth_size, const std::array<float, 2>& jitter_px, const uint2* viewport_size = nullptr)
   {
      state->scene_open = true;
      const bool same_size = state->scene_size == depth_size;
      state->scene_size = depth_size;
      state->depth.reset();
      dsv->GetResource(&state->depth);
      state->scene_color.reset();
      state->scene_rtv.reset();
      state->second_scene_color.reset();
      state->second_scene_rtv.reset();
      state->jitter_dsv = nullptr;
      state->bound_states.ResetDepthTest();
      state->bound_states.ResetShadow();
      state->accepted_dsv = nullptr;
      state->refused_rtv = nullptr;
      state->refused_dsv = nullptr;
      state->bound_states.jitter_bound = false;
      // Last frame's copies go back to the pool, the camera changes
      state->bound_states.previous_bound = false;
      state->solved_constants.reset();
      state->blend_state = nullptr;
      state->blend_opaque = true;
      state->alpha_blended = false;
      state->reactive_blend = ReactiveBlend::NONE;
      state->additive_one = false;
      // A view restarted in this frame (see "RestartView"): last frame's camera and objects were rolled over when the frame opened
      if (std::exchange(state->view_restarted, false))
      {
         state->pre_view_translation_delta = state->frame_start_pre_view_translation_delta;
      }
      else
      {
         // Last frame's camera and objects are the previous ones, unless frames without a scene (menus, videos) came between
         const bool previous_valid = state->camera && same_size && cb_luma_global_settings.FrameIndex - state->frame_index <= 1;
         state->previous_camera = (previous_valid ? state->camera : nullptr);
         state->camera = nullptr;
         state->previous_pre_view_translation = (previous_valid ? state->pre_view_translation : std::nullopt);
         state->pre_view_translation.reset();
         if (!state->previous_pre_view_translation)
         {
            state->pre_view_translation_delta = {};
         }
         state->frame_start_pre_view_translation_delta = state->pre_view_translation_delta;
         state->frame_index = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
         // Counted every 30 frames, kept in between: its sort took 0.75 ms a frame on RE4's 13.4k draws
         if (cb_luma_global_settings.FrameIndex - state->tiebreak_frame >= 30)
         {
            // Objects without a transform match by their draw key alone: any twin has the same vertices
            state->tiebreak_collisions = PatchedDraws::CountTieBreakCollisionsOfEquivalence(state->objects.Current(), [](const auto& a, const auto& b)
               { return a.transform == PatchedDraws::ObjectTransform{} || PatchedDraws::SameBytes(a.constants, b.constants); });
            state->tiebreak_frame = cb_luma_global_settings.FrameIndex;
         }
         state->stats.tiebreak_collisions = state->tiebreak_collisions;
#endif
         state->objects.EndFrame(previous_valid);
         // The streamed previous vertices ("vertex_streams"): this frame's, its last copy issued, is last frame's now. Both are
         // recreated larger (at the next candidate draw, losing last frame's) when it refused appends.
         FlushVertexCopies(state, native_device_context);
         state->vertex_stream_index ^= 1;
         state->previous_vertex_stream_valid = previous_valid && !std::exchange(state->vertex_copies_lost, false);
         state->vertex_copy_sources.clear();
         state->bound_vertex_stream_srv = nullptr;
         constexpr UINT min_vertex_stream_size = 2 << 20, max_vertex_stream_size = 64 << 20;
         if (state->vertex_stream_used > state->vertex_stream_size && state->vertex_stream_size < max_vertex_stream_size)
         {
            state->vertex_stream_size = std::clamp(std::bit_ceil(state->vertex_stream_used), min_vertex_stream_size, max_vertex_stream_size);
            const std::unique_lock lock(state->mutex);
            state->vertex_streams = {};
         }
         state->vertex_stream_used = 0;
      }
      // Pixels to NDC (y up)
      state->jitter = jitter_px;
      const uint2& jitter_extent = (viewport_size ? *viewport_size : depth_size);
      state->jitter_ndc = {state->jitter[0] * 2.f / float(jitter_extent.x), state->jitter[1] * -2.f / float(jitter_extent.y)};
      const float ndc_jitter[4] = {state->jitter_ndc[0], state->jitter_ndc[1], 0.f, 0.f};
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(state->jitter_buffer), ndc_jitter, sizeof(ndc_jitter)))
      {
         // No stale jitter on the scene draws either: no motion vectors this frame
         state->jitter = {};
         state->jitter_ndc = {};
         state->jitter_buffer.reset();
         return false;
      }
      return true;
   }

   // Drops the open scene's view for a later one of the same frame into the scene's depth (a scene capture drawn before the main view,
   // which is the last before post): its camera, PreViewTranslation, objects and motion vectors go, last frame's stay. The game then
   // opens the scene again ("BeginFrame" doesn't roll the frame over a second time); the next motion vector draw clears the targets.
   inline void RestartView(State* state)
   {
      state->scene_open = false;
      state->camera = nullptr;
      state->pre_view_translation.reset();
      state->objects.ClearCurrent();
      state->frame_ended = true;
      state->fill_pending = false;
      state->view_restarted = true;
#if DEVELOPMENT
      state->stats.view_restarts++;
#endif
   }

   // The jitter buffer, bound once per scene (no translated shader reads its slot, Luma draws nothing during the scene; a game bind over
   // it resets "jitter_bound", see "PatchedDraws::OnPushConstantBuffers")
   inline void BindJitter(ID3D11DeviceContext* native_device_context, State* state)
   {
      if (std::exchange(state->bound_states.jitter_bound, true))
         return;
      ID3D11Buffer* const jitter = state->jitter_buffer.get();
      native_device_context->VSSetConstantBuffers(jitter_slot, 1, &jitter);
   }

   // What the next frame keeps of a draw's vc4: only the bytes its vertex shader reads (at least its camera and tie-break transform),
   // copied from the buffer's latest upload. A draw reading all of it (skinned) shares the entry's one copy. Null if the upload doesn't
   // hold the camera yet.
   inline ConstantsCopy SnapshotConstants(State* state, PatchedDraws::ObjectConstants::Entry* entry, const PatchedShader<ID3D11VertexShader>& vertex_shader)
   {
      if (entry->latest.size() < vertex_shader.camera_end)
         return nullptr;
      constexpr size_t row_vector_matrix_size = 4 * 16;
      const size_t transform_size = (vertex_shader.row_vector_transform ? row_vector_matrix_size : sizeof(PatchedDraws::ObjectTransform));
      const size_t min_size = (std::max)(size_t(vertex_shader.camera_end), vertex_shader.translation_offset != 0 ? vertex_shader.translation_offset + transform_size : 0);
      return state->constants.Snapshot(*entry, vertex_shader.read_size, min_size);
   }

   // A scene draw's vc4 buffer, registered for copies at every Map and Update, and its entry (null without an upload holding the
   // draw's camera), for a vertex shader with a camera. The frame's camera and the reprojection are taken here, at the first scene
   // draw of the "frame_camera" kind.
   struct SceneDrawConstants
   {
      ID3D11Buffer* buffer = nullptr;
      PatchedDraws::ObjectConstants::Entry* entry = nullptr;
   };
   template <typename Game>
   SceneDrawConstants ReadSceneDrawConstants(ID3D11DeviceContext* native_device_context, State* state, const PatchedShader<ID3D11VertexShader>& vertex_shader)
   {
      SceneDrawConstants result;
      result.buffer = state->bound_states.ObjectBuffer(native_device_context);
      if (!result.buffer)
         return result;
      PatchedDraws::ObjectConstants::Entry& entry = state->constants.Register(result.buffer);
      // An upload from before the hooks paused is stale (the draw stays uncopied until the next one)
      if (const auto* const latest = state->constants.Latest(entry); !latest || latest->size() < vertex_shader.camera_end)
         return result;
      result.entry = &entry;
      // Any scene draw of the frame camera's kind: the prepass and the base passes share the camera, and the prepass' draws reach here
      // only once they are jittered (after the upscaler's first frame, which needs this camera for its fill)
      // A world view and projection shader takes it too when the frame camera is a view and projection: its draw holds the view in its
      // vc4 rows as well, and the statics' prepass draws may come before the first skinned one
      bool takes_frame_camera = vertex_shader.frame_camera;
      if constexpr (Game::frame_camera.type == CameraType::VIEW_AND_PROJECTION)
      {
         takes_frame_camera |= vertex_shader.camera_type == CameraType::WORLD_VIEW_AND_PROJECTION && vertex_shader.projection_offset == Game::frame_camera.projection_row * 16;
      }
      if (!state->camera && takes_frame_camera)
      {
         ConstantsCopy camera = SnapshotConstants(state, &entry, vertex_shader);
         // A "FindShaderMatrices" camera at another row: a copy with its rows at the frame camera's, which every reader of "camera" expects
         // (only a VIEW_PROJECTION one, whose frame kind's row is otherwise always its own). It allocates on the draw path, at most once a
         // frame (the first frame camera draw): the pooled copies are const, and only a game with that hook gets here.
         if constexpr (Game::frame_camera.type == CameraType::VIEW_PROJECTION)
         {
            constexpr UINT frame_offset = Game::frame_camera.row * 16;
            if (camera && vertex_shader.camera_offset != frame_offset)
            {
               auto moved = std::make_shared<std::vector<uint8_t>>((std::max)(camera->size(), size_t(frame_offset + vertex_shader.camera_size)));
               std::copy(camera->begin(), camera->end(), moved->begin());
               std::memcpy(moved->data() + frame_offset, camera->data() + vertex_shader.camera_offset, vertex_shader.camera_size);
               camera = std::move(moved);
            }
         }
         SetFrameCamera<Game>(state, std::move(camera));
      }
      return result;
   }

   // The bound draw writes depth and the game keeps such blended draws out of the reactive mask ("Game::unmasked_depth_writes")
   template <typename Game>
   bool DepthWritingBlendUnmasked(State* state, ID3D11DeviceContext* native_device_context)
   {
      if constexpr (requires { Game::unmasked_depth_writes; })
         return Game::unmasked_depth_writes && state->bound_states.DepthWritten(native_device_context);
      else
         return false;
   }

   // Draws an opaque or alpha blended draw into the scene color (alone, with the scene depth) with the patched shaders, adding the
   // motion vector target ("target_slot", past the game's) and the previous frame's vc4 ("previous_slots"). False if it can't (the
   // draw then goes to "DrawWithJitter").
   template <typename Game>
   bool DrawWithMotionVectors(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data,
      const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, ID3D11RenderTargetView* const (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      // These targets are created on the native device, so ReShade never reports their views to "OnInitResourceView": put in its
      // cache, the texture upgrade chain (which looks at every bound target) finds them without a device call. Called outside
      // "state->mutex". A game view later created at a released view's address overwrites the entry.
      const auto track_view = [&](ID3D11View* view)
      {
         com_ptr<ID3D11Resource> resource;
         view->GetResource(&resource);
         const std::unique_lock device_lock(device_data.mutex);
         device_data.resource_upgrades.original_views_to_original_resources[reinterpret_cast<uintptr_t>(view)] = reinterpret_cast<uintptr_t>(resource.get());
      };
      // The scene target alone (or the game's targets, "GameTargetCount"), plus the motion vector and mask targets the last patched
      // draws left bound
      constexpr uint32_t game_targets = GameTargetCount<Game>();
      for (UINT slot = game_targets; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         if (rtvs[slot] && (slot != target_slot || rtvs[slot] != state->rtv) && (slot != reactive_slot || rtvs[slot] != state->reactive_target_rtv))
            return Refuse(state, REJECT_EXTRA_TARGET);
      }
      if (!rtvs[0] || !dsv || !state->scene_open)
         return Refuse(state, REJECT_NO_SCENE);
      if (!state->bound_states.DepthTested(native_device_context))
         return Refuse(state, REJECT_DEPTH_TEST);
      ClassifyBoundBlend(native_device_context, state);
      // Alpha blended draws (SRC_ALPHA / INV_SRC_ALPHA) take their own motion vectors too, blended by their alpha: the particles are
      // such draws. Additive ones and the other blends keep what's behind them.
      const bool blended = state->alpha_blended;
      if (!state->blend_opaque && !blended)
         return Refuse(state, REJECT_BLEND);
      if constexpr (requires { Game::IsExcludedPixelShader(0u); })
      {
         if (blended && Game::IsExcludedPixelShader(uint32_t(original_shader_hashes.pixel_shaders[0])))
            return Refuse(state, REJECT_BLEND);
      }
      // Known targets: checked, and the motion vector target built for them (the depth prepass' R32F targets are refused here)
      constexpr bool second_scene_color = []
      {
         if constexpr (requires { Game::second_scene_color; })
            return Game::second_scene_color;
         else
            return false;
      }();
      constexpr bool latest_second_scene_color = []
      {
         if constexpr (requires { Game::latest_second_scene_color; })
            return Game::latest_second_scene_color;
         else
            return false;
      }();
      bool created_target = false;
      if ((rtvs[0] != state->scene_rtv && (!second_scene_color || rtvs[0] != state->second_scene_rtv)) || dsv != state->accepted_dsv)
      {
         if (rtvs[0] == state->refused_rtv && dsv == state->refused_dsv)
            return Refuse(state, state->refused_reason);
         const auto refuse = [&](MotionVectorReject reason)
         {
            state->refused_rtv = rtvs[0];
            state->refused_dsv = dsv;
            state->refused_reason = reason;
            return Refuse(state, reason);
         };
         com_ptr<ID3D11Resource> depth;
         dsv->GetResource(&depth);
         com_ptr<ID3D11Resource> color;
         rtvs[0]->GetResource(&color);
         const bool second = state->scene_color && color != state->scene_color;
         if (depth != state->depth || !color || (second && (!second_scene_color || (!latest_second_scene_color && state->second_scene_color && color != state->second_scene_color))))
            return refuse(REJECT_OTHER_DEPTH_COLOR);
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
         rtvs[0]->GetDesc(&rtv_desc);
         D3D11_TEXTURE2D_DESC color_desc = {};
         if (com_ptr<ID3D11Texture2D> color_texture; SUCCEEDED(color->QueryInterface(&color_texture)))
         {
            color_texture->GetDesc(&color_desc);
         }
         // The upscaler reads the scene: the game's test includes a shader resource view. Filtered by the resource, not the view
         // (dgVoodoo binds single-slice array views). A multisampled scene is refused here only on MSAA's first frame (the game's
         // MSAA flag then stops this path).
         if (!Game::AcceptSceneColor(rtv_desc, color_desc))
            return refuse(REJECT_FORMAT);
         const uint2 size = {color_desc.Width, color_desc.Height};
         if (size != state->scene_size)
            return refuse(REJECT_SIZE);
         const std::unique_lock lock(state->mutex);
         D3D11_TEXTURE2D_DESC desc = {};
         if (state->texture)
         {
            state->texture->GetDesc(&desc);
         }
         // R16G16_FLOAT: FSR keeps 16 bits internally; the error is under 0.1% of the motion (BL GOTY)
         constexpr DXGI_FORMAT format = DXGI_FORMAT_R16G16_FLOAT;
         if (desc.Width != size.x || desc.Height != size.y)
         {
            state->ReleaseMotionVectorTargets();
            // The fill reads the target back through its UAV
            D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {format};
            const bool typed_uav_load = SUCCEEDED(native_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
            desc = CD3D11_TEXTURE2D_DESC(format, size.x, size.y, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (typed_uav_load ? D3D11_BIND_UNORDERED_ACCESS : 0u));
            if (FAILED(SRBridge::CreateSharableTexture(native_device, desc, &state->texture)) || FAILED(native_device->CreateRenderTargetView(state->texture.get(), nullptr, &state->rtv)))
            {
               state->texture.reset();
               state->rtv.reset();
               return Refuse(state, REJECT_CREATE);
            }
            created_target = true;
            if (typed_uav_load)
            {
               native_device->CreateUnorderedAccessView(state->texture.get(), nullptr, &state->uav);
            }
            native_device->CreateShaderResourceView(state->texture.get(), nullptr, &state->srv);
            const CD3D11_TEXTURE2D_DESC depth_desc(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(SRBridge::CreateSharableTexture(native_device, depth_desc, &state->device_depth)))
            {
               native_device->CreateUnorderedAccessView(state->device_depth.get(), nullptr, &state->device_depth_uav);
            }
            state->frame_ended = true;
         }
         if (second)
         {
            state->second_scene_color = color;
            state->second_scene_rtv = rtvs[0];
         }
         else
         {
            state->scene_color = color;
            state->scene_rtv = rtvs[0];
         }
         state->accepted_dsv = dsv;
      }
      if (created_target)
      {
         track_view(state->rtv.get());
      }

      const auto& vertex_shader = GetPatchedVertexShader<Game>(state, native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
      // The alpha blended draws write no masks: they write their own motion vectors, and FSR's reactive and transparency & composition
      // masks are for content without them (AMD's FSR manual)
      ID3D11PixelShader* pixel_shader = nullptr;
      if (blended)
      {
         // Looked up again only when the game's shader changes, as the opaque one: nearly every material draw of some games blends
         if (const uint32_t pixel_shader_hash = original_shader_hashes.pixel_shaders[0]; pixel_shader_hash != state->last_blended_pixel_shader_hash)
         {
            state->last_blended_pixel_shader = GetPatchedShader<Game, ID3D11PixelShader>(state, native_device, device_data, pixel_shader_hash, cmd_list_data.pipeline_state_original_pixel_shader, PixelShaderPatch::BLENDED).shader.get();
            state->last_blended_pixel_shader_hash = pixel_shader_hash;
         }
         pixel_shader = state->last_blended_pixel_shader;
      }
      else
      {
         if (const uint32_t pixel_shader_hash = original_shader_hashes.pixel_shaders[0]; pixel_shader_hash != state->last_pixel_shader_hash)
         {
            state->last_pixel_shader = GetPatchedShader<Game, ID3D11PixelShader>(state, native_device, device_data, pixel_shader_hash, cmd_list_data.pipeline_state_original_pixel_shader).shader.get();
            state->last_pixel_shader_hash = pixel_shader_hash;
         }
         pixel_shader = state->last_pixel_shader;
      }
      if (!vertex_shader.shader || !pixel_shader || !state->jitter_buffer)
         return Refuse(state, REJECT_SHADERS);
      // A shader without a camera has no motion to rebuild
      if (vertex_shader.camera_offset == 0)
         return Refuse(state, REJECT_NO_CAMERA);
      // The game's vc4 (object, camera and bones in one). The slots added past it stay bound after the draw: no translated shader reads
      // a constant buffer past b4.
      const SceneDrawConstants scene_constants = ReadSceneDrawConstants<Game>(native_device_context, state, vertex_shader);
      if (std::exchange(state->frame_ended, false))
      {
         state->markers_filled = false;
         state->fill_pending = state->uav && state->device_depth_uav && Game::CanFill(device_data);
         // The fill's marker: the largest float16 (a larger clear value is stored as it in R16G16_FLOAT)
         const FLOAT clear_value = (state->fill_pending ? 65504.f : 0.f);
         const FLOAT clear[4] = {clear_value, clear_value, 0.f, 0.f};
         native_device_context->ClearRenderTargetView(state->rtv.get(), clear);
         // The reactive masks: what the alpha blended draws write, from zero
         bool created_reactive_target = false;
         if (Game::ReactiveMaskUsed(device_data) && !state->reactive_target)
         {
            D3D11_TEXTURE2D_DESC mv_desc;
            state->texture->GetDesc(&mv_desc);
            const CD3D11_TEXTURE2D_DESC reactive_desc(DXGI_FORMAT_R8G8_UNORM, mv_desc.Width, mv_desc.Height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            const std::unique_lock lock(state->mutex);
            if (SUCCEEDED(native_device->CreateTexture2D(&reactive_desc, nullptr, &state->reactive_target)) && SUCCEEDED(native_device->CreateRenderTargetView(state->reactive_target.get(), nullptr, &state->reactive_target_rtv)))
            {
               native_device->CreateShaderResourceView(state->reactive_target.get(), nullptr, &state->reactive_target_srv);
               created_reactive_target = true;
            }
            state->sr_reactive_frame = cb_luma_global_settings.FrameIndex;
         }
         if (created_reactive_target)
         {
            track_view(state->reactive_target_rtv.get());
         }
         if (state->reactive_target_rtv)
         {
            const FLOAT zero[4] = {};
            native_device_context->ClearRenderTargetView(state->reactive_target_rtv.get(), zero);
         }
      }

      // The buffer's copy as of this draw (null until its first upload)
      ConstantsCopy constants;
      if (scene_constants.entry)
      {
         constants = SnapshotConstants(state, scene_constants.entry, vertex_shader);
      }
      // The previous frame's vc4: the same object's from last frame, else this draw's with last frame's camera (no object motion).
      // None (no CPU copy yet, another camera): the current one (zero motion).
      const std::vector<uint8_t>* upload = nullptr;
      bool object_matched = false;
      // The previous vertices: the variant reading them, their view, and this draw's vertices copied after it for the next frame
      const PatchedShader<ID3D11VertexShader>* draw_vertex_shader = &vertex_shader;
      ID3D11ShaderResourceView* previous_vertices_srv = nullptr;
      com_ptr<ID3D11Buffer> vertex_copy_source;
      ID3D11Buffer* vertex_copy_destination = nullptr;
      D3D11_BOX vertex_copy_box = {};
      // A "streamed_vertices" game's previous vertices come from last frame's stream instead (see "State::vertex_streams"), at this
      // byte offset (UINT32_MAX: none)
      constexpr bool vertex_stream = requires { Game::streamed_vertices; Game::previous_vertices_slot; };
      UINT stream_base = UINT32_MAX;
      if (constants)
      {
         // Draw key: same mesh, same shaders, no instance count. The offsets go with the buffers: queried with them, else tracked
         // with them.
         UINT vertex_offset, vertex_stride, index_offset;
         ID3D11Buffer* const vertex_buffer = state->bound_states.VertexBuffer(native_device_context, &vertex_offset, &vertex_stride);
         ID3D11Buffer* const index_buffer = state->bound_states.IndexBuffer(native_device_context, &index_offset);
#if DEVELOPMENT
         if (state->bound_states.check && state->bound_states.tracked && (vertex_offset != state->bound_states.vertex_offset || vertex_stride != state->bound_states.vertex_stride || index_offset != state->bound_states.index_offset))
         {
            state->stats.bound_state_mismatches++;
         }
#endif
         const DrawDispatchData& draw_data = last_draw_dispatch_data;
         // The previous vertices (see below): an opaque draw from a vertex buffer the CPU wrote this frame or the last (dgVoodoo presents
         // from another thread, so the frame index can step between a write at the frame's start and its draw). Its key leaves the
         // buffer out: dgVoodoo gives a D3D9 buffer rewritten with DISCARD another D3D11 one every frame.
         bool cpu_vertices = false;
         if constexpr (requires { Game::previous_vertices_slot; } && !vertex_stream)
         {
            state->track_vertex_writes = true;
            if (!blended && vertex_buffer)
            {
               const std::shared_lock lock(state->mutex);
               const auto it = state->vertex_writes.find(reinterpret_cast<uint64_t>(vertex_buffer));
               cpu_vertices = it != state->vertex_writes.end() && cb_luma_global_settings.FrameIndex - it->second <= 1;
            }
         }
         uint64_t key = 0;
         if constexpr (requires { Game::streamed_vertices; })
         {
            for (const uint64_t value : {uint64_t(original_shader_hashes.vertex_shaders[0]), uint64_t(original_shader_hashes.pixel_shaders[0]), uint64_t(draw_data.index_count), uint64_t(draw_data.vertex_count)})
            {
               HashCombine(key, value);
            }
         }
         else
         {
            for (const uint64_t value : {uint64_t(original_shader_hashes.vertex_shaders[0]), uint64_t(original_shader_hashes.pixel_shaders[0]), (cpu_vertices ? 0 : reinterpret_cast<uint64_t>(vertex_buffer)), uint64_t(vertex_offset),
                    reinterpret_cast<uint64_t>(index_buffer), uint64_t(index_offset), uint64_t(draw_data.index_count), uint64_t(draw_data.first_index), uint64_t(uint32_t(draw_data.vertex_offset)),
                    uint64_t(draw_data.vertex_count), uint64_t(draw_data.first_vertex)})
            {
               HashCombine(key, value);
            }
         }
         constexpr UINT frame_matrix_offset = Game::frame_camera.row * 16;
         constexpr UINT frame_projection_offset = Game::frame_camera.projection_row * 16;
         // The tie-break between the objects sharing a key (props, characters): the 3x4 transform at the shader's translation row (the
         // first bone, the world matrix; see "PatchedDraws::ObjectTransform"), copied as it is. The effects without a world matrix have
         // none: their draws keep their own constants with last frame's camera (static).
         PatchedDraws::ObjectTransform transform = {};
         bool untransformed = vertex_shader.translation_offset == 0;
         if (vertex_shader.row_vector_transform)
         {
            transform = PatchedDraws::ReadRowVectorTransform(constants->data() + vertex_shader.translation_offset);
         }
         else if (!untransformed)
         {
            std::memcpy(transform.data(), constants->data() + vertex_shader.translation_offset, sizeof(transform));
         }
         else if constexpr (Game::frame_camera.type == CameraType::VIEW_AND_PROJECTION)
         {
            // A world view shader's object (the statics, which still move: platforms, doors) has no world matrix row: its world is
            // inverse(view) * world view, the view from the frame camera's rows of the same draw (see "ReadSceneDrawConstants")
            if (vertex_shader.camera_type == CameraType::WORLD_VIEW_AND_PROJECTION)
            {
               Math::Matrix44D world = ReadAffineMatrix(*constants, frame_matrix_offset);
               world.Invert();
               world = world * ReadAffineMatrix(*constants, vertex_shader.camera_offset);
               for (size_t i = 0; i < transform.size(); i++)
               {
                  transform[i] = float(world.GetData()[i]);
               }
               untransformed = false;
            }
         }
         if constexpr (requires { Game::streamed_vertices; })
         {
            // A world view projection tie-break is the product, which moves with the camera: replaced by its world part (product =
            // world x frame camera, row vectors; the world's last column is 0, 0, 0, 1), so a camera-only change leaves it equal and
            // "FindNearest"'s exact paths (draw order, exact index) hit while the camera moves. Snapped, translation to 1 world unit and
            // the axes to 1/64: the game's float products leave up to 0.016 units in the translation and 2e-6 in the axes
            // (simulated, camera and objects up to 5e4 units from the origin), far under the grids, which still tell apart rotations
            // a degree apart; a value on a grid edge (under 1 % of objects per camera move there) only falls back to the nearest scan.
            const auto& solve = state->world_solve;
            if (!untransformed && solve && solve->camera == state->camera && vertex_shader.camera_type == CameraType::WORLD_VIEW_PROJECTION && vertex_shader.translation_offset == vertex_shader.camera_offset)
            {
               if (state->solved_constants == constants && state->solved_vertex_shader == &vertex_shader)
               {
                  transform = state->solved_transform;
               }
               else
               {
                  Math::Matrix44D product = ReadMatrix(*constants, vertex_shader.camera_offset);
                  if (!vertex_shader.camera_row_vectors)
                  {
                     product.Transpose();
                  }
                  for (size_t row = 0; row < 4; row++)
                  {
                     const double homogeneous = (row == 3 ? 1.0 : 0.0);
                     std::array<double, 3> axes_part = {};
                     for (size_t k = 0; k < 3; k++)
                     {
                        axes_part[k] = product.GetData()[row * 4 + State::WorldSolve::clip_columns[k]] - homogeneous * solve->translation[k];
                     }
                     for (size_t column = 0; column < 3; column++)
                     {
                        double world_value = 0.0;
                        for (size_t k = 0; k < 3; k++)
                        {
                           world_value += axes_part[k] * solve->inverse_axes.GetData()[k * 4 + column];
                        }
                        const double steps_per_unit = (row == 3 ? 1.0 : 64.0);
                        // The tie-break's layout: a row vector matrix' rows, else the transpose's first three rows (see above)
                        const size_t index = (vertex_shader.row_vector_transform ? row * 3 + column : column * 4 + row);
                        transform[index] = float(std::round(world_value * steps_per_unit) / steps_per_unit);
                     }
                  }
                  state->solved_constants = constants;
                  state->solved_vertex_shader = &vertex_shader;
                  state->solved_transform = transform;
               }
            }
         }
#if DEVELOPMENT
         state->stats.untransformed += untransformed;
#endif

         const auto same_rows = [&](UINT offset)
         { return std::memcmp(constants->data() + offset, state->camera->data() + offset, CAMERA_SIZE) == 0; };
         // Drawn with the frame's camera (a world view projection shader's can't be told)
         bool frame_camera = false;
         if (state->camera)
         {
            switch (vertex_shader.camera_type)
            {
            case CameraType::VIEW_PROJECTION:
               // The frame camera's rows are at its own row (see "ReadSceneDrawConstants"), the shader's own row for every other kind
               frame_camera = vertex_shader.frame_camera && std::memcmp(constants->data() + vertex_shader.camera_offset, state->camera->data() + frame_matrix_offset, vertex_shader.camera_size) == 0;
               break;
            case CameraType::WORLD_VIEW_PROJECTION:
               if constexpr (requires { Game::DrawnWithFrameCamera(*constants, vertex_shader, *state->camera); })
               {
                  frame_camera = Game::DrawnWithFrameCamera(*constants, vertex_shader, *state->camera);
               }
               else
               {
                  frame_camera = true;
               }
               break;
            case CameraType::VIEW_AND_PROJECTION:
               frame_camera = vertex_shader.frame_camera && same_rows(vertex_shader.camera_offset) && same_rows(vertex_shader.projection_offset);
               break;
            case CameraType::WORLD_VIEW_AND_PROJECTION:
               // Its world view is rebuilt from the frame camera's view: the frame camera has one, and the projection is its
               frame_camera = Game::frame_camera.type == CameraType::VIEW_AND_PROJECTION && vertex_shader.projection_offset == frame_projection_offset && same_rows(vertex_shader.projection_offset);
               break;
            }
         }
         if constexpr (requires { Game::pre_view_translation_row; })
         {
            constexpr UINT translation_row_offset = Game::pre_view_translation_row * 16;
            if (frame_camera && vertex_shader.reads_pre_view_translation && !state->pre_view_translation && constants->size() >= translation_row_offset + 3 * sizeof(float))
            {
               std::array<float, 3> translation{};
               std::memcpy(translation.data(), constants->data() + translation_row_offset, sizeof(translation));
               state->pre_view_translation = translation;
               if (state->previous_pre_view_translation)
               {
                  for (size_t i = 0; i < translation.size(); i++)
                  {
                     state->pre_view_translation_delta[i] = double((*state->previous_pre_view_translation)[i]) - translation[i];
                  }
                  UpdateReprojection<Game>(state);
               }
            }
            // A translated world draw's tie-break translation moves with the camera: matched in world space (the exact paths need equal
            // transforms), minus the frame's PreViewTranslation (until a draw reads it, last frame's moved by last frame's change),
            // snapped to a quarter unit: "float(world + PVT) - PVT" keeps a rounding of up to an ulp of the PVT, which differs between
            // frames. A transform that isn't a world matrix (UE3 decals' "DecalMatrix") gets a meaningless but harmless offset.
            if (frame_camera && vertex_shader.row_vector_transform && (state->pre_view_translation || state->previous_pre_view_translation))
            {
               for (size_t i = 0; i < 3; i++)
               {
                  const double view_translation = (state->pre_view_translation ? double((*state->pre_view_translation)[i]) : double((*state->previous_pre_view_translation)[i]) - state->pre_view_translation_delta[i]);
                  transform[9 + i] = float(std::round((double(transform[9 + i]) - view_translation) * 4.0) * 0.25);
               }
            }
         }

         // The same object at the same transform by its draw order or the exact index, else a linear search among the key's candidates
         const MotionVectorObject* match = nullptr;
         if (!untransformed)
         {
            match = state->objects.FindNearest(key, transform, [&](const auto& candidate)
               { return candidate.constants->size() == constants->size(); });
#if DEVELOPMENT
            // A match without an equal transform came from the nearest scan (its exact paths missed)
            state->stats.inexact_matches += match && match->transform != transform;
            if (!match)
            {
               if (state->objects.Previous().contains(key))
               {
                  state->stats.unmatched_candidates++;
               }
               else
               {
                  state->stats.unmatched_new_key++;
               }
            }
#endif
         }
         if (match && state->object_motion)
         {
            // Last frame's list outlives the draw (the previous objects only change at the next frame start)
            upload = &*match->constants;
            object_matched = true;
#if DEVELOPMENT
            state->stats.matched++;
#endif
         }
         else if (state->previous_camera && frame_camera)
         {
            // Not found, drawn with the frame's camera: its own constants with last frame's camera (camera motion only). A view
            // projection takes the previous one; a world view projection (a static object's) previous * inverse(current) * itself;
            // a view and a projection take the previous ones; a world view takes previous view * inverse(current view) * itself,
            // and the previous projection.
            state->camera_only_copy.assign(constants->begin(), constants->end());
            switch (vertex_shader.camera_type)
            {
            case CameraType::VIEW_PROJECTION:
               std::memcpy(state->camera_only_copy.data() + vertex_shader.camera_offset, state->previous_camera->data() + frame_matrix_offset, vertex_shader.camera_size);
               if constexpr (requires { Game::pre_view_translation_row; })
               {
                  // Its vertices are in this frame's translated world (world matrices, instanced view translations and the
                  // PreViewTranslation row as drawn): previous clip = (translated + previous PVT - PVT) * previous view projection, so
                  // the translation row gains the delta times the first three rows
                  static_assert(Game::frame_camera.type == CameraType::VIEW_PROJECTION && Game::frame_camera.row_vectors);
                  float* const view_projection = reinterpret_cast<float*>(state->camera_only_copy.data() + vertex_shader.camera_offset);
                  for (size_t column = 0; column < 4; column++)
                  {
                     double moved = view_projection[12 + column];
                     for (size_t row = 0; row < 3; row++)
                     {
                        moved += state->pre_view_translation_delta[row] * view_projection[row * 4 + column];
                     }
                     view_projection[12 + column] = float(moved);
                  }
               }
               break;
            case CameraType::WORLD_VIEW_PROJECTION:
            {
               // Row vectors: clip = position * matrix, so the previous clip is clip * transpose(reprojection)
               const Math::Matrix44D matrix = ReadMatrix(*constants, vertex_shader.camera_offset);
               WriteMatrix(&state->camera_only_copy, vertex_shader.camera_offset, (vertex_shader.camera_row_vectors ? matrix * state->reprojection.GetTransposed() : state->reprojection * matrix));
               break;
            }
            case CameraType::VIEW_AND_PROJECTION:
               std::memcpy(state->camera_only_copy.data() + vertex_shader.camera_offset, state->previous_camera->data() + vertex_shader.camera_offset, CAMERA_SIZE);
               std::memcpy(state->camera_only_copy.data() + vertex_shader.projection_offset, state->previous_camera->data() + vertex_shader.projection_offset, CAMERA_SIZE);
               break;
            case CameraType::WORLD_VIEW_AND_PROJECTION:
               if constexpr (Game::frame_camera.type == CameraType::VIEW_AND_PROJECTION)
               {
                  Math::Matrix44D current_view = ReadAffineMatrix(*state->camera, frame_matrix_offset);
                  current_view.Invert();
                  const Math::Matrix44D previous_view = ReadAffineMatrix(*state->previous_camera, frame_matrix_offset);
                  WriteMatrix(&state->camera_only_copy, vertex_shader.camera_offset, previous_view * current_view * ReadAffineMatrix(*constants, vertex_shader.camera_offset));
                  std::memcpy(state->camera_only_copy.data() + vertex_shader.projection_offset, state->previous_camera->data() + vertex_shader.projection_offset, CAMERA_SIZE);
               }
               break;
            }
            upload = &state->camera_only_copy;
#if DEVELOPMENT
            state->stats.camera_only++;
#endif
         }
#if DEVELOPMENT
         else
         {
            state->stats.other_camera++;
         }
#endif
         // The previous vertices (see "MotionVectorPatch::PreviousVertices"): such a draw (Mirror's Edge's paper scraps blown around) reads
         // the copy of last frame's vertices its matched object made, then copies its own over it after the draw. Alpha blended ones are
         // particles: reordered as they spawn and die, vertex i isn't last frame's.
         com_ptr<ID3D11Buffer> vertices;
         com_ptr<ID3D11ShaderResourceView> vertices_srv;
         uint32_t vertices_offset = UINT32_MAX;
         uint32_t vertices_stride = 0;
         if constexpr (vertex_stream)
         {
            // A CPU skinned model is drawn whole with one matrix (RE4): each strip reads last frame's vertices of the strip at its place
            // in the matched run ("SameRunPlace") and appends its own to this frame's stream. Candidates: transformed, off the identity
            // world (the stage's world space strips never change), alpha blended too (nearly every RE4 material blends).
            // ponytail: non-indexed draws only, an indexed draw's last vertex isn't known; add a vertex range when a streamed game needs it
            constexpr PatchedDraws::ObjectTransform row_vector_identity = {1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};
            constexpr PatchedDraws::ObjectTransform transposed_identity = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
            if (!untransformed && !draw_data.indexed && vertex_buffer && vertex_stride != 0 && transform != (vertex_shader.row_vector_transform ? row_vector_identity : transposed_identity))
            {
               ID3D11InputLayout* const input_layout = state->bound_states.InputLayout(native_device_context);
               if (const uint32_t inits = state->input_layout_inits.load(std::memory_order_relaxed); input_layout != state->last_input_layout || inits != state->last_input_layout_inits)
               {
                  state->last_input_position = {};
                  {
                     const std::shared_lock lock(state->mutex);
                     if (const auto it = state->input_positions.find(input_layout); it != state->input_positions.end())
                     {
                        state->last_input_position = it->second;
                     }
                  }
                  state->last_input_layout = input_layout;
                  state->last_input_layout_inits = inits;
               }
               // In vertex buffer 0 (the tracked one)
               const InputPosition position = state->last_input_position;
               if (position.components != 0 && position.slot == 0)
               {
#if DEVELOPMENT
                  state->stats.cpu_vertex_draws++;
                  state->stats.cpu_vertex_matched += match != nullptr;
#endif
                  if (!state->vertex_streams[0].buffer && state->vertex_stream_size != 0)
                  {
                     const CD3D11_BUFFER_DESC desc(state->vertex_stream_size, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
                     const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_BUFFEREX, DXGI_FORMAT_R32_TYPELESS, 0, state->vertex_stream_size / 4, 0, 0, D3D11_BUFFEREX_SRV_FLAG_RAW); // Flags: the 7th argument
                     const std::unique_lock lock(state->mutex);
                     for (State::VertexStream& stream : state->vertex_streams)
                     {
                        if (FAILED(native_device->CreateBuffer(&desc, nullptr, &stream.buffer)) || FAILED(native_device->CreateShaderResourceView(stream.buffer.get(), &srv_desc, &stream.srv)))
                        {
                           state->vertex_streams = {};
                           state->vertex_stream_size = 0; // Tried again at the next frame (see "BeginFrame")
                           break;
                        }
                     }
                     state->previous_vertex_stream_valid = false;
                  }
                  if (match && state->object_motion && state->stream_previous_vertices)
                  {
                     const MotionVectorObject* const partner = (state->previous_vertex_stream_valid ? state->objects.SameRunPlace(key, match, state->objects.NextRunPlace(key, transform)) : nullptr);
                     if (partner && partner->vertices_offset != UINT32_MAX && partner->vertices_stride == vertex_stride)
                     {
                        const uint64_t variant_key = uint64_t(uint32_t(original_shader_hashes.vertex_shaders[0])) | uint64_t(vertex_stride) << 32 | uint64_t(position.offset) << 44 | uint64_t(position.components) << 56;
                        if (variant_key != state->stream_variant_key || !state->stream_variant)
                        {
                           const MotionVectorPatch::PreviousVertices vertex_layout = {.slot = Game::previous_vertices_slot, .stride = vertex_stride, .offset = position.offset, .components = position.components, .per_draw_base = true};
                           state->stream_variant = &GetPatchedShader<Game, ID3D11VertexShader>(state, native_device, device_data, original_shader_hashes.vertex_shaders[0], cmd_list_data.pipeline_state_original_vertex_shader,
                              PixelShaderPatch::MOTION_VECTORS, &vertex_layout);
                           state->stream_variant_key = variant_key;
                        }
                        if (state->stream_variant->shader)
                        {
                           draw_vertex_shader = state->stream_variant;
                           stream_base = partner->vertices_offset;
                           // Left bound: no game shader reads the slot, and only this frame's stream is copied into
                           if (ID3D11ShaderResourceView* const previous_stream = state->vertex_streams[state->vertex_stream_index ^ 1].srv.get(); previous_stream != state->bound_vertex_stream_srv)
                           {
                              native_device_context->VSSetShaderResources(Game::previous_vertices_slot, 1, &previous_stream);
                              state->bound_vertex_stream_srv = previous_stream;
                           }
#if DEVELOPMENT
                           state->stats.previous_vertices++;
#endif
                        }
                     }
#if DEVELOPMENT
                     else
                     {
                        state->stats.run_place_misses++;
                     }
#endif
                  }
                  // Every candidate appends (next frame's match reads it), at a 4 byte aligned offset (a raw view's address)
                  const UINT size = draw_data.vertex_count * vertex_stride;
                  const UINT source_start = vertex_offset + draw_data.first_vertex * vertex_stride;
                  const UINT destination = (state->vertex_stream_used + 3u) & ~3u;
                  state->vertex_stream_used = destination + size;
#if DEVELOPMENT
                  state->stats.vertex_stream_bytes = state->vertex_stream_used;
#endif
                  if (state->vertex_streams[0].buffer && state->vertex_stream_used <= state->vertex_stream_size)
                  {
                     auto& copies = state->pending_vertex_copies;
                     if (!copies.empty() && copies.back().source == vertex_buffer && copies.back().box.right == source_start && copies.back().destination + (copies.back().box.right - copies.back().box.left) == destination)
                     {
                        copies.back().box.right += size;
                     }
                     else
                     {
                        copies.push_back({.source = vertex_buffer, .box = {source_start, 0, 0, source_start + size, 1, 1}, .destination = destination});
                        if (std::ranges::find(state->vertex_copy_sources, vertex_buffer) == state->vertex_copy_sources.end())
                        {
                           state->vertex_copy_sources.push_back(vertex_buffer);
                        }
                     }
                     if (!state->vertex_copy_batch)
                     {
                        FlushVertexCopies(state, native_device_context);
                     }
                     vertices_offset = destination;
                     vertices_stride = vertex_stride;
                  }
#if DEVELOPMENT
                  else
                  {
                     state->stats.vertex_stream_full++;
                  }
#endif
               }
#if DEVELOPMENT
               else
               {
                  state->stats.no_input_position++;
               }
#endif
            }
         }
         else if constexpr (requires { Game::previous_vertices_slot; })
         {
            InputPosition position = {};
            if (com_ptr<ID3D11InputLayout> input_layout; cpu_vertices && !untransformed && (native_device_context->IAGetInputLayout(&input_layout), input_layout))
            {
               const std::shared_lock lock(state->mutex);
               if (const auto it = state->input_positions.find(input_layout.get()); it != state->input_positions.end())
               {
                  position = it->second;
               }
#if DEVELOPMENT
               else
               {
                  state->stats.no_input_position++;
               }
#endif
            }
            UINT stride = 0, buffer_offset = 0;
            com_ptr<ID3D11Buffer> source;
            if (position.components != 0)
            {
               native_device_context->IAGetVertexBuffers(position.slot, 1, &source, &stride, &buffer_offset);
            }
            // The positions in the written buffer (the one the key left out)
            D3D11_BUFFER_DESC source_desc = {};
#if DEVELOPMENT
            state->stats.cpu_vertex_draws += cpu_vertices;
            state->stats.cpu_vertex_matched += cpu_vertices && match;
#endif
            if (source && source.get() == vertex_buffer)
            {
               source->GetDesc(&source_desc);
            }
            // SV_VertexID leaves out the base vertex (and a non indexed draw's first vertex): the copy starts there
            const int64_t first_vertex = (draw_data.indexed ? int64_t(draw_data.vertex_offset) : int64_t(draw_data.first_vertex));
            const uint64_t start = uint64_t(buffer_offset) + uint64_t((std::max)(first_vertex, int64_t(0))) * stride;
            if (source_desc.ByteWidth != 0 && stride != 0 && first_vertex >= 0 && start < source_desc.ByteWidth)
            {
               uint64_t size = source_desc.ByteWidth - start;
               if (!draw_data.indexed)
               {
                  size = (std::min)(size, uint64_t(draw_data.vertex_count) * stride);
               }
#if DEVELOPMENT
               state->stats.vertex_copies_clipped += size > PREVIOUS_VERTICES_MAX_BYTES;
#endif
               // Whole 32 bit words (a raw view's elements)
               const UINT copy_size = UINT((std::min)(size, uint64_t(PREVIOUS_VERTICES_MAX_BYTES))) & ~3u;
               // Last frame's copy, taken over when it's of the same size (the same draw)
               if (match && state->object_motion && match->vertices)
               {
                  D3D11_BUFFER_DESC desc;
                  match->vertices->GetDesc(&desc);
                  if (desc.ByteWidth == copy_size)
                  {
                     vertices = std::move(match->vertices);
                     vertices_srv = std::move(match->vertices_srv);
                     const MotionVectorPatch::PreviousVertices vertex_layout = {.slot = Game::previous_vertices_slot, .stride = stride, .offset = position.offset, .components = position.components};
                     if (const auto& variant = GetPatchedShader<Game, ID3D11VertexShader>(state, native_device, device_data, original_shader_hashes.vertex_shaders[0], cmd_list_data.pipeline_state_original_vertex_shader,
                            PixelShaderPatch::MOTION_VECTORS, &vertex_layout);
                        variant.shader)
                     {
                        draw_vertex_shader = &variant;
                        previous_vertices_srv = vertices_srv.get();
#if DEVELOPMENT
                        state->stats.previous_vertices++;
#endif
                     }
                  }
               }
               // Only for a draw that was there last frame too: a ring buffer's draws (another offset every frame) never match, nor
               // would their copies
               if (!vertices && copy_size != 0 && match)
               {
                  const CD3D11_BUFFER_DESC desc(copy_size, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
                  const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_BUFFEREX, DXGI_FORMAT_R32_TYPELESS, 0, copy_size / 4, 0, 0, D3D11_BUFFEREX_SRV_FLAG_RAW); // Flags: the 7th argument
                  if (SUCCEEDED(native_device->CreateBuffer(&desc, nullptr, &vertices)) && FAILED(native_device->CreateShaderResourceView(vertices.get(), &srv_desc, &vertices_srv)))
                  {
                     vertices.reset();
                  }
               }
               if (vertices_srv)
               {
                  vertex_copy_source = source;
                  vertex_copy_destination = vertices.get();
                  vertex_copy_box = {UINT(start), 0, 0, UINT(start) + copy_size, 1, 1};
               }
            }
         }
         // Kept as drawn for the next frame
         // Untransformed draws are never looked up
         state->objects.Push(key, {.transform = transform, .constants = std::move(constants), .vertices = std::move(vertices), .vertices_srv = std::move(vertices_srv), .vertices_offset = vertices_offset, .vertices_stride = vertices_stride}, !untransformed);
      }
#if DEVELOPMENT
      else
      {
         state->stats.uncopied++;
      }
#endif
      // An alpha blended draw blends its motion vector with what's under it: texels no opaque motion vector draw wrote still hold the
      // fill's marker (65504), which the blend would turn into a huge motion. The game's fill gives them their camera motion first.
      if constexpr (requires { Game::FillMarkersBeforeBlend(native_device, native_device_context, device_data); })
      {
         if (blended && state->fill_pending && !std::exchange(state->markers_filled, true))
         {
            DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
            DrawStateStack<DrawStateStackType::Compute> compute_state;
            graphics_state.Cache(native_device_context, device_data.uav_max_count);
            compute_state.Cache(native_device_context, device_data.uav_max_count);
            Game::FillMarkersBeforeBlend(native_device, native_device_context, device_data);
            compute_state.Restore(native_device_context);
            graphics_state.Restore(native_device_context);
            // Restored without the ring's offsets
            state->bound_states.previous_bound = false;
         }
      }
      // A matched object's constants are last frame's copy, unchanged and alive until the next frame: still bound when the last draw
      // bound the same (the draws sharing an upload). Other uploads are rewritten in place ("camera_only_copy"). A stream draw uploads
      // its own jitter buffer too, with its base, in the same Map.
      const bool previous_still_bound = stream_base == UINT32_MAX && object_matched && state->bound_states.previous_bound && upload == state->bound_previous_upload && draw_vertex_shader->read_size == state->bound_previous_read_size;
      if (!previous_still_bound)
      {
         if (stream_base != UINT32_MAX)
         {
            const uint32_t base_jitter[4] = {std::bit_cast<uint32_t>(state->jitter_ndc[0]), std::bit_cast<uint32_t>(state->jitter_ndc[1]), stream_base, 0};
            std::memcpy(state->stream_base_upload.data(), base_jitter, sizeof(base_jitter));
            constexpr std::pair<uint32_t, uint32_t> slots[] = {Dg::previous_slots[0], {jitter_slot, jitter_slot}};
            const std::vector<uint8_t>* const uploads[] = {upload, &state->stream_base_upload};
            ID3D11Buffer* const current[] = {scene_constants.buffer, state->jitter_buffer.get()};
            const UINT read_sizes[] = {draw_vertex_shader->read_size, UINT(sizeof(base_jitter))};
            state->previous_constants.Bind(native_device, native_device_context, slots, uploads, current, Game::log_tag, read_sizes);
         }
         else
         {
            ID3D11Buffer* const previous_current[] = {scene_constants.buffer};
            state->previous_constants.Bind(native_device, native_device_context, Dg::previous_slots, {&upload, 1}, previous_current, Game::log_tag, {&draw_vertex_shader->read_size, 1});
         }
         state->bound_states.previous_bound = object_matched;
         state->bound_previous_upload = upload;
         state->bound_previous_read_size = draw_vertex_shader->read_size;
      }
      if (stream_base != UINT32_MAX)
      {
         state->bound_states.jitter_bound = false; // The next draw binds the shared jitter buffer again
      }
      else
      {
         BindJitter(native_device_context, state);
      }
      // Left bound after the draw (set directly, bypassing Core's state tracking): the game's next draws either bind their own targets
      // and shaders, or are motion vector draws too. The game's pixel shaders write its own targets only, so the motion vector target
      // keeps its contents; a mask target left by an earlier draw goes (its max blend would take an undefined value).
      if (rtvs[target_slot] != state->rtv || rtvs[reactive_slot] != nullptr)
      {
         ID3D11RenderTargetView* targets[target_slot + 1] = {};
         std::copy_n(rtvs, game_targets, targets);
         targets[target_slot] = state->rtv.get();
         state->bound_states.SetRenderTargets(native_device_context, target_slot + 1, targets, dsv);
      }
      // An unmatched alpha blended draw (particles: their vertices are rewritten every frame, so no draw key repeats) has the camera
      // motion only, not its own: it also writes the reactive mask, as its motion vectors are wrong (AMD's FSR manual). Matched ones
      // (hair) move right and stay unmasked.
      ID3D11RenderTargetView* mask_targets[reactive_slot + 1] = {};
      if constexpr (requires { Game::blended_mask_patch; Game::MaskUnmatchedBlended(device_data); })
      {
         if (blended && !object_matched && state->reactive_target_rtv && Game::MaskUnmatchedBlended(device_data) &&
             !DepthWritingBlendUnmasked<Game>(state, native_device_context))
         {
            if (ID3D11PixelShader* const mask_shader = GetPatchedShader<Game, ID3D11PixelShader>(state, native_device, device_data, original_shader_hashes.pixel_shaders[0], cmd_list_data.pipeline_state_original_pixel_shader, Game::blended_mask_patch).shader.get())
            {
               pixel_shader = mask_shader;
               std::copy_n(rtvs, game_targets, mask_targets);
               mask_targets[target_slot] = state->rtv.get();
               mask_targets[reactive_slot] = state->reactive_target_rtv.get();
               state->bound_states.SetRenderTargets(native_device_context, reactive_slot + 1, mask_targets, dsv);
            }
         }
      }
      state->bound_states.BindPatchedShader(native_device_context, draw_vertex_shader->shader.get(), &state->bound_vertex_shader, cmd_list_data.native_state_changes);
      state->bound_states.BindPatchedShader(native_device_context, pixel_shader, &state->bound_pixel_shader, cmd_list_data.native_state_changes);
      if constexpr (requires { Game::previous_vertices_slot; })
      {
         if (previous_vertices_srv)
         {
            native_device_context->VSSetShaderResources(Game::previous_vertices_slot, 1, &previous_vertices_srv);
         }
      }

      draw();
      if constexpr (requires { Game::previous_vertices_slot; })
      {
         // Unbound before it's overwritten with this frame's vertices
         if (previous_vertices_srv)
         {
            ID3D11ShaderResourceView* const no_view = nullptr;
            native_device_context->VSSetShaderResources(Game::previous_vertices_slot, 1, &no_view);
         }
         if (vertex_copy_destination)
         {
            native_device_context->CopySubresourceRegion(vertex_copy_destination, 0, 0, 0, 0, vertex_copy_source.get(), 0, &vertex_copy_box);
#if DEVELOPMENT
            state->stats.vertex_copies++;
#endif
         }
      }
      if (mask_targets[reactive_slot])
      {
         // No mask bound for the next draws, which don't write it
         state->bound_states.SetRenderTargets(native_device_context, target_slot + 1, mask_targets, dsv);
      }
#if DEVELOPMENT
      state->stats.motion_vector_draws++;
      state->stats.reactive_draws += mask_targets[reactive_slot] != nullptr;
#endif
      return true;
   }
   template <typename Game>
   bool DrawWithMotionVectors(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data,
      const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      ToRawTargets(rtvs, targets);
      return DrawWithMotionVectors<Game>(state, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw, targets, dsv);
   }

   // Jitter for the scene's mesh draws without motion vectors (patched vertex shader, game pixel shader): the depth prepass, lights,
   // shadow projections, decals, translucents. Every draw depth tested against the scene takes the same jitter, or jittered and
   // unjittered depths of the same surface fail each other's test. False if it can't (the draw runs untouched).
   template <typename Game>
   bool DrawWithJitter(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data,
      const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, ID3D11RenderTargetView* const (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      if (!state->scene_open || state->jitter == std::array<float, 2>{} || !state->jitter_buffer)
         return false;
      // Meshes only (full screen passes have no vertex buffer or no depth test), into the scene depth (not shadows)
      if (!dsv)
         return false;
      if (dsv != state->jitter_dsv)
      {
         com_ptr<ID3D11Resource> depth;
         dsv->GetResource(&depth);
         state->jitter_dsv = dsv;
         state->jitter_dsv_scene = depth == state->depth;
      }
      if (!state->jitter_dsv_scene || !state->bound_states.DepthTested(native_device_context))
         return false;
      const ID3D11Buffer* const vertex_buffer = state->bound_states.VertexBuffer(native_device_context);
      if (!vertex_buffer)
         return false;
      const auto& vertex_shader = GetPatchedVertexShader<Game>(state, native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
      if (!vertex_shader.shader)
         return false;
      if (vertex_shader.camera_offset != 0)
      {
         // Takes the frame's camera from the prepass' draws, which come through here
         ReadSceneDrawConstants<Game>(native_device_context, state, vertex_shader);
      }

      // An alpha blended draw into the scene writes its mask, reactive or transparency & composition (its pixel shader patched, the mask
      // target added past the motion vector one)
      ID3D11PixelShader* reactive_shader = nullptr;
      constexpr bool second_scene_reactive = []
      {
         if constexpr (requires { Game::second_scene_reactive; })
            return Game::second_scene_reactive;
         else
            return false;
      }();
      if (Game::ReactiveMaskUsed(device_data) && state->reactive_target_rtv && rtvs[0] && (rtvs[0] == state->scene_rtv || (second_scene_reactive && rtvs[0] == state->second_scene_rtv)))
      {
         ClassifyBoundBlend(native_device_context, state);
         PixelShaderPatch mask_patch = PixelShaderPatch::COUNT; // None
         if (state->reactive_blend != ReactiveBlend::NONE && !DepthWritingBlendUnmasked<Game>(state, native_device_context))
         {
            mask_patch = (state->reactive_blend == ReactiveBlend::ADDITIVE ? PixelShaderPatch::MASK_ADDITIVE : PixelShaderPatch::MASK_ALPHA);
         }
         if constexpr (requires { Game::additive_one_mask_patch; })
         {
            // Without a stencil test: UE3's additive light passes test it (its light channels), its translucents don't
            if (state->additive_one && !state->bound_states.StencilTested(native_device_context))
            {
               mask_patch = Game::additive_one_mask_patch;
            }
         }
         if (mask_patch != PixelShaderPatch::COUNT)
         {
            reactive_shader = GetPatchedShader<Game, ID3D11PixelShader>(state, native_device, device_data, original_shader_hashes.pixel_shaders[0], cmd_list_data.pipeline_state_original_pixel_shader, mask_patch).shader.get();
         }
      }

      // The patched vertex shader and the jitter stay bound after the draw (see "DrawWithMotionVectors"), with the game's pixel shader
      // (a motion vector draw's is put back) or its mask version, and the mask target
      state->bound_states.BindPatchedShader(native_device_context, vertex_shader.shader.get(), &state->bound_vertex_shader, cmd_list_data.native_state_changes);
      BindJitter(native_device_context, state);
      // A mask target left by an earlier draw goes when this one doesn't write it
      if (ID3D11RenderTargetView* const mask_rtv = (reactive_shader ? state->reactive_target_rtv.get() : nullptr); rtvs[reactive_slot] != mask_rtv)
      {
         ID3D11RenderTargetView* targets[reactive_slot + 1] = {};
         std::copy_n(rtvs, reactive_slot, targets);
         targets[reactive_slot] = mask_rtv;
         state->bound_states.SetRenderTargets(native_device_context, reactive_slot + 1, targets, dsv);
      }
      if (reactive_shader)
      {
         state->bound_states.BindPatchedShader(native_device_context, reactive_shader, &state->bound_pixel_shader, cmd_list_data.native_state_changes);
#if DEVELOPMENT
         state->stats.reactive_draws++;
#endif
      }
      else
      {
         state->bound_states.RestoreGameShader(native_device_context, &state->bound_pixel_shader, cmd_list_data.native_state_changes);
      }
      draw();
#if DEVELOPMENT
      state->stats.jitter_draws++;
#endif
      return true;
   }
   template <typename Game>
   bool DrawWithJitter(State* state, ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data,
      const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      ToRawTargets(rtvs, targets);
      return DrawWithJitter<Game>(state, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw, targets, dsv);
   }

#if DEVELOPMENT
   // The last complete frame's counts for the MCP ("luma_dev_values"), as "<prefix>draws", "<prefix>rejected.<reason>" and so on, and
   // the patched shader caches ("luma_mv_patches")
   inline void RegisterDevValues(State& state, const void* owner, const std::string& prefix = "mv.")
   {
      Mcp::RegisterMotionVectorPatches(owner, [&state]
         {
            static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MOTION_VECTORS", "MASK_ALPHA", "MASK_ADDITIVE", "BLENDED", "GAME_0", "GAME_1", "GAME_2", "GAME_3"};
            // The cache key's upper 32 bits (see "GetPatchedShader"): a vertex shader's previous vertices layout, a pixel shader's
            // replacement version
            const auto variant = [](uint64_t key, bool vertex)
            {
               const uint32_t upper = uint32_t(key >> 32);
               if (upper == 0)
                  return std::string();
               if (vertex)
                  return std::format("previous vertices stride={} offset={} components={}{}", (upper >> 1) & 0xFFF, (upper >> 13) & 0xFFF, ((upper >> 25) & 1) ? 4 : 3, ((upper >> 26) & 1) ? " per_draw_base" : "");
               return std::format("replacement 0x{:08X}", upper);
            };
            std::vector<Mcp::MotionVectorPatchRecord> records;
            const std::shared_lock lock(state.mutex);
            for (const auto& [key, patched] : state.vertex_shaders)
            {
               records.push_back({.hash = uint32_t(key), .variant = variant(key, true), .patch = "VS", .patched = patched.shader != nullptr, .refusal = patched.refusal, .camera_offset = patched.camera_offset});
            }
            for (size_t patch = 0; patch < size_t(PixelShaderPatch::COUNT); patch++)
            {
               for (const auto& [key, patched] : state.patched_pixel_shaders[patch])
               {
                  records.push_back({.hash = uint32_t(key), .variant = variant(key, false), .patch = patch_names[patch], .patched = patched.shader != nullptr, .refusal = patched.refusal});
               }
            }
            return records; });
      const MotionVectorStats& stats = state.last_stats;
      const std::pair<const char*, const uint32_t*> counters[] = {{"draws", &stats.motion_vector_draws}, {"jitter_draws", &stats.jitter_draws}, {"reactive_draws", &stats.reactive_draws}, {"matched", &stats.matched},
         {"camera_only", &stats.camera_only}, {"other_camera", &stats.other_camera}, {"uncopied", &stats.uncopied}, {"maps", &stats.maps}, {"updates", &stats.updates},
         {"other_maps", &stats.other_maps}, {"sr_draws", &stats.sr_draws}, {"tiebreak_collisions", &stats.tiebreak_collisions}, {"untransformed", &stats.untransformed},
         {"bound_state_mismatches", &stats.bound_state_mismatches}, {"constants_pool", &stats.constants_pool}, {"prepass_drawn", &stats.prepass_drawn}, {"previous_vertices", &stats.previous_vertices},
         {"vertex_copies", &stats.vertex_copies}, {"vertex_copies_clipped", &stats.vertex_copies_clipped}, {"vertex_writes", &stats.vertex_writes},
         {"no_input_position", &stats.no_input_position}, {"cpu_vertex_draws", &stats.cpu_vertex_draws}, {"vertex_stream_bytes", &stats.vertex_stream_bytes},
         {"vertex_stream_full", &stats.vertex_stream_full}, {"vertex_runs_lost", &stats.vertex_runs_lost}, {"vertex_source_discards", &stats.vertex_source_discards}, {"run_place_misses", &stats.run_place_misses},
         {"cpu_vertex_matched", &stats.cpu_vertex_matched}, {"unmatched_new_key", &stats.unmatched_new_key}, {"unmatched_candidates", &stats.unmatched_candidates}, {"inexact_matches", &stats.inexact_matches}, {"view_restarts", &stats.view_restarts}, {"ended_by_hash", &stats.ended_by}};
      for (const auto& [name, value] : counters)
      {
         Mcp::RegisterCounter(prefix + name, value, owner);
      }
      for (size_t i = 0; i < std::size(MOTION_VECTOR_REJECT_NAMES); i++)
      {
         Mcp::RegisterCounter(prefix + "rejected." + MOTION_VECTOR_REJECT_NAMES[i], &stats.rejected[i], owner);
      }
   }
#endif
#endif // SCENE_MOTION_VECTORS_CONFIG_ONLY
} // namespace SceneMotionVectors
