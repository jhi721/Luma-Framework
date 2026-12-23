#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "Common/Math.hpp"
#include "Effects/MotionVectors/D3D11/D3D11PatchedDraws.hpp"
#include "Effects/MotionVectors/MotionVectorPatch.hpp"
#include "Effects/MotionVectors/MotionVectors.hpp"
#include "Game/Game.hpp"

namespace Luma {
namespace Shaders {
struct CompiledShader;
}

// The state machine around the patched draws: the CPU copies of the per-draw constants, the patched shader caches, the draw key and
// previous frame match, the camera-only fallback, the motion vector and reactive mask targets, the jitter. A game decides when its
// scene opens and ends:
//   Init: AddEvents(events, d3d11_events, CONFIG), then Game::SetEvents for both
//   on_present: EndFrame(state, whether an upscaler or TAA runs)
//   on_draw_or_dispatch, while `active`: BeginFrame at the scene's first mesh draw, DrawScene for each scene draw, RestoreGameShaders
//   for the other draws; at the first post process pass EnsureReactiveMasks, the game's fill (Includes/Effects/MotionVectorFill.hlsl)
//   and the upscaler
// A game with its own motion vectors that only lacks FSR's masks sets Config::masks_only instead:
//   on_present: EndFrame(state, whether the upscaler reads the masks)
//   on_draw_or_dispatch: OpenMaskScene before the scene's blended draws, DrawMasks for each draw, `scene_open` false and `scene_done`
//   true at the upscaler, then PrepareMasks and the game's own conversion of `reactive_target` into `reactive` and `transparency`
// The immediate context only: a deferred context's draws and uploads aren't followed.
namespace Effects {
namespace MotionVectors {
namespace D3D11 {
using ConstantsCopy = ObjectConstants::Copy;

struct PatchedVertexShader;

// What a game declares, fixed for the process: it must outlive Luma (a static constexpr). Null functions are absent features.
struct Config
{
   // `previous_slots` must hold one pair, `object_slot`'s. Buffers bound at it with an offset (*SetConstantBuffers1) aren't supported.
   Patch::Layout layout;
   // FSR's masks, written by the scene's alpha blended draws. UINT32_MAX: past the motion vector target.
   uint32_t reactive_slot = UINT32_MAX;
   // The game's own targets of a scene draw (slots below it, at most the motion vector target's), kept bound with the added ones (a
   // depth of field CoC at o1)
   uint32_t game_target_count = 1;
   std::span<const Camera> cameras; // Ordered: the first one a vertex shader reads wins
   std::span<const TieBreakRow> tie_break_rows; // Ordered likewise
   Camera frame_camera; // ViewProjection or ViewAndProjection

   // The scene's color target. The upscaler reads the scene, so check for a shader resource view too. Filter by the resource, not
   // the view (dgVoodoo binds single slice array views).
   bool (*accept_scene_color)(const D3D11_RENDER_TARGET_VIEW_DESC& view, const D3D11_TEXTURE2D_DESC& texture) = nullptr;
   bool (*reactive_mask_used)(const DeviceData& device_data) = nullptr; // The upscaler reads the reactive masks
   // The fill can run this frame (its depth and shader exist): the target is cleared to its marker, else to zero motion
   bool (*can_fill)(const DeviceData& device_data) = nullptr;

   // Refuse pixel shaders with other outputs than targets (depth writers such as dgVoodoo's depth restores), for the motion vector
   // patch and for the mask ones
   bool targets_only = false;
   bool mask_targets_only = true;
   // The game's own patches (PixelPatch::Game0 on), through GetPatchedPixelShader
   std::vector<uint8_t> (*patch_pixel_shader)(PixelPatch patch, const uint8_t* code, size_t code_size, std::string* error) = nullptr;
   // These pixel shaders are patched from their replacement file (once it compiled), not from the game's code
   bool (*patches_replacement)(uint32_t pixel_shader_hash) = nullptr;
   // Alpha blended draws with it keep the motion vectors of what's behind them
   bool (*is_excluded_pixel_shader)(uint32_t pixel_shader_hash) = nullptr;
   // Gives the texels no draw wrote yet their camera motion, before the frame's first alpha blended motion vector draw, which would
   // blend with the fill's marker. Graphics and compute state are saved around it; it unbinds the targets it writes through a UAV.
   void (*fill_markers_before_blend)(ID3D11DeviceContext* context, DeviceData& device_data) = nullptr;
   // A draw's constants can be the frame's camera (else the next draw of its kind is asked)
   bool (*accept_frame_camera)(const std::vector<uint8_t>& constants) = nullptr;
   // The unmatched alpha blended draws write the reactive masks too (their own motion is unknown)
   bool (*mask_unmatched_blended)(const DeviceData& device_data) = nullptr;
   // The reactive mask of the ONE / ONE draws without a stencil test (UE3 2009's BLEND_Additive translucents, not its stencil tested
   // light passes)
   bool additive_one_mask = false;
   // The blended draws that write depth write no reactive mask (engines drawing their opaque materials and additive light passes
   // blended, with depth writes)
   bool unmasked_depth_writes = false;

   // A second color target `accept_scene_color` passes (the first one accepted stays `scene_color`), with the same scene depth
   bool second_scene_color = false;
   // Another target with the scene depth replaces it (Resident Evil 0's pass between the prepass and the scene color), else it's
   // refused
   bool latest_second_scene_color = false;
   // The alpha blended draws into it write the reactive masks too
   bool second_scene_reactive = false;

   // A free vertex shader resource slot: the opaque draws from dynamic vertex buffers move by their previous vertices too (see
   // Patch::PreviousVertices). UINT32_MAX: off.
   uint32_t previous_vertices_slot = UINT32_MAX;
   // Every draw streams its vertices into shared dynamic buffers, at other offsets each frame (a GX port): the draw key leaves out
   // the buffers, their offsets and the first vertex and index, so the tie-break transform alone tells apart the objects sharing
   // shaders and counts. A WorldViewProjection draw whose tie-break is its product takes the product's world part (snapped) instead,
   // from the frame camera (a 4x4 ViewProjection), so it holds still while the camera moves.
   bool streamed_vertices = false;
   // A vertex shader's camera and tie-break transform (row 0: none) from its bytecode, for engines whose compiler places them per
   // shader (UE3 2007's D3D9 parameters). Asked before `cameras` and `tie_break_rows`, which decide when it's false. Its camera is of
   // the frame camera's kind when it matches `frame_camera`'s type, `row_vectors` and `camera_rows` (ViewProjection only), at any
   // row: the frame camera then keeps it at `frame_camera.row`.
   bool (*find_shader_matrices)(const uint8_t* code, size_t code_size, Camera* camera, TieBreakRow* tie_break) = nullptr;
   // UE3 2011's translated world: the row of "PreViewTranslation" (absolute, outside the frame camera's `camera_rows`), for a row
   // vector ViewProjection frame camera. Its view projection and world matrices leave out the camera's translation, which the
   // shaders reading this row add themselves, so the camera-only draws and the fill also move by the translation's change.
   uint32_t pre_view_translation_row = Patch::Layout::NO_ROW;
   // A WorldViewProjection draw's product has the frame camera in it (else every one is taken as such): the camera-only fallback
   // skips the others (a sky with its own projection). Asked for a ViewProjection draw too, in place of the exact comparison (a game
   // whose draws of one view round differently).
   bool (*drawn_with_frame_camera)(const std::vector<uint8_t>& constants, const PatchedVertexShader& shader, const std::vector<uint8_t>& frame_camera) = nullptr;

   // A draw with another camera than the frame's (or before the frame has one) writes no motion vectors, only jitter: for games drawing
   // other views into the scene. Else it writes zero motion.
   bool frame_camera_only = false;
   // The scene's jittered draws may have no vertex buffer (vertex shaders reading their vertices from resources). Full screen passes
   // must then not test the scene depth.
   bool jitter_without_vertex_buffer = false;
   // The vertex shaders read resources: the second run gets the current ones (`layout`'s t0 to t<resource_slots - 1>, 16 at most) at
   // `previous_resources_slot`. Without it a shader's second run reads zeros there.
   bool previous_resources = false;
   // With it: the resource slot of a per-draw structured buffer the CPU rewrites whole (a skinning palette). An object with one only
   // matches one with one, and its second run reads last frame's. UINT32_MAX: none.
   uint32_t palette_slot = UINT32_MAX;
   // Replaces the module's choice of the mask a draw without motion vectors writes into the scene color, by its first target's blend:
   // one of the Mask patches (or the game's), Count for none
   PixelPatch (*get_mask_patch)(const D3D11_RENDER_TARGET_BLEND_DESC& blend, uint32_t pixel_shader_hash, bool writes_depth) = nullptr;

   // Only the masks of the blended draws (see OpenMaskScene), for a game with its own motion vectors: no motion vector target, jitter or
   // vertex shader patches, and no hooks for the constants, maps and vertex buffers. Reads `reactive_slot` (required: past the game's
   // targets), `mask_targets_only`, `patches_replacement` and `repair_per_target_blend` alone.
   bool masks_only = false;

   // See BlendStateOptions: dgVoodoo's impossible per-target blends
   bool repair_per_target_blend = false;

   constexpr uint32_t GetReactiveSlot() const { return reactive_slot != UINT32_MAX ? reactive_slot : layout.target_slot + 1; }
};

// The rows of a matrix product, in double (absolute world translations)
struct Matrix44D
{
   std::array<double, 16> m = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0};

   Matrix44D GetTransposed() const;
   // Not finite when singular
   Matrix44D GetInverted() const;
   friend Matrix44D operator*(const Matrix44D& a, const Matrix44D& b);
};

// The version of a shader's code a patched one was made from: a variant's (a recipe's or the game's bytecode patch, a replacement
// file), null for the game's
using PatchSource = std::shared_ptr<const Shaders::CompiledShader>;

// A game shader's patched version (null if refused), patched on first use and again when its source changes
struct PatchedPixelShader
{
   ComPtr<ID3D11PixelShader> shader;
   PatchSource source;
   uint64_t generation = 0; // Shaders::Variants::GetAnyGeneration when the source was last looked up
   bool from_file = false; // `source` is a replacement file's, whose requests the draw needs bound
   std::string refusal; // Why `shader` is null
};

struct PatchedVertexShader
{
   ComPtr<ID3D11VertexShader> shader;
   PatchSource source;
   uint64_t generation = 0;
   std::string refusal;
   bool reads_resources = false;
   UINT read_size = 0; // The bytes of the per-draw constants it reads: the previous frame's copy uploads only those
   bool has_camera = false; // Else no motion vectors
   // The byte offsets of its matrices and of its tie-break transform (0 for none)
   UINT camera_offset = 0;
   UINT projection_offset = 0; // The second matrix of the two matrix kinds
   UINT camera_end = 0; // The bytes of the constants the camera needs
   UINT camera_size = 4 * 16; // A ViewProjection camera's bytes (Camera::camera_rows)
   UINT translation_offset = 0;
   bool row_vector_transform = false; // Its tie-break's `row_vectors`
   CameraType camera_type = CameraType::ViewProjection;
   bool camera_row_vectors = false;
   bool frame_camera = false; // Of the game's `frame_camera` kind
   bool reads_pre_view_translation = false; // Of the frame camera's kind, reading Config::pre_view_translation_row
};

// A motion vector draw as the next frame finds it, by its draw key (shaders, buffers, arguments)
struct SceneObject
{
   ObjectTransform transform = {};
   ConstantsCopy constants;
   ConstantsCopy palette; // Config::palette_slot's, null without one
   // A dynamic vertex buffer's vertices as drawn, from the draw's first vertex (raw view): taken over by the draw matching the object
   // a frame later, which reads them and copies its own over them (mutable: matches are found in last frame's const list)
   mutable ComPtr<ID3D11Buffer> vertices;
   mutable ComPtr<ID3D11ShaderResourceView> vertices_srv;
   uint32_t run_place = 0; // See FrameObjects::SameRunPlace
   // Config::streamed_vertices instead: where its frame's vertex stream holds its vertices, from its first vertex (bytes, UINT32_MAX:
   // none), and their stride
   uint32_t vertices_offset = UINT32_MAX;
   uint32_t vertices_stride = 0;
};

// What the game last bound at a constant buffer slot the module takes over
struct GameConstantBuffer
{
   ComPtr<ID3D11Buffer> buffer;
   std::optional<std::array<UINT, 2>> range; // The first constant and their count (*SetConstantBuffers1)
};

// An input layout's POSITION (semantic index 0) of 3 or 4 floats, for the previous vertices
struct InputPosition
{
   UINT slot = 0;
   UINT offset = 0;
   UINT components = 0; // 0: none
};

// A draw's blend for the reactive masks
enum class ReactiveBlend : uint8_t
{
   None, // Opaque, shadows DEST_COLOR
   Alpha, // SRC_ALPHA / INV_SRC_ALPHA: smoke, glass, water; reactive and transparency & composition
   Additive, // SRC_ALPHA / ONE: sparks, glows; reactive
};

#if DEVELOPMENT
// A texture of the module's, for the dev tools
struct TextureRecord
{
   std::string name; // Its D3D debug name too
   const void* resource = nullptr; // Its identity only: it may be gone
   uint2 size;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
#endif

struct State
{
   const Config* config = nullptr;
   // Not referenced: the state goes with the device
   ID3D11Device* device = nullptr;
   ID3D11DeviceContext* context = nullptr;

   // ---- For the game ----

   // Motion vectors and jitter this frame (EndFrame)
   std::atomic<bool> active = false;
   std::atomic<uint32_t> frame = 1; // Presents (EndFrame)
   // The motion vector target (R16G16_FLOAT in UV space, sized like the scene). The alpha blending states blend it like their color,
   // the others write it unblended (AddTargetsToBlendState).
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11ShaderResourceView> srv;
   ComPtr<ID3D11UnorderedAccessView> uav; // Null without typed UAV loads of its format (then no upscaler)
   // The upscaler's depth (R32_FLOAT), built by the game's fill
   ComPtr<ID3D11Texture2D> device_depth;
   ComPtr<ID3D11UnorderedAccessView> device_depth_uav;
   // The reactive and transparency & composition masks (FSR, Luma TAA), written by the fill from `reactive_target`
   ComPtr<ID3D11Texture2D> reactive;
   ComPtr<ID3D11UnorderedAccessView> reactive_uav;
   ComPtr<ID3D11Texture2D> transparency;
   ComPtr<ID3D11UnorderedAccessView> transparency_uav;
   // The additive draws' mask of the previous frame, which the fill reads and replaces: a laser that went out wrote nothing this
   // frame but is still in the upscaler's history (R32_FLOAT: typed UAV loads of other formats are optional in D3D11)
   ComPtr<ID3D11Texture2D> reactive_previous;
   ComPtr<ID3D11UnorderedAccessView> reactive_previous_uav;
   // What the alpha blended draws wrote (x reactive, y transparency & composition; max blended), read by the fill. Created when a
   // mask user first runs, gone after a while without one.
   ComPtr<ID3D11Texture2D> reactive_target;
   ComPtr<ID3D11RenderTargetView> reactive_target_rtv;
   ComPtr<ID3D11ShaderResourceView> reactive_target_srv;
   // A frame opens at its first mesh draw into the scene (BeginFrame), starts at its first motion vector draw (the target is cleared)
   // and ends at the game's first post pass, once per present: the game sets `scene_open` false and `scene_done` true there, and
   // `fill_pending` false once its fill ran.
   bool scene_open = false;
   bool scene_done = false;
   bool frame_ended = true;
   bool fill_pending = false;
   uint2 scene_size; // Its depth's. Everything the upscaler reads is this size.
   ComPtr<ID3D11Resource> depth; // The scene depth (the depth view's resource)
   // The scene color the motion vector draws write, and the game's view of it
   ComPtr<ID3D11Resource> scene_color;
   ComPtr<ID3D11RenderTargetView> scene_rtv;
   ComPtr<ID3D11Resource> second_scene_color; // Config::second_scene_color
   ComPtr<ID3D11RenderTargetView> second_scene_rtv;
   // The projection jitter (pixels, +y down), chosen when the scene opens, and the same offset in NDC (y up)
   Math::float2 jitter;
   Math::float2 jitter_ndc;
   // The frame's camera (the constants of its first scene draw of the `frame_camera` kind, or SetFrameCamera's) and the previous
   // frame's
   ConstantsCopy camera;
   ConstantsCopy previous_camera;
   // Current clip space to the previous frame's (column vectors), identity without a previous camera: for the fill, and the world
   // view projection of a draw without a previous one
   Matrix44D reprojection;
   Stats stats; // This frame's so far
   Stats last_stats; // The last complete frame's

   // ---- The module's ----

   // The shader maps below, `bytecode` and `input_positions`: written by other threads too, or read by GetSnapshots
   std::shared_mutex mutex;
   std::unordered_map<uint64_t, PatchedVertexShader> vertex_shaders; // By hash, and the previous vertices' layout above it
   std::unordered_map<uint32_t, PatchedPixelShader> pixel_shaders[size_t(PixelPatch::Count)];
   // The game's vertex and pixel shaders Shaders::Database keeps no bytecode of (a Publishing build without patches)
   std::unordered_map<uint32_t, std::vector<uint8_t>> bytecode;
#if DEVELOPMENT
   std::vector<TextureRecord> texture_records; // The live textures, by RecordTextures (`mutex`)
#endif
   uint32_t reactive_frame = 0; // The last with a mask user
   std::atomic<bool> trim_pending = false; // A present came: see Trim
   ComPtr<ID3D11Buffer> jitter_buffer;
   // Per-draw lookups kept for the next draw (reset when the scene opens): the jitter path's last depth view and whether it's the
   // scene depth, the motion vector path's last accepted depth and the last blend state's class, the last shaders' patched versions
   // (owned by the maps, never erased)
   ID3D11DepthStencilView* jitter_dsv = nullptr;
   bool jitter_dsv_scene = false;
   ID3D11DepthStencilView* accepted_dsv = nullptr;
   // See ClassifyBoundBlend. Referenced: a released state's address comes back for another one, even within a frame.
   ComPtr<ID3D11BlendState> blend_state;
   D3D11_RENDER_TARGET_BLEND_DESC blend_desc = {}; // Its first target's
   bool blend_opaque = true;
   bool alpha_blended = false;
   ReactiveBlend reactive_blend = ReactiveBlend::None;
   PixelPatch mask_patch = PixelPatch::Count; // Config::masks_only: its class instead, Count for no mask
   bool additive_one = false; // ONE / ONE (lights and additive translucents alike, see Config::additive_one_mask)
   uint64_t lookup_generation = 0; // Shaders::Variants::GetAnyGeneration of the lookups
   uint32_t last_vertex_shader_hash = 0;
   const PatchedVertexShader* last_vertex_shader = nullptr;
   uint32_t last_pixel_shader_hash = 0;
   const PatchedPixelShader* last_pixel_shader = nullptr;
   uint32_t last_blended_pixel_shader_hash = 0;
   const PatchedPixelShader* last_blended_pixel_shader = nullptr;
   BoundShader<ID3D11VertexShader> bound_vertex_shader;
   BoundShader<ID3D11PixelShader> bound_pixel_shader;
   bool left_bindings = false; // A scene draw left what RestoreGameBindings puts back
   GameConstantBuffer game_jitter_slot;
   GameConstantBuffer game_previous_slot;
   // The targets DrawScene refused (other depth or color, format, size) and the reason; reset when the scene opens. The shadow maps
   // and the prepass' targets are refused once per frame, not per draw.
   ID3D11RenderTargetView* refused_rtv = nullptr;
   ID3D11DepthStencilView* refused_dsv = nullptr;
   Reject refused_reason = Reject::Count;
   bool markers_filled = false; // Config::fill_markers_before_blend ran this frame
   BoundStates bound_states;
   ObjectConstants constants;
   // Destroyed resources that may be registered in `constants` (any thread), unregistered at its next use
   std::mutex destroyed_mutex;
   std::vector<uint64_t> destroyed;
   std::atomic<bool> destroyed_pending = false;
   PreviousConstants previous_constants;
   // A matched draw's previous palette (Config::palette_slot), viewed as the game's view, which is only compared but referenced so
   // that no other view gets its address
   ComPtr<ID3D11Buffer> previous_palette;
   ComPtr<ID3D11ShaderResourceView> previous_palette_srv;
   ComPtr<ID3D11ShaderResourceView> palette_game_view;
   FrameObjects<SceneObject, KeyHash> objects;

   // A streamed game's frame camera, solved once for its world view projection draws' world part: as row vectors, the inverse of the
   // clip x, y and w columns of its first three rows (upper 3x3), and its translation row's. Valid while `camera` is the copy it was
   // solved from. Clip z is left out: next to w (z = 1.0001 w - 100 in RE4's projection) it only adds the float rounding of a near
   // collinear column (simulated with RE4's matrices: translation off by up to 4.8 units with it, 0.016 without).
   struct WorldSolve
   {
      static constexpr std::array<size_t, 3> CLIP_COLUMNS = {0, 1, 3};
      ConstantsCopy camera;
      Matrix44D inverse_axes;
      std::array<double, 3> translation = {};
   };

   std::optional<WorldSolve> world_solve;
   // The last draw's solved world part, its constants and vertex shader: the draws sharing an upload skip the solve
   ConstantsCopy solved_constants;
   const PatchedVertexShader* solved_vertex_shader = nullptr;
   ObjectTransform solved_transform = {};
   // The matched constants bound at the previous slot while `bound_states.previous_bound`, and the bytes of them uploaded
   const std::vector<uint8_t>* bound_previous_upload = nullptr;
   UINT bound_previous_read_size = 0;
   // PreViewTranslation this frame and last frame, from the first scene draw reading it (a D3D9 register keeps its value: the draws
   // not reading it hold an older one), and previous - current, kept from last frame until this frame's is read (zero without both)
   std::optional<std::array<float, 3>> pre_view_translation;
   std::optional<std::array<float, 3>> previous_pre_view_translation;
   std::array<double, 3> pre_view_translation_delta = {};
   // The delta as the frame opened (last frame's), which a restarted view starts from again
   std::array<double, 3> frame_start_pre_view_translation_delta = {};
   bool view_restarted = false; // RestartView ran: the next BeginFrame reopens this frame
   uint32_t frame_index = 0; // `frame` at the last motion vector frame
   std::vector<uint8_t> camera_only_copy; // An unmatched draw's constants with last frame's camera (reused)
   uint32_t tiebreak_collisions = 0; // As last counted, and when
   uint32_t tiebreak_frame = 0;

   // By input layout, with Config::previous_vertices_slot
   std::unordered_map<const ID3D11InputLayout*, InputPosition> input_positions;
   // The vertex buffers the CPU wrote, by resource, with the `frame` of their last write. Recorded once a draw needs them. A destroyed
   // buffer's address can come back: its stale frame never matches.
   bool track_vertex_writes = false;
   std::unordered_map<const ID3D11Resource*, uint32_t> vertex_writes;

   // A streamed game's previous vertices (see Patch::PreviousVertices::per_draw_base): its candidate draws append their vertices to
   // this frame's stream (`vertex_stream_index`), their matches a frame later read them from it as last frame's. Swapped by
   // BeginFrame, created at the first candidate draw, regrown (both) there past last frame's need.
   struct VertexStream
   {
      ComPtr<ID3D11Buffer> buffer;
      ComPtr<ID3D11ShaderResourceView> srv; // Raw
   };

   std::array<VertexStream, 2> vertex_streams;
   uint32_t vertex_stream_index = 0;
   UINT vertex_stream_size = 2 << 20; // Each one's bytes
   UINT vertex_stream_used = 0; // This frame's, refused appends included
   bool previous_vertex_stream_valid = false;
   ID3D11ShaderResourceView* bound_vertex_stream_srv = nullptr; // Left bound at the previous vertices slot (reset by BeginFrame)
   std::vector<uint8_t> stream_base_upload = std::vector<uint8_t>(16); // The jitter slot's c0 of a stream draw

   // The candidates' copies wait here, a draw continuing the last one's source and stream ranges extending it, and are issued
   // together at the scene end (FlushVertexCopies): a copy between draws costs about 14 us of GPU drain on RE4 (4420 a frame).
   // The map event comes after the Map, so a WRITE_DISCARD of a waiting copy's source already lost its bytes: the stream isn't read
   // next frame (`vertex_copies_lost`).
   struct PendingVertexCopy
   {
      ComPtr<ID3D11Buffer> source;
      D3D11_BOX box = {};
      UINT destination = 0;
   };

   std::vector<PendingVertexCopy> pending_vertex_copies;
   std::vector<const ID3D11Resource*> vertex_copy_sources; // This frame's distinct sources (identity only), for the discard check
   bool vertex_copies_lost = false;
};

// ---- Init ----

// Before Game::SetEvents, in Init: hooks the game's events for the module, keeping (and calling) the callbacks already in them. False,
// changing nothing, for a config it can't run or a second call. A game that never calls it hooks and allocates nothing.
bool AddEvents(Game::Events& events, Game::D3D11::Events& d3d11_events, const Config& config);

// Null for a device without the module (or being destroyed). Any thread. The state goes after the game's on_destroy_device.
State* GetState(ID3D11Device* device);
// From a call on the immediate context, null for another context
State* GetState(ID3D11DeviceContext* context);

// ---- Each present ----

// From the game's on_present: closes the frame, and sets whether the next one draws motion vectors (an upscaler or TAA reads them; never
// while Luma is off)
void EndFrame(State& state, bool active);

// ---- The scene, from the draw events on the immediate context ----

// The scene opens, once the game accepted its targets: takes the scene's depth and size, rolls over last frame's camera and objects
// (unless frames without a scene came between) and sets the jitter (pixels, +y down) the whole scene draws with. False if that failed:
// no jitter (the game resets what depends on it). `viewport_size`: the scene's viewport when it covers only part of the depth
// (Resident Evil 0), it scales the jitter to NDC.
bool BeginFrame(State& state, ID3D11DepthStencilView* dsv, uint2 depth_size, Math::float2 jitter_pixels, std::optional<uint2> viewport_size = {});
// A draw while the scene is open: with motion vectors if it can (Replaced), else with the scene's jitter when it's depth tested
// against it (None: the game's call runs, with the patched shader bound), else as the game made it (None). Nothing but this and
// RestoreGameShaders may run for a draw between BeginFrame and the scene's end.
Game::DrawResult DrawScene(State& state, const Game::D3D11::Call& call);
// For every other draw of the frame: a patched shader left bound by the last scene draw goes
void RestoreGameShaders(State& state);
// Everything the scene draws leave bound for the next ones goes: the patched shaders, the motion vector and mask targets, the jitter and
// previous constants (the game's buffers come back) and the previous vertices. The module does it when Luma or `active` turns off.
void RestoreGameBindings(State& state);
// Drops the open scene's view for a later one of the same frame into the scene's depth (a scene capture drawn before the main view,
// which is the last before post): its camera, PreViewTranslation, objects and motion vectors go, last frame's stay. The game then
// opens the scene again (BeginFrame doesn't roll the frame over a second time); the next motion vector draw clears the targets.
void RestartView(State& state);
// The frame's camera, laid out as the `frame_camera`, from the game's CPU state for engines whose opaque draws carry only object
// products (Dead Space 2): after BeginFrame. False if Config::accept_frame_camera refused it.
bool SetFrameCamera(State& state, ConstantsCopy camera);
// Config::streamed_vertices: issues the waiting vertex copies, at the scene's end (BeginFrame does too)
void FlushVertexCopies(State& state);
// The fill's masks at `size` (R8) and, with `previous`, the additive draws' mask of the previous frame (R32F, cleared to 0). True if
// they're writable.
bool EnsureReactiveMasks(State& state, uint2 size, bool previous);

// ---- Config::masks_only, from the draw events on the immediate context ----

// Before the frame's first blended draw into the scene (after its lighting): the draws from here on write their masks, into an empty
// target. Nothing while inactive, or when this frame's scene is open or done.
void OpenMaskScene(State& state);
// For every other draw. While the scene is open, a blended one into the scene color alone (PrepareMasks) is drawn with its mask
// (Replaced): SRC_ALPHA / INV_SRC_ALPHA, SRC_ALPHA / ONE and ONE / INV_SRC_ALPHA. The bindings are the game's again after it. Not a depth
// tested one: a world mesh on geometry whose motion vectors are right, which a mask would strip of its anti-aliasing. A shader with a
// Luma variant is patched as the full module's draws are: a bytecode patch's code, or the game's in place of a replacement file (unless
// Config::patches_replacement).
Game::DrawResult DrawMasks(State& state, const Game::D3D11::Call& call);
// At the upscaler: the masks, sized like `scene_color`, which the next scenes' draws are matched against. True if the game can convert
// them. Without a scene this frame `reactive_target` is empty.
bool PrepareMasks(State& state, ID3D11Resource* scene_color);

// ---- Pieces for a game that draws on its own ----

// A game pixel shader's version with one of the patches (its own, or the module's), null if refused
ID3D11PixelShader* GetPatchedPixelShader(State& state, uint32_t hash, PixelPatch patch);

// The motion vector target, the device depth and the masks, recreated at their next use (a resize, an idle upscaler). From the
// immediate context's thread, as ReleaseSceneResources.
void ReleaseMotionVectorTargets(State& state);
// The reactive masks and what the draws wrote for them
void ReleaseReactiveMasks(State& state);
// Everything the motion vectors hold but the patched shaders: also the game's scene and depth, the cameras and the copies
void ReleaseSceneResources(State& state);

#if DEVELOPMENT
// ---- Development ----

struct PatchRecord
{
   uint32_t hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   std::string patch; // "VS", or a PixelPatch
   std::string variant; // The previous vertices' layout, and the Luma variant it's patched from. Empty: neither.
   bool patched = false;
   std::string refusal; // Why it isn't
   std::optional<uint32_t> camera_offset; // Vertex shaders: the byte offset of its camera, none without motion vectors
};

// A device's module as the dev tools show it
struct Snapshot
{
   bool masks_only = false;
   bool active = false;
   uint32_t frame = 0;
   std::vector<PatchRecord> shaders; // Patched or refused so far
   std::vector<TextureRecord> textures;
   Stats last_stats;
};

// Any thread, presenting or not. Empty for a game without the module.
std::vector<Snapshot> GetSnapshots();
#endif
} // namespace D3D11
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
