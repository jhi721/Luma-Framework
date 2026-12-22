#define GAME_PERSONA_4_GOLDEN 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 0
#define LUMA_PATCH_BYTECODE_SYNC 1
// Optional sharpening of the antialiased scene (see "Sharpen")
#define ENABLE_RCAS 1
// SMAA replaces Final's FXAA (see "RunSMAA"). Core registers its 6 passes from "Luma_SMAA_impl.hlsl".
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "Luma_SMAA_impl.hlsl")
#define SMAA_SMOOTH_U_SHAPES 0
// We re-issue the Final draw (it reads the SMAA or upscaler output) and the scene draws (they run with patched shaders), so every build
// needs this
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// For the motion vector draws' key (see "DrawWithMotionVectors")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h"
#include "MotionVectorPatches.h"

// "Final___fp": FXAA and contrast, from the scene target into the target the UI draws on. Replaced by
// "Final_0xECC924BC.ps_5_0.hlsl", which adds the display map. The scene closes before it.
constexpr uint32_t FINAL_PS = 0xECC924BC;
// "sprite_f": the 2D sprites, replaced by "Sprite_0x8954E12A.ps_5_0.hlsl"
constexpr uint32_t SPRITE_PS = 0x8954E12A;
// "custom_ps_Prim_Flat": the world and characters, drawn on the scene depth. Replaced by "Uber_0x082180F8.ps_5_0.hlsl". The motion vector
// patch takes the replacement's code, as it refuses the game's (it has three "ret").
constexpr uint32_t UBER_PS = 0x082180F8;
// "custom_vs_Prim3D_Flat": the vertex shader of the world and characters, the only one that projects with the frame camera (MatViewProj in
// globalParam)
constexpr uint32_t UBER_VS = 0xA8595F94;
// "effect_f": particles and effects. Patched in place by "PatchShaderBytecodeSync", and only jittered (no motion vectors).
constexpr uint32_t EFFECT_PS = 0x331C4ACF;
// "movie_frag": the videos, onto Final's target. Replaced by "Movie_0xD19388B1.ps_5_0.hlsl".
constexpr uint32_t MOVIE_PS = 0xD19388B1;
// "ps_prim_2d_sys": scales Final's target, with the UI, onto the swapchain
constexpr uint32_t SWAPCHAIN_BLIT_PS = 0x73C09769;
// "clear_p" and "sys_clear_p"
constexpr uint32_t CLEAR_PS = 0xE622FD8C;
constexpr uint32_t SYSTEM_CLEAR_PS = 0x71FCFBF8;
// Luma's own shaders (see "native_shaders_definitions")
constexpr uint32_t DEPTH_EDGES_CS = CompileTimeStringHash("P4G Depth Edges CS");
constexpr uint32_t MOTION_VECTOR_FILL_CS = CompileTimeStringHash("P4G Motion Vector Fill CS");
constexpr uint32_t HUDLESS_CANVAS_PS = CompileTimeStringHash("P4G Hudless Canvas PS");
constexpr uint32_t SMAA_T2X_WEIGHTS_PS = CompileTimeStringHash("P4G SMAA T2x Blending Weight Calculation PS");
constexpr uint32_t SMAA_T2X_BLEND_PS = CompileTimeStringHash("P4G SMAA T2x Neighborhood Blending PS");
constexpr uint32_t SMAA_T2X_RESOLVE_PS = CompileTimeStringHash("P4G SMAA T2x Resolve PS");
// The uber vertex shader's skinning palette (jointMatrices, 64 byte elements), at t0. The second run of a matched skinned object reads last
// frame's copy. The CPU rewrites it before every skinned draw, and the other draws bind no vertex shader resources.
constexpr UINT JOINTS_SLOT = 0;
constexpr UINT JOINT_STRIDE = 64;
// globalParam: MatViewProj (rows 0-3), MatTransform (rows 4-7)
constexpr size_t VIEW_PROJECTION_SIZE = 16 * sizeof(float);
constexpr size_t OBJECT_CONSTANTS_SIZE = 32 * sizeof(float);

// How a pixel shader is patched. It writes motion vectors, or motion vectors weighted by its alpha for alpha blended draws
// ("MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS"), or the reactive masks for the other blended draws ("PIXEL_SHADER_MASK" plus
// the "MotionVectorPatch::ReactiveMode").
enum PixelShaderPatch : uint8_t
{
   PIXEL_SHADER_MOTION_VECTORS,
   PIXEL_SHADER_BLENDED,
   PIXEL_SHADER_MASK,
};
constexpr size_t PIXEL_SHADER_PATCH_COUNT = PIXEL_SHADER_MASK + size_t(MotionVectorPatch::ReactiveMode::ADDITIVE_ONE) + 1;

#if DEVELOPMENT
// Predication from the scene depth, and its plane deviation tolerance (see "Luma_P4G_DepthEdges.hlsl")
static bool g_smaa_predication = true;
static float g_smaa_pred_tolerance = 0.02f;
static bool g_mv_enable = false;         // Motion vectors without an upscaler
static bool g_mv_disable_jitter = false; // No projection jitter with the upscaler (to compare jitter dependent artifacts)
static bool g_mv_force_jitter = false;   // Projection jitter without an upscaler
static bool g_mv_alpha_enable = true;    // Alpha blended scene draws write their own motion vectors (or they keep what's behind them)
static int g_mv_debug_view = MV_DEBUG_VIEW_OFF;
static bool g_unlock_fps = false;        // Removes the game's frame rate limit (see "UpdateFrameRateLimit")
static bool g_sr_reactive_enable = true; // The masks for FSR, Luma TAA and XeSS from the blended scene draws
static float g_sr_reactive_scale = 2.f;
static float g_sr_reactive_threshold = 0.5f; // Reactivity under this is 0, over it 0.9. At 0 it's only scaled and capped (see "WriteFsrMasks").
#else
constexpr bool g_smaa_predication = true;
constexpr float g_smaa_pred_tolerance = 0.02f;
constexpr bool g_mv_enable = false;
constexpr bool g_mv_disable_jitter = false;
constexpr bool g_mv_force_jitter = false;
constexpr bool g_mv_alpha_enable = true;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 2.f;
constexpr float g_sr_reactive_threshold = 0.5f;
#endif
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;      // Needs the scene's jitter and motion vectors. Off without SMAA, or with an upscaler.
static float g_rcas_sharpness = 0.f; // RCAS on SMAA's or the upscaler's output, 0 = off
static bool g_motion_blur = true;    // The game's previous frame feedback
// The motion blur is as long as the game's own at this frame rate, at any frame rate (in vanilla its length is fixed in frames)
enum MotionBlurLength
{
   MOTION_BLUR_LENGTH_NORMAL, // 30 FPS
   MOTION_BLUR_LENGTH_SHORT,  // 60 FPS
};
static int g_motion_blur_length = MOTION_BLUR_LENGTH_SHORT;
static bool g_hide_ui = false; // Session-only, never saved (UIV-HUI-3)
// The resources of SMAA, RCAS and the motion blur are released after this many frames without them (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

struct Persona4GoldenGameDeviceData final : public GameDeviceData
{
   // The targets Final wrote, only compared by address (not referenced). ponytail: a freed target's address reused by a sprite texture
   // would be flagged too; clear on target destruction if that ever shows.
   std::array<uint64_t, 4> final_targets = {};
   size_t next_final_target = 0;

   // The depth of this frame's first world draw (D24S8, so it takes no shader view). It's null until then, and reset at present.
   // "CopySceneDepth" copies it into an R24G8 texture, for SMAA's predication and the motion vector fill.
   com_ptr<ID3D11Resource> scene_depth;
   com_ptr<ID3D11Texture2D> depth_copy;
   com_ptr<ID3D11ShaderResourceView> depth_copy_srv;
   uint32_t depth_copy_frame = UINT32_MAX; // The frame of the last copy of the finished scene's depth
   // The predication mask and its constants, and SMAA's metrics (b1)
   TextureViews smaa_pred;
   com_ptr<ID3D11Buffer> cb_pred;
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   // SMAA T2x: whether it runs (set at present for the next frame, as "sr_active"), this frame's jitter phase (-1 without jitter), and the
   // antialiased frames in linear
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;
   // RCAS's output, which Final reads in place of the antialiased scene
   TextureViews rcas_out;
   uint32_t rcas_frame = 0; // The last frame RCAS ran, for "IDLE_RELEASE_FRAMES"
   // SMAA's output, which Final reads in place of the scene
   TextureViews smaa_out;
   uint32_t smaa_frame = 0; // The last frame SMAA ran, for "IDLE_RELEASE_FRAMES"

   // Super resolution, set at present for the whole next frame (see "LatchSRFrame"), and the scene's projection jitter (pixels, +y down),
   // which "OpenScene" writes to the jitter buffer once per frame
   bool sr_active = false;
   std::array<float, 2> jitter = {};
   com_ptr<ID3D11Buffer> jitter_buffer;
   // A view of the upscaler's output ("device_data.sr_output_color", fp16 at the scene's size). Final reads it in place of the scene on the
   // frames the upscaler drew ("device_data.has_drawn_sr").
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   bool sr_output_recreated = false;
   // The last frame we wrote the antialiased scene back to its target, before the game's feedback draws (see "AntialiasBeforeFeedback")
   uint32_t antialiased_scene_frame = UINT32_MAX;
   // The last frame with feedback draws, and what these add to the previous frame's Final target to get its vanilla canvas back. Final only
   // writes that (SV_TARGET1) while the feedback runs.
   uint32_t feedback_frame = UINT32_MAX;
   TextureViews feedback_delta;
   uint32_t feedback_delta_frame = UINT32_MAX;
   // The vanilla canvas itself (Final's SV_TARGET3), and a copy of the scene under the feedback draw, for when there's no antialiased scene
   // to read instead. The feedback draw recomputes the motion blur from them.
   TextureViews vanilla_canvas;
   TextureViews feedback_scene;
   // For frame generation, which needs the image without the UI, while the feedback adds the last frame's UI to the scene: what that adds to
   // the scene ("ui_feedback") and to Final's target ("ui_echo", its SV_TARGET4), the target from before the UI, and the same without the
   // echo.
   struct UIEcho
   {
      TextureViews ui_feedback;
      TextureViews ui_echo;
      uint32_t ui_feedback_frame = UINT32_MAX;
      uint32_t ui_echo_frame = UINT32_MAX;
      com_ptr<ID3D11Texture2D> canvas;
      com_ptr<ID3D11ShaderResourceView> canvas_srv;
      uint32_t canvas_frame = UINT32_MAX;
      com_ptr<ID3D11Texture2D> hudless;
      com_ptr<ID3D11ShaderResourceView> hudless_srv;
      com_ptr<ID3D11RenderTargetView> hudless_rtv;
   };
   UIEcho ui_echo;
   // The last frame the game drew its color layer onto Final's target. What it draws there before that is part of the scene, not UI.
   uint32_t color_layer_frame = UINT32_MAX;
   uint32_t draws_before_color_layer = 0; // In that frame, onto Final's target
   uint32_t final_target_draws = 0;       // In this frame, without Final itself, the videos and the clears
   // The smoothed time between presents, in seconds
   std::chrono::steady_clock::time_point last_present;
   float frame_time = 1.f / 60.f;
   // MAX blend on the color, for the zero floor under the subtracting sprites
   com_ptr<ID3D11BlendState> max_blend_state;
   // Only scales the target, color and alpha, by 1 - the sprite's alpha, for the UI's echo under the alpha blended sprites
   com_ptr<ID3D11BlendState> cover_blend_state;

   // Whether the scene draws with motion vectors and jitter this frame, for an upscaler, SMAA T2x or the DEV toggles (set at present)
   std::atomic<bool> mv_active = false;
   // The scene is opened by its first world draw (see "OpenScene"), and closed before Final (see "CloseScene") or at present. Its draws are
   // depth tested against "scene_depth" and draw into "scene_color".
   bool scene_open = false;
   uint32_t scene_frame = UINT32_MAX; // The frame the scene last opened
   com_ptr<ID3D11Texture2D> scene_color;
   // The last accepted views, so the next draws can skip the lookup. Reset when the scene opens, as views can be recreated between scenes.
   ID3D11RenderTargetView* accepted_rtv = nullptr; // An RTV of "scene_color"
   ID3D11DepthStencilView* accepted_dsv = nullptr; // A DSV of "scene_depth"
   // The last blend state "ClassifyBoundBlend" saw. Referenced, as a released state's address can come back as another state,
   // even in the same frame.
   struct BlendInfo
   {
      com_ptr<ID3D11BlendState> state;
      bool opaque = true;
      bool subtract = false;
      bool adds_to_target = false;
      std::optional<MotionVectorPatch::ReactiveMode> reactive_mode;
   };
   BlendInfo blend;
   // The blend and depth stencil states, cb0, vertex buffer 0 and index buffer the game last bound, and whether the jitter buffer is still
   // bound at VS "MotionVectorPatches::jitter_slot"
   PatchedDraws::BoundStates<MotionVectorPatches::object_slot, MotionVectorPatches::jitter_slot> bound_states;

   // The patched shaders, created on first use (null on failure, never erased), and the last ones looked up. Pixel shaders are keyed by
   // their hash and the version of their replacement file (see "PixelShaderKey").
   std::unordered_map<uint32_t, com_ptr<ID3D11VertexShader>> mv_vertex_shaders;
   std::array<std::unordered_map<uint64_t, com_ptr<ID3D11PixelShader>>, PIXEL_SHADER_PATCH_COUNT> mv_pixel_shaders; // By "PixelShaderPatch"
   uint32_t last_vertex_shader_hash = 0;
   ID3D11VertexShader* last_vertex_shader = nullptr;
   // How many bytes of cb0 the uber vertex shader reads (see "DXBC::ConstantBufferBytes"), as we only upload those of the previous frame's
   // copies
   std::array<UINT, std::size(MotionVectorPatches::previous_slots)> uber_read_sizes = {};
   struct LastPixelShader
   {
      uint64_t key = 0;
      ID3D11PixelShader* shader = nullptr;
   };
   std::array<LastPixelShader, PIXEL_SHADER_PATCH_COUNT> last_pixel_shaders;
   PatchedDraws::BoundShader<ID3D11VertexShader> bound_vertex_shader;
   PatchedDraws::BoundShader<ID3D11PixelShader> bound_pixel_shader;

   // The motion vector target, at the scene's size, cleared to the fill's marker when the scene opens. Alpha blended states blend it by the
   // alpha, and every other state writes it unblended (see "PatchedDraws::OnCreateBlendState"). Without typed UAV loads of its format
   // there's no UAV, and no fill. SMAA T2x reads it as its velocity.
   TextureViews motion_vectors;
   bool mv_fill_pending = false;
   bool markers_filled = false;         // The remaining markers got their camera motion, before the scene's first alpha blended motion vector draw
   uint32_t mv_fill_frame = UINT32_MAX; // The last frame the fill ran. If it's this one no marker is left, and SMAA T2x can read the motion vectors.
   com_ptr<ID3D11Buffer> mv_fill_buffer;

   // The masks for FSR, Luma TAA and XeSS (only the reactive one). The blended scene draws without motion vectors write "mask_target" (x reactive, y transparency &
   // composition, max blended), and the fill makes the two masks from it. "masks_written" is about this frame.
   TextureViews mask_target;
   TextureViews reactive_mask;
   TextureViews transparency_mask;
   bool masks_written = false;

   // CPU copies of the buffers the motion vector draws read (globalParam in cb0, and the skinned draws' jointMatrices), taken at every
   // upload. Every call but "MayBeRegistered" needs "mv_constants_mutex", as a buffer can be destroyed from another thread.
   using ConstantsCopy = PatchedDraws::ObjectConstants::Copy;
   std::shared_mutex mv_constants_mutex;
   PatchedDraws::ObjectConstants mv_constants;
   PatchedDraws::PreviousConstants mv_previous_constants;
   // The previous globalParam of a draw without a match: its own, with the previous frame's MatViewProj (camera motion only)
   std::vector<uint8_t> unmatched_constants;
   // This frame's camera (the globalParam of the first world draw with a perspective), and the previous frame's
   ConstantsCopy camera;
   ConstantsCopy previous_camera;
   // The previous jointMatrices of a matched skinned object, uploaded per draw, and the game's view that our view copies
   com_ptr<ID3D11Buffer> previous_joints;
   com_ptr<ID3D11ShaderResourceView> previous_joints_srv;
   com_ptr<ID3D11ShaderResourceView> previous_joints_game_view; // Only compared, but referenced so that no other view gets its address
   // The world draws by draw key (shaders, buffers and arguments), with their MatTransform, globalParam and joints. A draw takes the
   // previous frame's values from the nearest draw with the same key, which is the same object a frame earlier.
   struct MotionVectorObject
   {
      PatchedDraws::ObjectTransform transform;
      ConstantsCopy params;
      ConstantsCopy joints; // Null if not skinned
   };
   PatchedDraws::FrameObjects<MotionVectorObject, PatchedDraws::KeyHash> mv_objects;

#if DEVELOPMENT
   // The MCP counters ("mv.*"): this frame's, and the last complete frame's
   struct MVStats
   {
      uint32_t draws = 0;               // Drawn with motion vectors
      uint32_t alpha_draws = 0;         // ... alpha blended, weighted by their alpha
      uint32_t matched = 0;             // ... with last frame's object (object motion)
      uint32_t unmatched = 0;           // ... without (camera motion only)
      uint32_t skinned_matched = 0;     // ... matched skinned, with last frame's joints
      uint32_t jitter_draws = 0;        // Drawn jittered only (other blends, other views, effects)
      uint32_t reactive_draws = 0;      // ... with the reactive mask
      uint32_t refused_vs = 0;          // Scene depth draws left untouched: no patched vertex shader
      uint32_t refused_ps = 0;          // World draws jittered only: no patched pixel shader
      uint32_t other_view = 0;          // World draws jittered only: their MatViewProj isn't the frame camera's
      uint32_t flat_cameras = 0;        // Camera candidates without a perspective
      uint32_t tiebreak_collisions = 0; // See "PatchedDraws::CountTieBreakCollisions"
      uint32_t sr_ran = 0;              // The upscaler drew
      uint32_t t2x_resolved = 0;        // SMAA ran as T2x (with the previous frame, or seeding it)
      uint32_t feedback_resolves = 0;   // The scene was antialiased before the game's feedback draws
      uint32_t motion_blur_draws = 0;   // Feedback draws with the motion blur's length fixed in time, or removed
      uint32_t ui_hidden_draws = 0;     // Skipped by Hide Gameplay UI
      uint32_t floor_draws = 0;         // Subtracting sprites drawn again for their zero floor
      // Opaque scene draws without their own motion vectors after "markers_filled". Their texels keep the camera motion of what was behind
      // them.
      uint32_t stale_draws = 0;
   };
   MVStats mv_stats;
   MVStats last_mv_stats;
#endif

   bool IsFinalTarget(ID3D11Resource* resource) const
   {
      return std::ranges::contains(final_targets, uint64_t(resource));
   }
   void ReleaseMasks()
   {
      mask_target = {};
      reactive_mask = {};
      transparency_mask = {};
      masks_written = false;
   }
   void ReleaseMotionVectorTargets()
   {
      motion_vectors = {};
      ReleaseMasks(); // The same size
   }
};

static Persona4GoldenGameDeviceData& GetGameDeviceData(DeviceData& device_data)
{
   return *static_cast<Persona4GoldenGameDeviceData*>(device_data.game);
}

class Persona4Golden final : public Game
{
   // Copies this frame's scene depth into "depth_copy" and returns its view, or null without a scene depth. "finished" is the depth at the
   // end of the scene, copied once per frame and shared by the fill and SMAA. Otherwise it's copied as it is mid-scene. Make sure to unbind
   // the depth target before calling this.
   static ID3D11ShaderResourceView* CopySceneDepth(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, Persona4GoldenGameDeviceData* gd, bool finished)
   {
      if (!gd->scene_depth)
         return nullptr;
      if (finished && gd->depth_copy_frame == cb_luma_global_settings.FrameIndex)
         return gd->depth_copy_srv.get();
      com_ptr<ID3D11Texture2D> depth_texture;
      if (FAILED(gd->scene_depth->QueryInterface(&depth_texture)))
         return nullptr;
      D3D11_TEXTURE2D_DESC depth_desc;
      depth_texture->GetDesc(&depth_desc);
      // CopyResource needs formats of the same type group, and one sample
      if (depth_desc.SampleDesc.Count != 1 || (depth_desc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT && depth_desc.Format != DXGI_FORMAT_R24G8_TYPELESS))
         return nullptr;
      depth_desc.Format = DXGI_FORMAT_R24G8_TYPELESS; // D24S8 takes no shader view
      if (!EnsureFrameCopy(native_device, depth_desc, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, std::addressof(gd->depth_copy), std::addressof(gd->depth_copy_srv)))
         return nullptr;
      native_device_context->CopyResource(gd->depth_copy.get(), gd->scene_depth.get());
      gd->depth_copy_frame = (finished ? cb_luma_global_settings.FrameIndex : UINT32_MAX);
      return gd->depth_copy_srv.get();
   }

   // Runs SMAA ULTRA, 1x or T2x, with depth predication on "scene_srv" (the gamma encoded scene canvas), and restores the game's state.
   // Returns the view of its output, or null if it didn't draw.
   static ID3D11ShaderResourceView* RunSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* scene_srv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 size = GetViewTextureSize(scene_srv);
      if (size.x == 0 || size.y == 0)
         return nullptr;

      // "DrawSMAA" looks its passes up with ".at()", so a shader reload must not release them mid-chain
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasSMAAShaders(device_data))
         return nullptr;

      if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.smaa_out))
         return nullptr;

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);

      // Predicate from this frame's scene depth, which only maps 1:1 at the same size. If any input is missing we run plain ULTRA (never
      // use the 2.0 predication scale with a null texture).
      auto* const pred_cs = FindShader(device_data.native_compute_shaders, DEPTH_EDGES_CS);
      ID3D11ShaderResourceView* const depth_srv = ((g_smaa_predication && pred_cs) ? CopySceneDepth(native_device, native_device_context, &gd, /*finished*/ true) : nullptr);
      // The mask is in the 0-1 range and is only tested against SMAA_PREDICATION_THRESHOLD (0.5), so 8 bits are enough
      bool predication_ready = depth_srv && GetViewTextureSize(depth_srv) == size && EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.smaa_pred);
      if (predication_ready)
      {
         const CB::DepthEdgesConstants constants = {.tolerance = g_smaa_pred_tolerance};
         predication_ready = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), &constants, sizeof(constants));
      }

      // SMAA T2x: SMAA draws into this frame's linear target, then the resolve blends it with the previous frame into the output. It needs
      // the complete motion vectors of this frame (the fill ran) at the same size, and runs once per frame. Without them this frame is 1x,
      // and the next one doesn't jitter.
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      ID3D11ShaderResourceView* const velocity_srv = ((gd.t2x_active && gd.mv_fill_frame == frame_index && gd.t2x_frames.frame != frame_index && GetViewTextureSize(gd.motion_vectors.srv.get()) == size) ? gd.motion_vectors.srv.get() : nullptr);
      ID3D11VertexShader* const copy_vs = (velocity_srv ? FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS")) : nullptr);
      const SMAAT2xPasses t2x_passes = {
         .blending_weight_calculation_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_WEIGHTS_PS),
         .neighborhood_blending_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_BLEND_PS),
         .velocity = velocity_srv,
      };
      ID3D11PixelShader* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_RESOLVE_PS);
      bool t2x = velocity_srv && copy_vs && t2x_passes.blending_weight_calculation_ps && t2x_passes.neighborhood_blending_ps && t2x_resolve_ps;
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, size, &t2x_history);
      }

      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         // y: the subsample indices of T2x for this frame's jitter phase (see "OpenScene"), 0 for 1x
         .predication = {(predication_ready ? 2.f : 1.f), SMAAT2xFrames::SubsampleIndices(t2x ? gd.t2x_phase : -1), 0.f, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_smaa_metrics), &metrics, sizeof(metrics)))
      {
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
         return nullptr;
      }

      // The mask's UAV has to be unbound before "DrawSMAA", as an SRV of a resource that is still bound as a UAV reads as null
      if (predication_ready)
      {
         ID3D11UnorderedAccessView* const cs_uav = gd.smaa_pred.uav.get();
         ID3D11Buffer* const cs_cb = gd.cb_pred.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &cs_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &depth_srv);
         native_device_context->CSSetConstantBuffers(0, 1, &cs_cb);
         native_device_context->CSSetShader(pred_cs, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         ID3D11ShaderResourceView* const null_srv = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &null_srv);
      }
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : gd.smaa_out.rtv.get()), scene_srv /* neighborhood blend (decodes it) */,
         scene_srv /* edge detection (encoded) */, (predication_ready ? gd.smaa_pred.srv.get() : nullptr), gd.cb_smaa_metrics.get(), (t2x ? &t2x_passes : nullptr));
      if (t2x)
      {
         // "DrawSMAA" restored b1, and the resolve reads the metrics there too
         ID3D11Buffer* const metrics_buffer = gd.cb_smaa_metrics.get();
         native_device_context->PSSetConstantBuffers(1, 1, &metrics_buffer);
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, velocity_srv, gd.smaa_out.rtv.get(), size, device_data.default_blend_state.get(), t2x_history, frame_index);
#if DEVELOPMENT
         gd.mv_stats.t2x_resolved++;
#endif
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      gd.smaa_frame = frame_index;
      return gd.smaa_out.srv.get();
   }

   // Sharpens the antialiased scene canvas (SMAA's or the upscaler's output) with RCAS, into its own target. Returns the view Final should
   // read, which is "source_srv" itself if sharpening is off or not ready.
   static ID3D11ShaderResourceView* Sharpen(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* source_srv)
   {
      if (g_rcas_sharpness <= 0.f)
         return source_srv;
      auto& gd = GetGameDeviceData(device_data);
      // "DrawRCAS" looks its shaders up with ".at()", so a shader reload must not release them before it
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!PrepareRCAS(native_device, device_data))
         return source_srv;
      if (!EnsureTextureViews(native_device, GetViewTextureSize(source_srv), DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.rcas_out))
         return source_srv;
      DrawRCAS(native_device_context, device_data, source_srv, gd.rcas_out.rtv.get(), g_rcas_sharpness);
      gd.rcas_frame = cb_luma_global_settings.FrameIndex;
      return gd.rcas_out.srv.get();
   }

   // Whether the blended scene draws write the reactive masks. FSR, Luma TAA and XeSS read them, DLSS's current presets ignore them.
   static bool IsReactiveMaskUsed(DeviceData& device_data)
   {
      return g_sr_reactive_enable && GetGameDeviceData(device_data).sr_active &&
             (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA || device_data.sr_type == SR::Type::XeSS);
   }

   // Converts the projection jitter from pixels (+y down) to NDC (+y up)
   static float2 JitterNdc(const std::array<float, 2>& jitter, UINT width, UINT height)
   {
      return {jitter[0] * 2.f / float(width), jitter[1] * -2.f / float(height)};
   }

   // Returns MatViewProj from a copy of globalParam (rows 0-3). The uber vertex shader uses row vectors: clip = position * MatTransform *
   // MatViewProj.
   static Math::Matrix44D GetRowVectorViewProjection(const std::vector<uint8_t>& constants)
   {
      const auto* const rows = reinterpret_cast<const float*>(constants.data());
      Math::Matrix44D view_projection;
      for (int i = 0; i < 16; i++)
      {
         view_projection.GetData()[i] = rows[i];
      }
      return view_projection;
   }

   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game || access != reshade::api::map_access::write_discard || offset != 0 || !data || !*data)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      // Checked without a lock, as this hook sees every Map of the game and most of them are of other buffers
      if (!gd.mv_active || !gd.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(gd.mv_constants_mutex);
      gd.mv_constants.OnMap(resource.handle, offset, access, data);
   }

   // Not gated on "mv_active", as the present that turns it off can fall between a Map and its Unmap
   static void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      if (!gd.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(gd.mv_constants_mutex);
      gd.mv_constants.OnUnmap(resource.handle);
   }

   // For the buffers updated with UpdateSubresource instead of mapped, if there are any
   static bool OnUpdateBufferRegion(reshade::api::device* device, const void* data, reshade::api::resource resource, uint64_t offset, uint64_t size)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game || !data)
         return false;
      auto& gd = GetGameDeviceData(*device_data);
      if (!gd.mv_active || !gd.mv_constants.MayBeRegistered(resource.handle))
         return false;
      const std::lock_guard lock(gd.mv_constants_mutex);
      gd.mv_constants.OnUpdate(resource.handle, data, offset, size);
      return false;
   }

   // Unregisters a destroyed buffer, as its address can come back as another buffer, of another size
   static void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      if (!gd.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(gd.mv_constants_mutex);
      gd.mv_constants.Unregister(resource.handle);
   }

   // The bindings that the "PatchedDraws::BoundStates" events track, only for the immediate context
   static auto* GetBoundStates(reshade::api::command_list* cmd_list)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      const CommandListData* const cmd_list_data = cmd_list->get_private_data<CommandListData>();
      return ((device_data && device_data->game && cmd_list_data && cmd_list_data->is_primary) ? &GetGameDeviceData(*device_data).bound_states : nullptr);
   }

   // A pixel shader's cache key: its hash, and the version of its replacement file above it once that's compiled, so that a reload makes
   // new variants. "replacement" (optional) receives the replacement's code. ponytail: a shared lock and a lookup per call, because the
   // file can compile after the first draw; cache per reload if it ever shows in a profile.
   static uint64_t PixelShaderKey(uint32_t hash, std::vector<uint8_t>* replacement = nullptr)
   {
      const std::shared_lock lock(s_mutex_shader_objects);
      const auto it = custom_shaders_cache.find(hash);
      if (it == custom_shaders_cache.end() || !it->second || it->second->code.empty())
         return hash;
      if (replacement)
      {
         *replacement = it->second->code;
      }
      return hash | uint64_t(uint32_t(it->second->preprocessed_hash) | 1u) << 32;
   }

   // Returns the patched version of the bound shader, created on first use (null if it can't be patched). Pixel shaders are patched as
   // "pixel_shader_patch", from their replacement file when there is one, as in Core's "scene_motion_vectors.h". Everything else is patched
   // from Core's copy of the bytecode. The caches need no lock, as only the immediate context's draws get here (see "OnDrawOrDispatch").
   template <typename T>
   static T* GetMotionVectorShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, uint8_t pixel_shader_patch = PIXEL_SHADER_MOTION_VECTORS)
   {
      constexpr bool vertex = std::is_same_v<T, ID3D11VertexShader>;
      auto& gd = GetGameDeviceData(device_data);
      std::vector<uint8_t> replacement;
      uint64_t key = hash;
      if constexpr (!vertex)
      {
         key = PixelShaderKey(hash, &replacement);
      }
      auto& shaders = [&]() -> auto&
      {
         if constexpr (vertex)
            return gd.mv_vertex_shaders;
         else
            return gd.mv_pixel_shaders[pixel_shader_patch];
      }();
      if (const auto it = shaders.find(key); it != shaders.end())
         return it->second.get();
      const auto patch_pixel_shader = [&](const uint8_t* code, size_t code_size, std::string* error)
      {
         switch (pixel_shader_patch)
         {
         case PIXEL_SHADER_MOTION_VECTORS:
            return MotionVectorPatch::PatchPixelShader(code, code_size, MotionVectorPatches::layout, error);
         // No mask here, as AMD's FSR manual says that the masks are for content without motion vectors
         case PIXEL_SHADER_BLENDED:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error, /* targets_only */ false);
         default:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode(pixel_shader_patch - PIXEL_SHADER_MASK), error, /* targets_only */ false);
         }
      };
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      bool not_scene = false; // A vertex shader that doesn't project with a camera (the 2D sprites) is refused without a warning
      if (replacement.empty())
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            // Patch on top of the shader as it was created (with the clamps of "PatchShaderBytecodeSync"), as the pipeline cache keeps the
            // original bytecode
            const auto sync_patched = device_data.patch_context.GetShaderData(hash);
            const auto* code = (sync_patched ? sync_patched->code.data() : static_cast<const uint8_t*>(desc->code));
            const size_t code_size = (sync_patched ? sync_patched->code.size() : desc->code_size);
            if constexpr (vertex)
            {
               // Only the shaders of the world (MatViewProj) and the effects (uWorldViewProj) project. The sprites are already in screen
               // space.
               com_ptr<ID3D11ShaderReflection> reflection;
               const auto uses = [&](const char* name)
               {
                  D3D11_SHADER_VARIABLE_DESC variable_desc;
                  return SUCCEEDED(reflection->GetVariableByName(name)->GetDesc(&variable_desc)) && (variable_desc.uFlags & D3D_SVF_USED) != 0;
               };
               if (!Shader::d3d_reflect || FAILED(Shader::d3d_reflect(code, code_size, IID_PPV_ARGS(&reflection))) || (!uses("MatViewProj") && !uses("uWorldViewProj")))
               {
                  error = "no camera";
                  not_scene = true;
               }
               else
               {
                  patched = MotionVectorPatch::PatchVertexShader(code, code_size, MotionVectorPatches::layout, &error);
                  if (hash == UBER_VS)
                  {
                     for (size_t i = 0; i < gd.uber_read_sizes.size(); i++)
                     {
                        gd.uber_read_sizes[i] = DXBC::ConstantBufferBytes(code, code_size, MotionVectorPatches::previous_slots[i].first);
                     }
                  }
               }
            }
            else
            {
               patched = patch_pixel_shader(code, code_size, &error);
            }
         }
      }
      else
      {
         patched = patch_pixel_shader(replacement.data(), replacement.size(), &error);
      }
      com_ptr<T> shader;
      if (!patched.empty())
      {
         HRESULT hr = E_FAIL;
         if constexpr (vertex)
         {
            hr = native_device->CreateVertexShader(patched.data(), patched.size(), nullptr, &shader);
         }
         else
         {
            hr = native_device->CreatePixelShader(patched.data(), patched.size(), nullptr, &shader);
         }
         if (FAILED(hr))
         {
            error = std::format("create 0x{:08X}", uint32_t(hr));
         }
      }
      // Log the failures in every build (for bug reports), and every patched shader only in development
      if (!not_scene && (DEVELOPMENT || !shader))
      {
         constexpr const char* pixel_shader_patch_names[] = {"PS", "PS blended", "PS mask"}; // By "PixelShaderPatch", every mask mode last
         const char* const patch_kind = (vertex ? "VS" : pixel_shader_patch_names[std::min<size_t>(pixel_shader_patch, PIXEL_SHADER_MASK)]);
         reshade::log::message(shader ? reshade::log::level::info : reshade::log::level::warning,
            std::format("[P4G MV] {} 0x{:08X}{} {}", patch_kind, hash, (replacement.empty() ? "" : " (replacement)"), shader ? "patched" : error).c_str());
      }
      return shaders.try_emplace(key, shader).first->second.get();
   }

   // Returns the patched version of the bound vertex shader (null if refused), looked up again only when the game's shader changes
   static ID3D11VertexShader* GetPatchedVertexShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (hash != gd.last_vertex_shader_hash)
      {
         gd.last_vertex_shader = GetMotionVectorShader<ID3D11VertexShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_vertex_shader);
         gd.last_vertex_shader_hash = hash;
      }
      return gd.last_vertex_shader;
   }

   // Returns the patched version of the bound pixel shader (null if refused), looked up again only when its key changes
   static ID3D11PixelShader* GetPatchedPixelShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash, uint8_t pixel_shader_patch)
   {
      auto& last = GetGameDeviceData(device_data).last_pixel_shaders[pixel_shader_patch];
      if (const uint64_t key = PixelShaderKey(hash); key != last.key)
      {
         last.shader = GetMotionVectorShader<ID3D11PixelShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_pixel_shader, pixel_shader_patch);
         last.key = key;
      }
      return last.shader;
   }

   // Classifies the bound blend state into "blend". "opaque" writes color without blending (or with ONE / ZERO), "subtract" can go below 0,
   // and "adds_to_target" keeps the whole target, with any blend operation.
   // "reactive_mode" is ALPHA (SRC_ALPHA / INV_SRC_ALPHA, the states for which "PatchedDraws::OnCreateBlendState" blends the motion vector
   // target), ADDITIVE (SRC_ALPHA / ONE), ADDITIVE_ONE (ONE or INV_DEST_COLOR / ONE), PREMULTIPLIED (ONE / INV_SRC_ALPHA), or none for any
   // other blend.
   static void ClassifyBoundBlend(ID3D11DeviceContext* native_device_context, Persona4GoldenGameDeviceData* gd)
   {
      ID3D11BlendState* const blend_state = gd->bound_states.BlendState(native_device_context);
      if (blend_state == gd->blend.state.get())
         return;
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      if (blend_state)
      {
         blend_state->GetDesc(&blend_desc);
      }
      const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
      gd->blend = {
         .state = blend_state,
         .opaque = rt0_blend.RenderTargetWriteMask != 0 && (!rt0_blend.BlendEnable || (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_ZERO && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD)),
         .subtract = rt0_blend.BlendEnable && (rt0_blend.BlendOp == D3D11_BLEND_OP_SUBTRACT || rt0_blend.BlendOp == D3D11_BLEND_OP_REV_SUBTRACT),
         .adds_to_target = rt0_blend.BlendEnable && rt0_blend.DestBlend == D3D11_BLEND_ONE,
      };
      if (rt0_blend.RenderTargetWriteMask != 0 && rt0_blend.BlendEnable && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD)
      {
         if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            gd->blend.reactive_mode = MotionVectorPatch::ReactiveMode::ALPHA;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_ONE)
         {
            gd->blend.reactive_mode = MotionVectorPatch::ReactiveMode::ADDITIVE;
         }
         else if ((rt0_blend.SrcBlend == D3D11_BLEND_ONE || rt0_blend.SrcBlend == D3D11_BLEND_INV_DEST_COLOR) && rt0_blend.DestBlend == D3D11_BLEND_ONE)
         {
            gd->blend.reactive_mode = MotionVectorPatch::ReactiveMode::ADDITIVE_ONE;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            gd->blend.reactive_mode = MotionVectorPatch::ReactiveMode::PREMULTIPLIED;
         }
      }
   }

   // Binds the jitter buffer at VS "MotionVectorPatches::jitter_slot", once per scene. No game shader reads that slot, and "jitter_bound"
   // is reset if the game binds over it (see "PatchedDraws::OnPushConstantBuffers").
   static void BindJitter(ID3D11DeviceContext* native_device_context, Persona4GoldenGameDeviceData* gd)
   {
      if (std::exchange(gd->bound_states.jitter_bound, true) && gd->bound_states.tracking)
         return;
      ID3D11Buffer* const jitter = gd->jitter_buffer.get();
      native_device_context->VSSetConstantBuffers(MotionVectorPatches::jitter_slot, 1, &jitter);
   }

   // Whether "view" is a view of "resource". The last accepted view is cached in "accepted".
   template <typename View>
   static bool IsViewOf(View* view, ID3D11Resource* resource, View** accepted)
   {
      if (!view || !resource)
         return false;
      if (view == *accepted)
         return true;
      com_ptr<ID3D11Resource> view_resource;
      view->GetResource(&view_resource);
      if (view_resource.get() != resource)
         return false;
      *accepted = view;
      return true;
   }
   // Whether the draw goes into the scene color
   static bool IsSceneColor(Persona4GoldenGameDeviceData* gd, ID3D11RenderTargetView* rtv)
   {
      return IsViewOf(rtv, gd->scene_color.get(), &gd->accepted_rtv);
   }
   // Whether the draw has the scene depth bound
   static bool IsSceneDepth(Persona4GoldenGameDeviceData* gd, ID3D11DepthStencilView* dsv)
   {
      return IsViewOf(dsv, gd->scene_depth.get(), &gd->accepted_dsv);
   }

   // Binds the game's targets (the slots before "MotionVectorPatches::target_slot"), plus "luma_rtv" at "luma_slot" if there is one
   static void BindSceneTargets(ID3D11DeviceContext* native_device_context, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv, uint32_t luma_slot = 0, ID3D11RenderTargetView* luma_rtv = nullptr)
   {
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      for (uint32_t slot = 0; slot < MotionVectorPatches::target_slot; slot++)
      {
         targets[slot] = rtvs[slot].get();
      }
      UINT count = MotionVectorPatches::target_slot;
      if (luma_rtv)
      {
         targets[luma_slot] = luma_rtv;
         count = luma_slot + 1;
      }
      native_device_context->OMSetRenderTargets(count, targets, dsv);
   }

   // Unbinds the motion vector and mask targets a patched draw left bound, for a draw that writes neither, so that their contents never
   // depend on an output its pixel shader doesn't write
   static void UnbindLumaTargets(ID3D11DeviceContext* native_device_context, const Persona4GoldenGameDeviceData& gd, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      const bool motion_vectors_bound = gd.motion_vectors.rtv && rtvs[MotionVectorPatches::target_slot] == gd.motion_vectors.rtv;
      const bool masks_bound = gd.mask_target.rtv && rtvs[MotionVectorPatches::reactive_slot] == gd.mask_target.rtv;
      if (motion_vectors_bound || masks_bound)
      {
         BindSceneTargets(native_device_context, rtvs, dsv);
      }
   }

   // Opens the scene at its first world draw. The color must be an upgraded fp16 target (at the game's render resolution, not the
   // window's), the depth must have the same size, and depth testing must be on. Writes the jitter buffer, clears the motion vector target
   // (to the fill's marker) and the masks, and makes last frame's camera and objects the previous ones.
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!rtvs[0] || !dsv)
         return;
      com_ptr<ID3D11Resource> color_resource;
      rtvs[0]->GetResource(&color_resource);
      com_ptr<ID3D11Texture2D> color;
      if (!color_resource || FAILED(color_resource->QueryInterface(&color)))
         return;
      D3D11_TEXTURE2D_DESC color_desc;
      color->GetDesc(&color_desc);
      uint4 depth_size;
      DXGI_FORMAT depth_format;
      GetResourceInfo(dsv, depth_size, depth_format);
      if (color_desc.SampleDesc.Count != 1 || (color_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && color_desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS) || depth_size.x != color_desc.Width ||
          depth_size.y != color_desc.Height)
         return;
      // A released state's address can come back as another state
      gd.bound_states.ResetDepthTest();
      if (!gd.bound_states.DepthTested(native_device_context))
         return;

      const bool previous_scene = gd.scene_frame == cb_luma_global_settings.FrameIndex - 1;
      gd.scene_open = true;
      gd.scene_frame = cb_luma_global_settings.FrameIndex;
      gd.scene_color = color;
      gd.scene_depth.reset();
      dsv->GetResource(&gd.scene_depth);
      gd.accepted_rtv = nullptr;
      gd.accepted_dsv = nullptr;
      gd.bound_states.jitter_bound = false; // Rewritten (or recreated) below
      gd.masks_written = false;

      // SMAA T2x only jitters right after a resolved frame. The first frame, or one after a gap, is unjittered and seeds the history.
      gd.t2x_phase = gd.t2x_frames.Phase(gd.t2x_active && !g_mv_disable_jitter, cb_luma_global_settings.FrameIndex);
      if (gd.t2x_phase >= 0)
      {
         const float shift = SMAAT2xFrames::JitterShift(gd.t2x_phase);
         gd.jitter = {shift, shift};
      }
      const float2 jitter_ndc = JitterNdc(gd.jitter, color_desc.Width, color_desc.Height);
      const float jitter_constants[4] = {jitter_ndc.x, jitter_ndc.y, 0.f, 0.f};
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.jitter_buffer), jitter_constants, sizeof(jitter_constants)))
      {
         // Don't leave a stale jitter for the scene draws either, none of them is patched this frame
         gd.jitter = {};
         gd.jitter_buffer.reset();
         gd.t2x_phase = -1;
      }

      // The motion of the patched draws is analytic, and R16G16_FLOAT keeps it within 0.05%. The fill reads it back through its UAV.
      constexpr DXGI_FORMAT mv_format = DXGI_FORMAT_R16G16_FLOAT;
      D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {mv_format};
      const bool typed_uav_load = SUCCEEDED(native_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
      const uint2 scene_size = {color_desc.Width, color_desc.Height};
      if (!EnsureTextureViews(native_device, scene_size, mv_format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (typed_uav_load ? D3D11_BIND_UNORDERED_ACCESS : 0u), &gd.motion_vectors))
      {
         gd.ReleaseMotionVectorTargets();
      }
      if (gd.motion_vectors.rtv)
      {
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            gd.mv_fill_pending = gd.motion_vectors.uav && HasShaders(device_data.native_compute_shaders, MOTION_VECTOR_FILL_CS);
         }
         gd.markers_filled = false;
         // Clear to the fill's marker, the largest float16 (see "Includes/MotionVectorFill.hlsl"), or to no motion if the fill can't run
         const FLOAT clear_value = (gd.mv_fill_pending ? 65504.f : 0.f);
         const FLOAT clear[4] = {clear_value, clear_value, 0.f, 0.f};
         native_device_context->ClearRenderTargetView(gd.motion_vectors.rtv.get(), clear);
      }
      // The blended scene draws write the masks, starting from zero
      if (IsReactiveMaskUsed(device_data) && gd.motion_vectors.texture)
      {
         constexpr UINT mask_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         if (EnsureTextureViews(native_device, scene_size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.mask_target) &&
             EnsureTextureViews(native_device, scene_size, DXGI_FORMAT_R8_UNORM, mask_flags, &gd.reactive_mask) && EnsureTextureViews(native_device, scene_size, DXGI_FORMAT_R8_UNORM, mask_flags, &gd.transparency_mask))
         {
            const FLOAT zero[4] = {};
            native_device_context->ClearRenderTargetView(gd.mask_target.rtv.get(), zero);
         }
         else
         {
            gd.ReleaseMasks();
         }
      }

      // Last frame's camera and objects become the previous ones, unless there were frames without a scene in between (menus, videos,
      // loading). The camera is only taken while the scene of its frame is open.
      gd.previous_camera = (previous_scene ? gd.camera : nullptr);
      gd.camera.reset();
#if DEVELOPMENT
      gd.mv_stats.tiebreak_collisions = PatchedDraws::CountTieBreakCollisions(gd.mv_objects.Current(), [](const auto& a, const auto& b)
         { return PatchedDraws::SameBytes(a.params, b.params) && PatchedDraws::SameBytes(a.joints, b.joints); });
#endif
      gd.mv_objects.EndFrame(previous_scene);
   }

   // Writes the previous jointMatrices of a matched skinned object into our structured buffer, viewed as the game's view ("game_view")
   // views its own. Returns null on failure.
   static ID3D11ShaderResourceView* WritePreviousJoints(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, Persona4GoldenGameDeviceData* gd, const std::vector<uint8_t>& joints, ID3D11ShaderResourceView* game_view)
   {
      D3D11_BUFFER_DESC desc = {};
      if (gd->previous_joints)
      {
         gd->previous_joints->GetDesc(&desc);
      }
      if (desc.ByteWidth != joints.size() || gd->previous_joints_game_view.get() != game_view)
      {
         gd->previous_joints.reset();
         gd->previous_joints_srv.reset();
         gd->previous_joints_game_view.reset();
         desc = {
            .ByteWidth = UINT(joints.size()),
            .Usage = D3D11_USAGE_DYNAMIC,
            .BindFlags = D3D11_BIND_SHADER_RESOURCE,
            .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
            .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
            .StructureByteStride = JOINT_STRIDE,
         };
         D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
         game_view->GetDesc(&view_desc);
         if (FAILED(native_device->CreateBuffer(&desc, nullptr, &gd->previous_joints)) || FAILED(native_device->CreateShaderResourceView(gd->previous_joints.get(), &view_desc, &gd->previous_joints_srv)))
         {
            gd->previous_joints.reset();
            gd->previous_joints_srv.reset();
            return nullptr;
         }
         gd->previous_joints_game_view = game_view;
      }
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (FAILED(native_device_context->Map(gd->previous_joints.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         return nullptr;
      std::memcpy(mapped.pData, joints.data(), joints.size());
      native_device_context->Unmap(gd->previous_joints.get(), 0);
      return gd->previous_joints_srv.get();
   }

   // Draws a world draw (the uber vertex shader into the scene color and depth, with the frame camera's MatViewProj) with the patched
   // shaders, which write the motion vector target ("target_slot") and read the previous frame's globalParam ("previous_slots").
   // A draw that matches one of last frame (by draw key, then by the nearest MatTransform) reads that draw's globalParam, and its
   // jointMatrices if skinned. Otherwise it reads its own globalParam with last frame's MatViewProj (camera motion only).
   // Returns false if it can't draw it, which then goes to "DrawWithJitter".
   static bool DrawWithMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (original_shader_hashes.vertex_shaders[0] != UBER_VS)
         return false;
      // Only the scene color may be bound, besides the motion vector or mask target that the last draws left bound
      for (UINT slot = 1; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         if (rtvs[slot] && (slot != MotionVectorPatches::target_slot || rtvs[slot] != gd.motion_vectors.rtv) && (slot != MotionVectorPatches::reactive_slot || rtvs[slot] != gd.mask_target.rtv))
            return false;
      }
      if (!gd.motion_vectors.rtv || !gd.jitter_buffer || cmd_list_data.pipeline_state_original_pixel_shader.handle == 0 || !IsSceneColor(&gd, rtvs[0].get()) || !IsSceneDepth(&gd, dsv) || !gd.bound_states.DepthTested(native_device_context))
         return false;
      ClassifyBoundBlend(native_device_context, &gd);
      // Alpha blended draws write their own motion vectors too, weighted by their alpha, so that opaque texels move with the draw and empty
      // ones keep what's behind them. Draws with other blends, or that write no color, keep what's behind them everywhere.
      const bool alpha_blended = g_mv_alpha_enable && gd.blend.reactive_mode == MotionVectorPatch::ReactiveMode::ALPHA;
      if (!gd.blend.opaque && !alpha_blended)
         return false;
      ID3D11VertexShader* const vertex_shader = GetPatchedVertexShader(native_device, cmd_list_data, device_data, UBER_VS);
      if (!vertex_shader)
         return false;
      ID3D11PixelShader* const pixel_shader = GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], (alpha_blended ? PIXEL_SHADER_BLENDED : PIXEL_SHADER_MOTION_VECTORS));
      if (!pixel_shader)
      {
#if DEVELOPMENT
         gd.mv_stats.refused_ps++;
#endif
         return false;
      }
      ID3D11Buffer* const object_buffer = gd.bound_states.ObjectBuffer(native_device_context);
      if (!object_buffer)
         return false;
      com_ptr<ID3D11ShaderResourceView> resources[MotionVectorPatches::resource_slots];
      native_device_context->VSGetShaderResources(0, MotionVectorPatches::resource_slots, &resources[0]);
      const bool skinned = resources[JOINTS_SLOT] != nullptr;

      // The CPU copies of the draw's globalParam and joints, null until the first upload after their buffer was registered
      Persona4GoldenGameDeviceData::ConstantsCopy params;
      Persona4GoldenGameDeviceData::ConstantsCopy joints;
      {
         const std::lock_guard lock(gd.mv_constants_mutex);
         params = gd.mv_constants.Snapshot(gd.mv_constants.Register(object_buffer));
         com_ptr<ID3D11Resource> joints_resource;
         com_ptr<ID3D11Buffer> joints_buffer;
         if (skinned)
         {
            resources[JOINTS_SLOT]->GetResource(&joints_resource);
         }
         if (joints_resource && SUCCEEDED(joints_resource->QueryInterface(&joints_buffer)))
         {
            joints = gd.mv_constants.Snapshot(gd.mv_constants.Register(joints_buffer.get()));
         }
      }
      if (!params || params->size() < OBJECT_CONSTANTS_SIZE)
         return false;

      // The frame camera is the MatViewProj of the first world draw with a perspective, which means that clip w (the 4th column, with row
      // vectors) depends on the position
      const auto* const view_projection = reinterpret_cast<const float*>(params->data());
      if (!gd.camera)
      {
         if (std::abs(view_projection[3]) + std::abs(view_projection[7]) + std::abs(view_projection[11]) >= 0.5f)
         {
            gd.camera = params;
         }
#if DEVELOPMENT
         else
         {
            gd.mv_stats.flat_cameras++;
         }
#endif
      }
      // The draws of another view would take the wrong previous camera. We compare with a tolerance, as the draws of one view can round
      // differently.
      const auto same_view = [&]()
      {
         if (params == gd.camera)
            return true;
         const auto* const camera = reinterpret_cast<const float*>(gd.camera->data());
         for (size_t i = 0; i < VIEW_PROJECTION_SIZE / sizeof(float); i++)
         {
            if (!(std::abs(view_projection[i] - camera[i]) <= 1e-5f * (std::max)(1.f, std::abs(camera[i]))))
               return false;
         }
         return true;
      };
      if (!gd.camera || !same_view())
      {
#if DEVELOPMENT
         gd.mv_stats.other_view++;
#endif
         return false;
      }

      // An alpha blended draw blends its motion vector with what's under it. Texels that no opaque draw wrote still hold the fill's marker
      // (65504), which the blend would turn into a huge motion, so they get their camera motion first. The fill reads the depth, so no
      // target can be bound.
      // Opaque draws after it that write no motion vectors keep that camera motion instead of their own depth's (see "mv.stale_draws").
      if (alpha_blended && gd.mv_fill_pending && !std::exchange(gd.markers_filled, true))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         FillMotionVectors(native_device, native_device_context, device_data, /*finished*/ false);
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
      }

      // The draw key is made of the pixel shader, buffers, arguments (without the instance count) and alpha blending. Objects that share it
      // are told apart by their MatTransform.
      const DrawDispatchData& draw_data = last_draw_dispatch_data;
      UINT vertex_offset = 0;
      UINT index_offset = 0;
      ID3D11Buffer* const vertex_buffer = gd.bound_states.VertexBuffer(native_device_context, &vertex_offset);
      ID3D11Buffer* const index_buffer = gd.bound_states.IndexBuffer(native_device_context, &index_offset);
      uint64_t key = 0;
      for (const uint64_t value : {uint64_t(original_shader_hashes.pixel_shaders[0]), reinterpret_cast<uint64_t>(vertex_buffer), uint64_t(vertex_offset), reinterpret_cast<uint64_t>(index_buffer), uint64_t(index_offset),
              uint64_t(draw_data.index_count), uint64_t(draw_data.first_index), uint64_t(uint32_t(draw_data.vertex_offset)), uint64_t(draw_data.vertex_count), uint64_t(alpha_blended)})
      {
         HashCombine(key, value);
      }
      const PatchedDraws::ObjectTransform transform = PatchedDraws::ReadRowVectorTransform(params->data() + VIEW_PROJECTION_SIZE);
      const Persona4GoldenGameDeviceData::MotionVectorObject* const match = gd.mv_objects.FindNearest(key, transform, [&](const auto& candidate)
         { return candidate.params->size() == params->size() && (candidate.joints != nullptr) == (joints != nullptr); });

      // The second run reads the globalParam and joints of the match, or this draw's globalParam with last frame's camera. On the first
      // frame there's neither, so it reads the current values and the motion is zero.
      const std::vector<uint8_t>* uploads[std::size(MotionVectorPatches::previous_slots)] = {};
      ID3D11ShaderResourceView* previous_resources[MotionVectorPatches::resource_slots] = {};
      bool has_resources = false; // Non skinned draws bind none, so their slots stay null
      for (UINT slot = 0; slot < MotionVectorPatches::resource_slots; slot++)
      {
         previous_resources[slot] = resources[slot].get();
         has_resources |= previous_resources[slot] != nullptr;
      }
      if (match)
      {
         uploads[0] = match->params.get();
         if (joints && match->joints->size() == joints->size())
         {
            if (ID3D11ShaderResourceView* const previous_joints = WritePreviousJoints(native_device, native_device_context, &gd, *match->joints, resources[JOINTS_SLOT].get()))
            {
               previous_resources[JOINTS_SLOT] = previous_joints;
#if DEVELOPMENT
               gd.mv_stats.skinned_matched++;
#endif
            }
         }
      }
      else if (gd.previous_camera)
      {
         gd.unmatched_constants.assign(params->begin(), params->end());
         std::memcpy(gd.unmatched_constants.data(), gd.previous_camera->data(), VIEW_PROJECTION_SIZE);
         uploads[0] = &gd.unmatched_constants;
      }
#if DEVELOPMENT
      gd.mv_stats.matched += match != nullptr;
      gd.mv_stats.unmatched += match == nullptr;
#endif
      gd.mv_objects.Push(key, {.transform = transform, .params = params, .joints = joints});

      ID3D11Buffer* const current[] = {object_buffer};
      gd.mv_previous_constants.Bind(native_device, native_device_context, MotionVectorPatches::previous_slots, uploads, current, "P4G", gd.uber_read_sizes);
      BindJitter(native_device_context, &gd);
      if (has_resources)
      {
         native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, previous_resources);
      }
      // We leave these bound after the draw (they are set directly, bypassing Core's state tracking). The next draws of the game either
      // bind their own targets and shaders, are motion vector draws too, or unbind them (see "UnbindLumaTargets").
      if (rtvs[MotionVectorPatches::target_slot] != gd.motion_vectors.rtv || rtvs[MotionVectorPatches::reactive_slot])
      {
         BindSceneTargets(native_device_context, rtvs, dsv, MotionVectorPatches::target_slot, gd.motion_vectors.rtv.get());
      }
      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &gd.bound_vertex_shader);
      PatchedDraws::BindPatchedShader(native_device_context, pixel_shader, &gd.bound_pixel_shader);

      draw();

      if (has_resources)
      {
         ID3D11ShaderResourceView* const null_resources[MotionVectorPatches::resource_slots] = {};
         native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, null_resources);
      }
#if DEVELOPMENT
      gd.mv_stats.draws++;
      gd.mv_stats.alpha_draws += alpha_blended;
#endif
      return true;
   }

   // Draws a scene draw without motion vectors, only jittered by its patched vertex shader. Every draw that is depth tested against the
   // scene needs the same jitter, as jittered and unjittered depths of the same surface fail each other's test. The blended draws into the
   // scene color also write the masks for FSR, Luma TAA and XeSS. Returns false if it can't, and the draw then runs untouched.
   static bool DrawWithJitter(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.jitter_buffer || !IsSceneDepth(&gd, dsv) || !gd.bound_states.DepthTested(native_device_context))
         return false;
      ID3D11VertexShader* const vertex_shader = GetPatchedVertexShader(native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
      if (!vertex_shader)
      {
#if DEVELOPMENT
         gd.mv_stats.refused_vs++;
#endif
         return false;
      }
      const uint32_t pixel_shader_hash = original_shader_hashes.pixel_shaders[0];
      std::optional<MotionVectorPatch::ReactiveMode> reactive_mode;
      // A blended mesh that writes depth is a surface (it gets its camera motion from its own depth), so it isn't reactive. The effects
      // always are.
      if (IsReactiveMaskUsed(device_data) && gd.mask_target.rtv && cmd_list_data.pipeline_state_original_pixel_shader.handle != 0 && IsSceneColor(&gd, rtvs[0].get()) && (pixel_shader_hash == EFFECT_PS || !gd.bound_states.DepthWritten(native_device_context)))
      {
         ClassifyBoundBlend(native_device_context, &gd);
         reactive_mode = gd.blend.reactive_mode;
      }
      ID3D11PixelShader* const mask_pixel_shader = (reactive_mode ? GetPatchedPixelShader(native_device, cmd_list_data, device_data, pixel_shader_hash, uint8_t(PIXEL_SHADER_MASK + uint8_t(*reactive_mode))) : nullptr);
#if DEVELOPMENT
      gd.mv_stats.refused_ps += reactive_mode && !mask_pixel_shader;
#endif

      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &gd.bound_vertex_shader);
      BindJitter(native_device_context, &gd);
      if (mask_pixel_shader)
      {
         PatchedDraws::BindPatchedShader(native_device_context, mask_pixel_shader, &gd.bound_pixel_shader);
         if (rtvs[MotionVectorPatches::reactive_slot] != gd.mask_target.rtv || rtvs[MotionVectorPatches::target_slot])
         {
            BindSceneTargets(native_device_context, rtvs, dsv, MotionVectorPatches::reactive_slot, gd.mask_target.rtv.get());
         }
#if DEVELOPMENT
         gd.mv_stats.reactive_draws++;
#endif
      }
      else
      {
         PatchedDraws::RestoreGameShader(native_device_context, &gd.bound_pixel_shader);
         UnbindLumaTargets(native_device_context, gd, rtvs, dsv);
      }
      draw();
#if DEVELOPMENT
      gd.mv_stats.jitter_draws++;
#endif
      return true;
   }

   // Writes camera motion, from the scene depth, to the motion vector pixels no patched draw wrote. "finished" is the last fill of the
   // scene, which also makes the masks from what the blended draws wrote. Without masks it has nothing to do if the fill before the first
   // alpha blended draw already replaced every marker.
   // Make sure to cache and restore the state around this, with no target bound (the depth is copied).
   static void FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool finished)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.mv_fill_pending)
         return;
      const bool write_masks = finished && IsReactiveMaskUsed(device_data) && gd.mask_target.srv;
      if (finished)
      {
         gd.mv_fill_pending = false;
         if (gd.markers_filled && !write_masks)
            return;
      }
      ID3D11ShaderResourceView* const depth_srv = CopySceneDepth(native_device, native_device_context, &gd, finished);
      D3D11_TEXTURE2D_DESC mv_desc;
      gd.motion_vectors.texture->GetDesc(&mv_desc);
      if (!depth_srv || GetViewTextureSize(depth_srv) != uint2{mv_desc.Width, mv_desc.Height})
         return;
      // From the current clip space to the previous frame's: previous view projection * inverse(current), with column vectors, in double
      Math::Matrix44D reprojection;
      reprojection.SetIdentity();
      if (gd.camera && gd.previous_camera)
      {
         Math::Matrix44D current = GetRowVectorViewProjection(*gd.camera).GetTransposed();
         current.Invert();
         reprojection = GetRowVectorViewProjection(*gd.previous_camera).GetTransposed() * current;
      }
      const CB::MotionVectorFillConstants constants = {
         .reprojection = reprojection,
         // The same jitter as in the jitter buffer
         .jitter_ndc = JitterNdc(gd.jitter, mv_desc.Width, mv_desc.Height),
         .render_size = {float(mv_desc.Width), float(mv_desc.Height)},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_masks ? 1.f : 0.f),
      };
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const fill_cs = FindShader(device_data.native_compute_shaders, MOTION_VECTOR_FILL_CS);
      if (!fill_cs || !PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.mv_fill_buffer), &constants, sizeof(constants)))
         return;
      ID3D11Buffer* const buffer = gd.mv_fill_buffer.get();
      ID3D11ShaderResourceView* const srvs[2] = {depth_srv, (write_masks ? gd.mask_target.srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[3] = {gd.motion_vectors.uav.get(), (write_masks ? gd.reactive_mask.uav.get() : nullptr), (write_masks ? gd.transparency_mask.uav.get() : nullptr)};
      native_device_context->CSSetConstantBuffers(0, 1, &buffer);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
      native_device_context->CSSetShader(fill_cs, nullptr, 0);
      native_device_context->Dispatch((mv_desc.Width + 7) / 8, (mv_desc.Height + 7) / 8, 1);
      ID3D11UnorderedAccessView* const null_uavs[3] = {};
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(null_uavs)), null_uavs, nullptr);
      gd.mv_fill_frame = cb_luma_global_settings.FrameIndex;
      gd.masks_written = write_masks;
   }

   // Runs DLSS, FSR, XeSS or Luma TAA at native resolution (UPS-1) on the jittered scene canvas, with its depth copy and motion vectors.
   // When it draws ("has_drawn_sr"), Final reads its output ("sr_output_color") in place of the scene. If it fails to draw it stays
   // suppressed until it's picked again, and SMAA takes over.
   // Make sure to cache and restore the state around this, with no target bound (the depth is copied).
   static void DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      D3D11_TEXTURE2D_DESC scene_desc;
      gd.scene_color->GetDesc(&scene_desc);
      // The game's D24S8 takes no shader view, so the upscaler reads its R24G8 copy, at the scene's size (see "OpenScene")
      if (!CopySceneDepth(native_device, native_device_context, &gd, /*finished*/ true))
         return;

      if (EnsureSRTextures(native_device, &device_data, uint2{scene_desc.Width, scene_desc.Height}, std::addressof(gd.sr_output_srv)))
      {
         gd.sr_output_recreated = true; // OUT-4
      }
      // We pass a real exposure and never use the upscalers' auto exposure (EXP-4). The game has no eye adaptation and the canvas is
      // already exposed (1 = paper white), so it's our Exposure setting. Final applies that in linear after the upscaler, so here it's
      // converted to the gamma 2.2 encoding of the canvas.
      const bool exposure_created = !device_data.sr_exposure;
      if (exposure_created)
      {
         const CD3D11_TEXTURE2D_DESC exposure_desc(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE);
         native_device->CreateTexture2D(&exposure_desc, nullptr, &device_data.sr_exposure);
      }
      if (!device_data.sr_output_color || !gd.sr_output_srv || !device_data.sr_exposure)
      {
         device_data.sr_suppressed = true; // Until the upscaler is picked again
         return;
      }
      const bool grade_exposure = GetShaderDefineCompiledNumericalValue(char_ptr_crc32("TONEMAP_TYPE")) >= 1;
      if (const float exposure = (grade_exposure ? std::pow(cb_luma_global_settings.GameSettings.Exposure, 1.f / 2.2f) : 1.f); exposure_created || exposure != device_data.sr_exposure_texture_value)
      {
         native_device_context->UpdateSubresource(device_data.sr_exposure.get(), 0, nullptr, &exposure, sizeof(exposure), sizeof(exposure));
         device_data.sr_exposure_texture_value = exposure;
      }

      // XeSS takes its responsive pixel mask from context creation on, so every draw then passes one (the last scene's if the fill skipped this one's)
      const bool xess_reactive_mask = device_data.sr_type == SR::Type::XeSS && IsReactiveMaskUsed(device_data) && gd.reactive_mask.texture;
      const SR::SettingsData settings_data = {
         .output_width = scene_desc.Width,
         .output_height = scene_desc.Height,
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         // The scene canvas before Final is fp16 and gamma encoded (1 = paper white), with additive draws above 1
         .hdr = true,
         // The motion vectors are UV deltas from the current to the previous position, without jitter
         .mvs_x_scale = float(scene_desc.Width),
         .mvs_y_scale = float(scene_desc.Height),
         .auto_exposure = false,
         .exposure_texture = true,
         .reactive_mask = xess_reactive_mask,
         .render_preset = dlss_render_preset, // PRE-2
      };
      const SR::SuperResolutionImpl::DrawData draw_data = {
         .reset = device_data.force_reset_sr,
         .output_recreated = gd.sr_output_recreated,
         .output_color = device_data.sr_output_color.get(),
         .source_color = gd.scene_color.get(),
         .motion_vectors = gd.motion_vectors.texture.get(),
         .depth_buffer = gd.depth_copy.get(),
         .exposure = device_data.sr_exposure.get(),
         .bias_mask = ((gd.masks_written || xess_reactive_mask) ? gd.reactive_mask.texture.get() : nullptr),
         .transparency_alpha = (gd.masks_written ? gd.transparency_mask.texture.get() : nullptr),
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         // The jitter as we applied it (pixels, +y down)
         .jitter_x = gd.jitter[0],
         .jitter_y = gd.jitter[1],
         // FSR needs a field of view on every frame, also without a camera
         .vert_fov = float(60.0 * M_PI / 180.0),
         .view_space_to_meters = 0.01f, // The game's unit is a centimeter
         // FSR, Luma TAA and frame generation need the camera, DLSS ignores it (FCAM-1, FCAM-2)
         .camera = SR::Camera::FromViewProjection(GetRowVectorViewProjection(*gd.camera).GetData(), /*row_vectors*/ true),
      };
      const SRDrawResult result = DrawSR(native_device_context, device_data, settings_data, draw_data);
      if (result == SRDrawResult::SKIPPED)
         return;
      const bool drawn = result != SRDrawResult::FAILED;
      // Go back to SMAA until the upscaler is picked again (BK-2, RST-3)
      device_data.sr_suppressed = !drawn;
      device_data.has_drawn_sr = drawn;
      if (!drawn)
         return;
      gd.sr_output_recreated = false;
      device_data.render_resolution = {float(scene_desc.Width), float(scene_desc.Height)};
#if DEVELOPMENT
      gd.mv_stats.sr_ran++;
#endif
   }

   // Closes the scene, on the immediate context, before the first pass after it (the feedback draws, or Final without them). The scene
   // color, depth and motion vectors are complete at that point, so we fill the camera motion and run the upscaler. The UI's draws come
   // after this, and stay unjittered.
   static void CloseScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.scene_open = false;
      if (!gd.motion_vectors.texture)
         return;
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The motion vectors may be bound as a render target
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      FillMotionVectors(native_device, native_device_context, device_data, /*finished*/ true);
      if (gd.sr_active && gd.camera)
      {
         DrawUpscaler(native_device, native_device_context, device_data);
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

   // Returns the closed scene antialiased (the upscaler's output if it drew this frame, or SMAA of "scene_srv") and sharpened. Returns null
   // with neither, and Final then runs its own FXAA.
   static ID3D11ShaderResourceView* AntialiasScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* scene_srv)
   {
      auto& gd = GetGameDeviceData(device_data);
      ID3D11ShaderResourceView* antialiased_srv = nullptr;
      if (device_data.has_drawn_sr)
      {
         antialiased_srv = gd.sr_output_srv.get();
      }
      else if (g_smaa_enable)
      {
         antialiased_srv = RunSMAA(native_device, native_device_context, device_data, scene_srv);
      }
      return (antialiased_srv ? Sharpen(native_device, native_device_context, device_data, antialiased_srv) : nullptr);
   }

   // Returns the scene target if it's the one bound, once the world draws ran. The game's feedback draws blend the previous frame's Final
   // target (UI included) into it, before Final. The UI can draw a Final target too, but onto another Final target or a target of another
   // size.
   static com_ptr<ID3D11Resource> GetFeedbackScene(ID3D11DeviceContext* native_device_context, const Persona4GoldenGameDeviceData& gd)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv || !gd.scene_depth)
         return nullptr;
      com_ptr<ID3D11Resource> target;
      rtv->GetResource(&target);
      uint4 target_size;
      uint4 depth_size;
      DXGI_FORMAT target_format;
      DXGI_FORMAT depth_format;
      GetResourceInfo(target.get(), target_size, target_format);
      GetResourceInfo(gd.scene_depth.get(), depth_size, depth_format);
      const bool is_scene = target_format == DXGI_FORMAT_R16G16B16A16_FLOAT && target_size.x == depth_size.x && target_size.y == depth_size.y && !gd.IsFinalTarget(target.get());
      return (is_scene ? target : nullptr);
   }

   // Antialiases the scene and writes it back to its target, before the first feedback draw. If we did it after, RCAS would sharpen its own
   // output again every frame (it diverges into noise), and the upscaler would accumulate an unjittered image and the UI with the scene's
   // motion vectors.
   // Returns the view it was written back from (the same image as the scene, until the next draw), or null if nothing was written.
   static ID3D11ShaderResourceView* AntialiasBeforeFeedback(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11Resource* scene)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (gd.antialiased_scene_frame == cb_luma_global_settings.FrameIndex)
         return nullptr;
      if (gd.scene_open)
      {
         CloseScene(native_device, native_device_context, device_data);
      }
      com_ptr<ID3D11ShaderResourceView> scene_srv;
      if (FAILED(native_device->CreateShaderResourceView(scene, nullptr, &scene_srv)))
         return nullptr;
      ID3D11ShaderResourceView* const antialiased_srv = AntialiasScene(native_device, native_device_context, device_data, scene_srv.get());
      if (!antialiased_srv)
         return nullptr;
      com_ptr<ID3D11Resource> antialiased;
      antialiased_srv->GetResource(&antialiased);
      native_device_context->CopyResource(scene, antialiased.get());
      gd.antialiased_scene_frame = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
      gd.mv_stats.feedback_resolves++;
#endif
      return antialiased_srv;
   }

   // Copies the scene as it is under the feedback draw. Returns null if the copy can't be made.
   static ID3D11ShaderResourceView* CopyFeedbackScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, Persona4GoldenGameDeviceData* gd, ID3D11Resource* scene)
   {
      uint4 size;
      DXGI_FORMAT format;
      GetResourceInfo(scene, size, format);
      // "GetFeedbackScene" only takes this format
      if (!EnsureTextureViews(native_device, uint2{size.x, size.y}, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, &gd->feedback_scene))
         return nullptr;
      native_device_context->CopyResource(gd->feedback_scene.texture.get(), scene);
      return gd->feedback_scene.srv.get();
   }

   // Creates Final's second and fourth targets ("feedback_delta" and "vanilla_canvas") at the size of its first, while the feedback runs.
   // Returns the second, or null without them.
   static ID3D11RenderTargetView* EnsureFeedbackTargets(ID3D11Device* native_device, Persona4GoldenGameDeviceData* gd, ID3D11RenderTargetView* final_rtv)
   {
      if (!final_rtv || cb_luma_global_settings.FrameIndex - gd->feedback_frame > 1)
         return nullptr;
      uint4 size;
      DXGI_FORMAT format;
      GetResourceInfo(final_rtv, size, format);
      const uint2 target_size = {size.x, size.y};
      constexpr UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      // The delta is signed, the canvas 0-1
      if (!EnsureTextureViews(native_device, target_size, DXGI_FORMAT_R10G10B10A2_UNORM, bind_flags, &gd->vanilla_canvas) || !EnsureTextureViews(native_device, target_size, DXGI_FORMAT_R16G16B16A16_FLOAT, bind_flags, &gd->feedback_delta))
      {
         gd->feedback_delta = {};
      }
      return gd->feedback_delta.rtv.get();
   }

   // Marks the start of the UI with a copy of Final's target ("rtv") without what the feedback added of the last frame's UI. The game's own
   // target keeps it, as translucent UI is brighter with it.
   static void MarkUIStartWithoutEcho(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11RenderTargetView* rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto& echo = gd.ui_echo;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      com_ptr<ID3D11Resource> resource;
      com_ptr<ID3D11Texture2D> target;
      rtv->GetResource(&resource);
      // Without the feedback the UI has no echo
      if (gd.feedback_frame != frame_index || FAILED(resource->QueryInterface(&target)))
      {
         MarkUIStart(native_device_context, device_data, rtv);
         return;
      }
      D3D11_TEXTURE2D_DESC desc;
      target->GetDesc(&desc);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtv->GetDesc(&rtv_desc);
      if (desc.SampleDesc.Count == 1 && EnsureFrameCopy(native_device, desc, rtv_desc.Format, std::addressof(echo.canvas), std::addressof(echo.canvas_srv)))
      {
         native_device_context->CopyResource(echo.canvas.get(), target.get());
         echo.canvas_frame = frame_index;
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         ID3D11VertexShader* const vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
         ID3D11PixelShader* const ps = FindShader(device_data.native_pixel_shaders, HUDLESS_CANVAS_PS);
         if (echo.ui_echo_frame == frame_index && vs && ps && EnsureFrameCopy(native_device, desc, rtv_desc.Format, std::addressof(echo.hudless), std::addressof(echo.hudless_srv), std::addressof(echo.hudless_rtv)))
         {
            DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
            graphics_state.Cache(native_device_context, device_data.uav_max_count);
            ID3D11ShaderResourceView* const echo_srv = echo.ui_echo.srv.get();
            native_device_context->PSSetShaderResources(1, 1, &echo_srv);
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, vs, ps, echo.canvas_srv.get(), echo.hudless_rtv.get(), desc.Width, desc.Height);
            graphics_state.Restore(native_device_context);
            rtv = echo.hudless_rtv.get();
         }
      }
      MarkUIStart(native_device_context, device_data, rtv);
   }

#if DEVELOPMENT
   // The game's limiter spins on "jl" until the frame's time is over. Without that jump it goes on at once. The game's speed follows the
   // frame time. We compare the bytes every time, so another build of the exe is left alone, and a reloaded add-on can undo its patch.
   static void UpdateFrameRateLimit()
   {
      constexpr uintptr_t LIMITER_RVA = 0x4D2A2B;
      constexpr std::array<uint8_t, 5> LIMITED = {0x48, 0x3B, 0xC3, 0x7C, 0xF5};   // cmp rax, rbx; jl -11
      constexpr std::array<uint8_t, 5> UNLIMITED = {0x48, 0x3B, 0xC3, 0x90, 0x90}; // cmp rax, rbx; nop; nop
      constexpr size_t JUMP_OFFSET = 3;
      auto* const limiter = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + LIMITER_RVA;
      const auto& current = (g_unlock_fps ? LIMITED : UNLIMITED);
      const auto& wanted = (g_unlock_fps ? UNLIMITED : LIMITED);
      if (std::memcmp(limiter, current.data(), current.size()) == 0)
      {
         System::PatchMemory(limiter + JUMP_OFFSET, wanted.data() + JUMP_OFFSET, wanted.size() - JUMP_OFFSET);
      }
   }
#endif

public:
   void OnInit(bool async) override
   {
      // The scene stays gamma encoded (1 = paper white) up to Final's display map, which pre-scales it by the game and UI paper white
      // (UI_DRAW_TYPE 2). The UI then blends on it as in vanilla, and the composition encodes to scRGB.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // For the scene and UI paper white sliders (the UI one needs UI_DRAW_TYPE >= 1 and no OS reference white)
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f;
      default_luma_global_game_settings.Dithering = 1.f;
      // The videos bypass the scene, without AutoHDR they would be flat at paper white
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      // The game's shaders use cbuffer slots 0-4, and the motion vector patch adds b9 and b10 (see "MotionVectorPatches.h")
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      shader_defines_data.append_range(std::vector<ShaderDefineData>{
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clipped reference)\n1 - HDR: per channel smooth Reinhard display map in expanded BT.709; SDR: rolloff to white from 0.8", 1},
      });
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // Core registers the 6 SMAA passes and RCAS. This makes SMAA's predication mask from the scene depth.
      native_shaders_definitions.emplace(DEPTH_EDGES_CS, ShaderDefinition{.file_name = "Luma_P4G_DepthEdges", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // Makes the image without the UI for frame generation
      native_shaders_definitions.emplace(HUDLESS_CANVAS_PS, ShaderDefinition{.file_name = "Luma_P4G_HudlessCanvas", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // Writes camera motion to the motion vector pixels no patched draw wrote, and makes the reactive masks
      native_shaders_definitions.emplace(MOTION_VECTOR_FILL_CS, ShaderDefinition{.file_name = "Luma_P4G_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // The SMAA T2x versions of Core's blending weight and neighborhood blend pixel shaders, and the resolve (see "RunSMAA")
      native_shaders_definitions.emplace(SMAA_T2X_WEIGHTS_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SMAA_T2X_BLEND_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SMAA_T2X_RESOLVE_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});

#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"unlock_fps", &g_unlock_fps}, {"motion_blur", &g_motion_blur}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"sr_reactive_enable", &g_sr_reactive_enable}, {"smaa_predication", &g_smaa_predication}, {"mv_enable", &g_mv_enable}, {"mv_disable_jitter", &g_mv_disable_jitter}, {"mv_force_jitter", &g_mv_force_jitter}, { "mv_alpha_enable",
                               &g_mv_alpha_enable }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, MV_DEBUG_VIEW_OFF, MV_DEBUG_VIEW_FIRST_MASK + 1}, { "motion_blur_length",
                            &g_motion_blur_length,
                            MOTION_BLUR_LENGTH_NORMAL,
                            MOTION_BLUR_LENGTH_SHORT }});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.pred_mask", smaa_pred.texture), MCP_GAME_TEXTURE("smaa.output", smaa_out.texture), MCP_GAME_TEXTURE("scene.depth_copy", depth_copy), MCP_GAME_TEXTURE("mv.velocity", motion_vectors.texture), MCP_GAME_TEXTURE("sr.output", sr_output_srv),
         MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]), MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1]), MCP_GAME_TEXTURE("rcas.output", rcas_out.texture), MCP_GAME_TEXTURE("final.feedback_delta", feedback_delta.texture), MCP_GAME_TEXTURE("final.vanilla_canvas", vanilla_canvas.texture), MCP_GAME_TEXTURE("feedback.scene", feedback_scene.texture), MCP_GAME_TEXTURE("feedback.ui", ui_echo.ui_feedback.texture), MCP_GAME_TEXTURE("final.ui_echo", ui_echo.ui_echo.texture),
         MCP_GAME_TEXTURE("mv.reactive_target", mask_target.texture), MCP_GAME_TEXTURE("mv.reactive", reactive_mask.texture), MCP_GAME_TEXTURE("mv.transparency", transparency_mask.texture)});
#endif
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto* const gd = new Persona4GoldenGameDeviceData;
      device_data.game = gd;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      const auto& mv_stats = gd->last_mv_stats;
      Mcp::RegisterCounters({{"mv.draws", &mv_stats.draws}, {"mv.alpha_draws", &mv_stats.alpha_draws}, {"mv.matched", &mv_stats.matched}, {"mv.unmatched", &mv_stats.unmatched}, {"mv.skinned_matched", &mv_stats.skinned_matched},
                               {"mv.jitter_draws", &mv_stats.jitter_draws}, {"mv.reactive_draws", &mv_stats.reactive_draws}, {"smaa.t2x_resolved", &mv_stats.t2x_resolved}, {"aa.feedback_resolves", &mv_stats.feedback_resolves}, {"feedback.motion_blur_draws", &mv_stats.motion_blur_draws}, {"ui.hidden_draws", &mv_stats.ui_hidden_draws}, {"sprite.floor_draws", &mv_stats.floor_draws}, {"mv.refused_vs", &mv_stats.refused_vs}, {"mv.refused_ps", &mv_stats.refused_ps}, {"mv.other_view", &mv_stats.other_view},
                               {"mv.flat_cameras", &mv_stats.flat_cameras}, {"mv.tiebreak_collisions", &mv_stats.tiebreak_collisions}, {"mv.stale_draws", &mv_stats.stale_draws}, { "sr.ran",
                                  &mv_stats.sr_ran }},
         &device_data);
#endif
   }

#if DEVELOPMENT
   void OnDestroyDeviceData(DeviceData& device_data) override
   {
      Mcp::Unregister(&device_data);
      Game::OnDestroyDeviceData(device_data);
   }
#endif

   // The vanilla UNORM targets clamped the blend source, which the fp16 upgrade drops. We restore that in "effect_f", but keep color above
   // 1 for HDR. The replacement files of the uber shader, "sprite_f" and "movie_frag" clamp themselves.
   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::pixel_shader || uint32_t(shader_hash) != EFFECT_PS)
         return nullptr;
      return DXBC::ClampOutput0(code, &size, DXBC::Output0Clamp::BLEND_INPUT);
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint32_t pixel_shader_hash = uint32_t(original_shader_hashes.pixel_shaders[0]);
      const bool can_draw = original_draw_dispatch_func && *original_draw_dispatch_func;
      // Take the scene depth once a frame, for SMAA's predication, the motion vector fill and "GetFeedbackScene". Final runs with no depth
      // bound, and the depth is cleared after it.
      if (pixel_shader_hash == UBER_PS && !gd.scene_depth)
      {
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
         if (dsv)
         {
            dsv->GetResource(&gd.scene_depth);
         }
      }
      // Close the scene before Final, unless the feedback draws already did (see "AntialiasBeforeFeedback")
      if (pixel_shader_hash == FINAL_PS && gd.scene_open && cmd_list_data.is_primary)
      {
         CloseScene(native_device, native_device_context, device_data);
      }
      // The scene's draws on the immediate context, from its first world draw on. The uber and effect pixel shaders also set
      // "is_custom_pass" (one has a replacement file, the other is patched in place), while the vertex shaders are the game's.
      else if (gd.mv_active && (gd.scene_open || (pixel_shader_hash == UBER_PS && gd.scene_frame != cb_luma_global_settings.FrameIndex)) && (!is_custom_pass || pixel_shader_hash == UBER_PS || pixel_shader_hash == EFFECT_PS) &&
               cmd_list_data.is_primary && can_draw && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex)
      {
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         if (!gd.scene_open)
         {
            OpenScene(native_device, native_device_context, device_data, rtvs, dsv.get());
         }
         if (gd.scene_open)
         {
            const bool motion_vectors = DrawWithMotionVectors(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
#if DEVELOPMENT
            if (!motion_vectors && gd.markers_filled && IsSceneDepth(&gd, dsv.get()))
            {
               // "DrawWithMotionVectors" can refuse the draw before classifying its blend
               ClassifyBoundBlend(native_device_context, &gd);
               gd.mv_stats.stale_draws += gd.blend.opaque;
            }
#endif
            const bool jittered = motion_vectors || DrawWithJitter(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jittered ? "jitter" : "unpatched"));
#endif
            if (jittered)
               return DrawOrDispatchOverrideType::Replaced;
            UnbindLumaTargets(native_device_context, gd, rtvs, dsv.get());
         }
      }
      // The other draws of the scene (the in-world sprites, whose replacement file makes them custom passes) don't write Luma's targets
      // either
      else if (gd.mv_active && gd.scene_open && cmd_list_data.is_primary)
      {
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         UnbindLumaTargets(native_device_context, gd, rtvs, dsv.get());
      }
      // This draw runs without patched shaders, so restore the game's if the last patched draw left its own bound
      PatchedDraws::RestoreGameShader(native_device_context, &gd.bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &gd.bound_pixel_shader);

      // Every draw onto a Final target is UI (the HUD, dialogue and menus), besides Final itself, the videos and the clears (UIV-HUI-1,
      // UIV-HUI-4).
      // We keep the game's full screen color layer right after Final (UIV-HUI-2), which is a "sprite_f" draw too. It's depth tested (LESS)
      // and added to or subtracted from the target (SRC_ALPHA / ONE), while the UI's additive sprites have the depth function ALWAYS, and
      // its depth tested ones alpha blend.
      // The dungeons' TV noise comes before that layer, and looks just like UI. So if the last frame had the layer, as many draws as came
      // before it there are still the scene. Any draw after those is UI, even if this frame has no layer.
      if (pixel_shader_hash == SWAPCHAIN_BLIT_PS && can_draw && cmd_list_data.is_primary && IsFrameGenerationOn(device_data))
      {
         com_ptr<ID3D11ShaderResourceView> canvas_srv;
         native_device_context->PSGetShaderResources(0, 1, &canvas_srv);
         com_ptr<ID3D11Resource> canvas;
         if (canvas_srv)
         {
            canvas_srv->GetResource(&canvas);
         }
         if (canvas && gd.IsFinalTarget(canvas.get()))
         {
            // A frame without UI can still have the last one's in the feedback
            com_ptr<ID3D11RenderTargetView> canvas_rtv;
            if (gd.ui_echo.ui_echo_frame == cb_luma_global_settings.FrameIndex && WantsUIStart(device_data) && SUCCEEDED(native_device->CreateRenderTargetView(canvas.get(), nullptr, &canvas_rtv)))
            {
               MarkUIStartWithoutEcho(native_device, native_device_context, device_data, canvas_rtv.get());
            }
            ReplayFinalBlit(native_device_context, device_data, *original_draw_dispatch_func);
         }
      }
      const bool marks_ui_start = cmd_list_data.is_primary && device_data.has_drawn_main_post_processing && WantsUIStart(device_data);
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      bool covers_ui_echo = false; // A draw between Final and the UI's start
      const bool finds_color_layer = pixel_shader_hash == SPRITE_PS && gd.color_layer_frame != frame_index && device_data.has_drawn_main_post_processing && IsFrameGenerationOn(device_data);
      if ((g_hide_ui || marks_ui_start || finds_color_layer) && pixel_shader_hash != FINAL_PS && pixel_shader_hash != MOVIE_PS && pixel_shader_hash != CLEAR_PS && pixel_shader_hash != SYSTEM_CLEAR_PS && cmd_list_data.is_primary &&
          (stages & reshade::api::shader_stage::pixel) == reshade::api::shader_stage::pixel)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         com_ptr<ID3D11Resource> target;
         if (rtv)
         {
            rtv->GetResource(&target);
         }
         const auto is_color_layer = [&]()
         {
            if (pixel_shader_hash != SPRITE_PS)
               return false;
            ClassifyBoundBlend(native_device_context, &gd);
            if (!gd.blend.adds_to_target)
               return false;
            D3D11_DEPTH_STENCIL_DESC depth_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
            if (ID3D11DepthStencilState* const depth_state = gd.bound_states.DepthStencilState(native_device_context))
            {
               depth_state->GetDesc(&depth_desc);
            }
            return depth_desc.DepthEnable && depth_desc.DepthFunc == D3D11_COMPARISON_LESS;
         };
         const bool on_final_target = target && gd.IsFinalTarget(target.get());
         const uint32_t draw_index = (on_final_target ? gd.final_target_draws++ : 0);
         if (on_final_target && is_color_layer())
         {
            if (gd.color_layer_frame != frame_index)
            {
               gd.color_layer_frame = frame_index;
               gd.draws_before_color_layer = draw_index;
            }
         }
         else if (on_final_target && (gd.color_layer_frame != frame_index - 1 || draw_index >= gd.draws_before_color_layer))
         {
            if (marks_ui_start)
            {
               MarkUIStartWithoutEcho(native_device, native_device_context, device_data, rtv.get());
            }
            if (g_hide_ui)
            {
#if DEVELOPMENT
               gd.mv_stats.ui_hidden_draws++;
#endif
               return DrawOrDispatchOverrideType::Skip;
            }
         }
         else if (on_final_target)
         {
            covers_ui_echo = gd.ui_echo.ui_echo_frame == frame_index;
         }
      }

      if (pixel_shader_hash == FINAL_PS)
      {
         device_data.has_drawn_main_post_processing = true;
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
         if (rtv)
         {
            com_ptr<ID3D11Resource> target;
            rtv->GetResource(&target);
            if (!gd.IsFinalTarget(target.get()))
            {
               gd.final_targets[gd.next_final_target++ % gd.final_targets.size()] = uint64_t(target.get());
            }
         }
         if (!can_draw)
            return DrawOrDispatchOverrideType::None;
         // Final reads the antialiased scene in place of the scene, unless the scene target already has it, under the feedback draws.
         // CustomData1 makes it skip its FXAA.
         bool antialiased = gd.antialiased_scene_frame == cb_luma_global_settings.FrameIndex;
         com_ptr<ID3D11ShaderResourceView> scene_srv;
         native_device_context->PSGetShaderResources(0, 1, &scene_srv);
         if (!antialiased && scene_srv)
         {
            if (ID3D11ShaderResourceView* const antialiased_srv = AntialiasScene(native_device, native_device_context, device_data, scene_srv.get()))
            {
               native_device_context->PSSetShaderResources(0, 1, &antialiased_srv);
               antialiased = true;
            }
         }
         ID3D11RenderTargetView* const feedback_delta_rtv = EnsureFeedbackTargets(native_device, &gd, rtv.get());
         if (!antialiased && !feedback_delta_rtv)
            return DrawOrDispatchOverrideType::None;
         const bool has_ui_feedback = feedback_delta_rtv && gd.ui_echo.ui_feedback_frame == cb_luma_global_settings.FrameIndex &&
                                      EnsureTextureViews(native_device, GetViewTextureSize(gd.feedback_delta.srv.get()), DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.ui_echo.ui_echo);
         com_ptr<ID3D11ShaderResourceView> game_srv1;
         if (has_ui_feedback)
         {
            native_device_context->PSGetShaderResources(1, 1, &game_srv1);
            ID3D11ShaderResourceView* const ui_feedback_srv = gd.ui_echo.ui_feedback.srv.get();
            native_device_context->PSSetShaderResources(1, 1, &ui_feedback_srv);
            gd.ui_echo.ui_echo_frame = cb_luma_global_settings.FrameIndex;
         }
         if (feedback_delta_rtv)
         {
            // Slot 2 stays empty, as every game blend state max blends FSR's masks there, in red and green only (see
            // "PatchedDraws::OnCreateBlendState")
            ID3D11RenderTargetView* const targets[] = {rtv.get(), feedback_delta_rtv, nullptr, gd.vanilla_canvas.rtv.get(), has_ui_feedback ? gd.ui_echo.ui_echo.rtv.get() : nullptr};
            native_device_context->OMSetRenderTargets(UINT(std::size(targets)), targets, dsv.get());
            gd.feedback_delta_frame = cb_luma_global_settings.FrameIndex;
         }
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, (antialiased ? 1 : 0), has_ui_feedback);
         updated_cbuffers = true;
         (*original_draw_dispatch_func)();
         if (feedback_delta_rtv)
         {
            ID3D11RenderTargetView* const final_rtv = rtv.get();
            native_device_context->OMSetRenderTargets(1, &final_rtv, dsv.get());
         }
         if (has_ui_feedback)
         {
            ID3D11ShaderResourceView* const game_srv1_raw = game_srv1.get();
            native_device_context->PSSetShaderResources(1, 1, &game_srv1_raw);
         }
         ID3D11ShaderResourceView* const scene_srv_raw = scene_srv.get();
         native_device_context->PSSetShaderResources(0, 1, &scene_srv_raw);
         return DrawOrDispatchOverrideType::Replaced;
      }
      // The game's motion blur: before Final, "sprite_f" draws blend the previous frame's Final target (with the UI) into the scene. Luma's
      // changes to that would compound frame over frame, so CustomData1 tells the sprite to take them back out (see
      // "CB::SPRITE_FEEDBACK_PRE_SCALE"). The additive draw also works the blur out by time, or removes it.
      if (pixel_shader_hash == SPRITE_PS)
      {
         // A subtracting sprite (e.g. the evening's color layer) stopped at 0 in the vanilla UNORM target. To get that floor back on fp16
         // we draw it again as black with a MAX blend (see "CB::SPRITE_ZERO_FLOOR").
         ClassifyBoundBlend(native_device_context, &gd);
         if (gd.blend.subtract && can_draw)
         {
            if (!gd.max_blend_state)
            {
               D3D11_BLEND_DESC max_blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
               D3D11_RENDER_TARGET_BLEND_DESC& rt0_max_blend = max_blend_desc.RenderTarget[0];
               rt0_max_blend.BlendEnable = TRUE;
               rt0_max_blend.SrcBlend = D3D11_BLEND_ONE;
               rt0_max_blend.DestBlend = D3D11_BLEND_ONE;
               rt0_max_blend.BlendOp = D3D11_BLEND_OP_MAX;
               rt0_max_blend.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
               native_device->CreateBlendState(&max_blend_desc, &gd.max_blend_state);
            }
            if (!gd.max_blend_state)
               return DrawOrDispatchOverrideType::None;
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 0);
            updated_cbuffers = true;
            (*original_draw_dispatch_func)();
            com_ptr<ID3D11BlendState> game_blend_state;
            FLOAT blend_factor[4];
            UINT sample_mask;
            native_device_context->OMGetBlendState(&game_blend_state, blend_factor, &sample_mask);
            native_device_context->OMSetBlendState(gd.max_blend_state.get(), blend_factor, sample_mask);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, CB::SPRITE_ZERO_FLOOR);
            (*original_draw_dispatch_func)();
            native_device_context->OMSetBlendState(game_blend_state.get(), blend_factor, sample_mask);
#if DEVELOPMENT
            gd.mv_stats.floor_draws++;
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
         // An alpha blended sprite (the dungeons' TV noise) covers a part of the UI's echo in the target. Drawn again, it takes the
         // same part out of our copy of the echo, whose alpha keeps the share that's left for the next frame's feedback draw.
         if (covers_ui_echo && can_draw && gd.blend.reactive_mode == MotionVectorPatch::ReactiveMode::ALPHA)
         {
            if (!gd.cover_blend_state)
            {
               D3D11_BLEND_DESC cover_blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
               D3D11_RENDER_TARGET_BLEND_DESC& rt0_cover_blend = cover_blend_desc.RenderTarget[0];
               rt0_cover_blend.BlendEnable = TRUE;
               rt0_cover_blend.SrcBlend = rt0_cover_blend.SrcBlendAlpha = D3D11_BLEND_ZERO;
               rt0_cover_blend.DestBlend = rt0_cover_blend.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
               native_device->CreateBlendState(&cover_blend_desc, &gd.cover_blend_state);
            }
            if (!gd.cover_blend_state)
               return DrawOrDispatchOverrideType::None;
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 0);
            updated_cbuffers = true;
            (*original_draw_dispatch_func)();
            com_ptr<ID3D11RenderTargetView> game_rtv;
            com_ptr<ID3D11DepthStencilView> game_dsv;
            native_device_context->OMGetRenderTargets(1, &game_rtv, &game_dsv);
            ID3D11RenderTargetView* const ui_echo_rtv = gd.ui_echo.ui_echo.rtv.get();
            native_device_context->OMSetRenderTargets(1, &ui_echo_rtv, game_dsv.get());
            com_ptr<ID3D11BlendState> game_blend_state;
            FLOAT blend_factor[4];
            UINT sample_mask;
            native_device_context->OMGetBlendState(&game_blend_state, blend_factor, &sample_mask);
            native_device_context->OMSetBlendState(gd.cover_blend_state.get(), blend_factor, sample_mask);
            (*original_draw_dispatch_func)();
            native_device_context->OMSetBlendState(game_blend_state.get(), blend_factor, sample_mask);
            ID3D11RenderTargetView* const game_rtv_raw = game_rtv.get();
            native_device_context->OMSetRenderTargets(1, &game_rtv_raw, game_dsv.get());
            return DrawOrDispatchOverrideType::Replaced;
         }
         com_ptr<ID3D11ShaderResourceView> srv;
         native_device_context->PSGetShaderResources(0, 1, &srv);
         if (!srv)
            return DrawOrDispatchOverrideType::None;
         com_ptr<ID3D11Resource> texture;
         srv->GetResource(&texture);
         if (gd.IsFinalTarget(texture.get()))
         {
            bool has_delta = false;
            ID3D11ShaderResourceView* scene_copy_srv = nullptr;
            if (const com_ptr<ID3D11Resource> scene = (cmd_list_data.is_primary ? GetFeedbackScene(native_device_context, gd) : nullptr))
            {
               gd.feedback_frame = cb_luma_global_settings.FrameIndex;
               ID3D11ShaderResourceView* const antialiased_srv = AntialiasBeforeFeedback(native_device, native_device_context, device_data, scene.get());
               has_delta = gd.feedback_delta.srv && gd.feedback_delta_frame == cb_luma_global_settings.FrameIndex - 1 && can_draw;
               if (has_delta && gd.blend.reactive_mode == MotionVectorPatch::ReactiveMode::ADDITIVE)
               {
                  scene_copy_srv = (antialiased_srv ? antialiased_srv : CopyFeedbackScene(native_device, native_device_context, &gd, scene.get()));
               }
            }
            // "frame_time_ratio" is the frame time in reference frames. Without Motion Blur it's long enough for the previous frame to be
            // gone.
            const uint32_t feedback_mode = (scene_copy_srv ? CB::SPRITE_FEEDBACK_MOTION_BLUR : (has_delta ? CB::SPRITE_FEEDBACK_DELTA : CB::SPRITE_FEEDBACK_PRE_SCALE));
            const float frame_time_ratio = (g_motion_blur ? gd.frame_time * (g_motion_blur_length == MOTION_BLUR_LENGTH_NORMAL ? 30.f : 60.f) : 1e4f);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, feedback_mode, 0, frame_time_ratio);
            updated_cbuffers = true;
            if (has_delta)
            {
               // Not on the first frame of frame generation, the UI's echo then stays in its image without the UI
               ID3D11ShaderResourceView* const hudless_srv = (scene_copy_srv && gd.ui_echo.canvas_frame == cb_luma_global_settings.FrameIndex - 1 ? GetLastHudlessCanvas(device_data) : nullptr);
               ID3D11ShaderResourceView* const ui_echo_srv = (gd.ui_echo.ui_echo_frame == cb_luma_global_settings.FrameIndex - 1 ? gd.ui_echo.ui_echo.srv.get() : nullptr);
               com_ptr<ID3D11ShaderResourceView> game_srvs[6];
               native_device_context->PSGetShaderResources(1, UINT(std::size(game_srvs)), &game_srvs[0]);
               ID3D11ShaderResourceView* const srvs[] = {gd.feedback_delta.srv.get(), gd.vanilla_canvas.srv.get(), scene_copy_srv, hudless_srv, gd.ui_echo.canvas_srv.get(), ui_echo_srv};
               native_device_context->PSSetShaderResources(1, UINT(std::size(srvs)), srvs);
               (*original_draw_dispatch_func)();
               // Frame generation: the same draw again, with only what the last frame's UI added, into its own target
               auto& echo = gd.ui_echo;
               if (hudless_srv && EnsureTextureViews(native_device, GetViewTextureSize(scene_copy_srv), DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &echo.ui_feedback))
               {
                  com_ptr<ID3D11RenderTargetView> game_rtv;
                  com_ptr<ID3D11DepthStencilView> game_dsv;
                  native_device_context->OMGetRenderTargets(1, &game_rtv, &game_dsv);
                  ID3D11RenderTargetView* const ui_feedback_rtv = echo.ui_feedback.rtv.get();
                  if (std::exchange(echo.ui_feedback_frame, cb_luma_global_settings.FrameIndex) != cb_luma_global_settings.FrameIndex)
                  {
                     constexpr FLOAT black[4] = {};
                     native_device_context->ClearRenderTargetView(ui_feedback_rtv, black);
                  }
                  native_device_context->OMSetRenderTargets(1, &ui_feedback_rtv, nullptr);
                  SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, feedback_mode, 1, frame_time_ratio);
                  (*original_draw_dispatch_func)();
                  ID3D11RenderTargetView* const game_rtv_raw = game_rtv.get();
                  native_device_context->OMSetRenderTargets(1, &game_rtv_raw, game_dsv.get());
               }
               ID3D11ShaderResourceView* const restored_srvs[] = {game_srvs[0].get(), game_srvs[1].get(), game_srvs[2].get(), game_srvs[3].get(), game_srvs[4].get(), game_srvs[5].get()};
               native_device_context->PSSetShaderResources(1, UINT(std::size(restored_srvs)), restored_srvs);
#if DEVELOPMENT
               gd.mv_stats.motion_blur_draws += scene_copy_srv != nullptr;
#endif
               return DrawOrDispatchOverrideType::Replaced;
            }
         }
      }
      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& gd = GetGameDeviceData(device_data);
#if DEVELOPMENT
      gd.last_mv_stats = std::exchange(gd.mv_stats, {});
      UpdateFrameRateLimit();
#endif
      // Smoothed over ~10 frames, clamped against hitches and loading
      const auto now = std::chrono::steady_clock::now();
      gd.frame_time += (std::clamp(std::chrono::duration<float>(now - gd.last_present).count(), 1.f / 1000.f, 1.f / 15.f) - gd.frame_time) * 0.1f;
      gd.last_present = now;
      // A scene that Final didn't close ends here, without the fill
      gd.scene_open = false;
      gd.blend = {};
      gd.final_target_draws = 0;
      // The scene only gets jitter once the upscaler is ready
      gd.jitter = {};
      // The upscaler's history restarts after any frame it didn't draw (menus, loading, or when it was just picked) (BK-1, BK-2, BK-3,
      // RST-3)
      gd.sr_active = LatchSRFrame(device_data);
      if ((gd.sr_active || g_mv_force_jitter) && !g_mv_disable_jitter)
      {
         const SRDrawLock sr = LockSRForDraw(device_data);
         if (g_mv_force_jitter || (sr.implementation && sr.implementation->IsReady(sr.instance_data)))
         {
            gd.jitter = GetSRJitter(device_data, sr.instance_data); // JIT-2/3
         }
      }
      // The mip bias is -1 at native resolution, or 0 with XeSS (MIP-1, MIP-2). Core applies it to the upgraded samplers (see "DllMain").
      SetTextureMipLodBias(nullptr, device_data, (gd.sr_active ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
      // With no upscaler picked Core released its output, so release our view of it too
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         gd.sr_output_srv.reset();
      }
      // SMAA T2x needs the motion vectors and jitter without an upscaler ("OpenScene" picks its phase)
      gd.t2x_phase = -1;
      if (std::exchange(gd.t2x_active, g_smaa_enable && g_smaa_t2x && !gd.sr_active) && !gd.t2x_active)
      {
         gd.t2x_frames.Release();
      }
      const bool mv_was_active = gd.mv_active.exchange(gd.sr_active || gd.t2x_active || g_mv_enable || g_mv_force_jitter);
      if (mv_was_active && !gd.mv_active)
      {
         // The copies stop following the uploads here. Once motion vectors are back, a draw must find no copy (zero motion) until its
         // buffer is uploaded again, instead of a stale one.
         {
            const std::lock_guard lock(gd.mv_constants_mutex);
            gd.mv_constants.ReleaseUploads();
            gd.mv_constants.Restart();
         }
         gd.mv_objects.Reset();
         gd.camera.reset();
         gd.previous_camera.reset();
         // Recreated when motion vectors are back
         gd.ReleaseMotionVectorTargets();
         gd.mv_fill_buffer.reset();
         gd.jitter_buffer.reset();
         gd.bound_states.jitter_bound = false;
         gd.mv_previous_constants = {};
         gd.previous_joints.reset();
         gd.previous_joints_srv.reset();
         gd.previous_joints_game_view.reset();
         gd.scene_color.reset();
      }
      // Nothing reads the masks with DLSS or no upscaler. They are recreated when another upscaler is picked.
      if (gd.mask_target.texture && !IsReactiveMaskUsed(device_data))
      {
         gd.ReleaseMasks();
      }
      // Free the pooled constant copies that nobody holds anymore
      {
         const std::lock_guard lock(gd.mv_constants_mutex);
         gd.mv_constants.TrimPool(gd.mv_active);
      }
#if DEVELOPMENT
      UpdateMVDebugView(device_data, g_mv_debug_view, gd.motion_vectors.texture.get(), true, {gd.reactive_mask.texture.get(), gd.transparency_mask.texture.get()});
#endif
      // Release SMAA's resources once it stops running (turned off, or no 3D scene). The scene depth isn't held past its frame, and its
      // copy is released once neither SMAA nor the motion vectors read it.
      const bool smaa_idle = cb_luma_global_settings.FrameIndex - gd.smaa_frame > IDLE_RELEASE_FRAMES;
      if (gd.cb_smaa_metrics && smaa_idle)
      {
         gd.cb_smaa_metrics.reset();
         gd.cb_pred.reset();
         gd.smaa_pred = {};
         gd.smaa_out = {};
         gd.t2x_frames.Release();
         ReleaseSMAAIntermediates(device_data);
      }
      if (gd.rcas_out.texture && (g_rcas_sharpness <= 0.f || cb_luma_global_settings.FrameIndex - gd.rcas_frame > IDLE_RELEASE_FRAMES))
      {
         gd.rcas_out = {};
      }
      if (cb_luma_global_settings.FrameIndex - gd.feedback_frame > IDLE_RELEASE_FRAMES)
      {
         gd.feedback_delta = {};
         gd.vanilla_canvas = {};
         gd.feedback_scene = {};
      }
      if (gd.ui_echo.canvas && (!IsFrameGenerationOn(device_data) || cb_luma_global_settings.FrameIndex - gd.feedback_frame > IDLE_RELEASE_FRAMES))
      {
         gd.ui_echo = {};
      }
      if (gd.depth_copy && smaa_idle && !gd.mv_active)
      {
         gd.depth_copy.reset();
         gd.depth_copy_srv.reset();
      }
      gd.scene_depth.reset();
   }

   // Called once per DLL load, after "CoreMain" registered the add-on. "OnInit" can run more than once, and registering the same callback
   // again would run it twice per event.
   static void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MotionVectorPatches::target_slot, MotionVectorPatches::reactive_slot, false, true>);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates>);
      reshade::register_event<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates>);
      reshade::register_event<reshade::addon_event::bind_vertex_buffers>(PatchedDraws::OnBindVertexBuffers<GetBoundStates>);
      reshade::register_event<reshade::addon_event::bind_index_buffer>(PatchedDraws::OnBindIndexBuffer<GetBoundStates>);
   }

   static void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MotionVectorPatches::target_slot, MotionVectorPatches::reactive_slot, false, true>);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::unregister_event<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::bind_vertex_buffers>(PatchedDraws::OnBindVertexBuffers<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::bind_index_buffer>(PatchedDraws::OnBindIndexBuffer<GetBoundStates>);
   }

   void LoadConfigs() override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "MotionBlur", g_motion_blur);
      reshade::get_config_value(nullptr, NAME, "MotionBlurLength", g_motion_blur_length);
      g_motion_blur_length = std::clamp(g_motion_blur_length, int(MOTION_BLUR_LENGTH_NORMAL), int(MOTION_BLUR_LENGTH_SHORT));
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;

      ImGui::SeparatorText("Anti-Aliasing");
      // The upscaler (Super Resolution in the Settings tab) replaces SMAA, so this shows as off, but the saved choice is kept (DV-7)
      const bool sr_active = GetGameDeviceData(device_data).sr_active;
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's FXAA with SMAA (works with the game's Anti Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable && !sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();
#if DEVELOPMENT
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      ImGui::Checkbox("SMAA Predication", &g_smaa_predication);
      ImGui::SliderFloat("SMAA Predication Tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f, "%.3f", ImGuiSliderFlags_Logarithmic);
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &gs.ColorGradingIntensity, gs_def.ColorGradingIntensity, 0.f, 1.f, "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Effects");
      DrawSettingCheckbox("Motion Blur", "MotionBlur", &g_motion_blur, true, "The game's motion blur, which leaves a trail behind anything that moves.");
      ImGui::BeginDisabled(!g_motion_blur);
      if (ImGui::Combo("Motion Blur Length", &g_motion_blur_length, "Normal\0Short\0"))
      {
         reshade::set_config_value(nullptr, NAME, "MotionBlurLength", g_motion_blur_length);
      }
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("How long the motion blur trail is. It stays the same at any frame rate.\nNormal: matches the original game at 30 FPS.\nShort: matches the original game at 60 FPS.");
      }
      DrawResetButton<int>(g_motion_blur_length, MOTION_BLUR_LENGTH_SHORT, "MotionBlurLength");
      ImGui::EndDisabled();
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      if (gs.VideoAutoHDREnable > 0.5f)
      {
         DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      }
      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }

#if DEVELOPMENT
      ImGui::SeparatorText("Frame Rate");
      ImGui::Checkbox("Unlock FPS", &g_unlock_fps);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Removes the game's frame rate limit (120 FPS at most). V-Sync still limits it. Some game logic may run too fast at very high\nframe rates. Not saved.");
      }

      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/XeSS/Luma TAA)");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler. The image must not change; the debug view is\nblack with a static camera and lights up only what moves. ReShade.log: patched/refused shaders. Not saved.");
      }
      DrawMVDebugViewCombo(&g_mv_debug_view, {"Reactive Mask", "T&C Mask"});
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      ImGui::Checkbox("MV Disable Jitter", &g_mv_disable_jitter);
      ImGui::Checkbox("MV Alpha Blended", &g_mv_alpha_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Alpha blended scene draws write their own motion vectors, weighted by their alpha (else they keep what's behind them).");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      const auto& stats = GetGameDeviceData(device_data).last_mv_stats;
      ImGui::Text("Last frame: %u motion vector draws (%u alpha blended, %u matched, %u unmatched, %u skinned matched, %u other view, %u stale), %u jitter draws (%u reactive), refused %u VS / %u PS, upscaler ran %u", stats.draws, stats.alpha_draws,
         stats.matched, stats.unmatched, stats.skinned_matched, stats.other_view, stats.stale_draws, stats.jitter_draws, stats.reactive_draws, stats.refused_vs, stats.refused_ps, stats.sr_ran);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Persona 4 Golden\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, 16x anisotropic filtering and frame generation (FSR, DLSS or XeSS).\n"
         "It replaces the game's FXAA with SMAA (with T2x), DLAA, Luma TAA, or FSR 3/4 or XeSS at native resolution.\n"
         "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
         "Thanks to the Luma team and contributors.\n"
         "If you enjoy it, consider donating.");
      ImGui::PopTextWrapPos();

      ImGui::NewLine();
      ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(70, 134, 0, 255));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(70 + 9, 134 + 9, 0, 255));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(70 + 18, 134 + 18, 0, 255));
      static const std::string donation_link = std::string("Buy DristoforColumb a Coffee on ko-fi ") + std::string(ICON_FK_OK);
      if (ImGui::Button(donation_link.c_str()))
      {
         ShellExecuteA(nullptr, "open", "https://ko-fi.com/dristoforcolumb", nullptr, nullptr, SW_SHOWNORMAL);
      }
      ImGui::PopStyleColor(3);

      ImGui::NewLine();
      static const std::string social_link = std::string("Join our \"HDR Den\" Discord ") + std::string(ICON_FK_SEARCH);
      if (ImGui::Button(social_link.c_str()))
      {
         // Unique link for Luma's HDR Den (tracks the origin of people joining); do not share for other purposes.
         static const std::string discord_link = std::string("https://discord.gg/J9fM") + std::string("3EVuEZ");
         ShellExecuteA(nullptr, "open", discord_link.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      static const std::string contributing_link = std::string("Contribute on Github ") + std::string(ICON_FK_FILE_CODE);
      if (ImGui::Button(contributing_link.c_str()))
      {
         ShellExecuteA(nullptr, "open", "https://github.com/Filoppi/Luma-Framework", nullptr, nullptr, SW_SHOWNORMAL);
      }

      ImGui::NewLine();
      ImGui::Text("Build Date: %s %s", __DATE__, __TIME__);

      ImGui::NewLine();
      ImGui::Text("Credits:"
                  "\n\nMain:"
                  "\nDristoforColumb"
                  "\n\nThird Party:"
                  "\nReShade"
                  "\nImGui"
                  "\nRenoDX (HDR tonemap method)"
                  "\nSMAA (Iryoku)"
                  "\nAMD FidelityFX (RCAS + FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Persona 4 Golden Luma mod", "", 1);

      // Upgrade the scene target, the target Final writes and the UI draws on, and the swapchain to fp16. Both targets are R8G8B8A8_UNORM
      // at the render resolution, which can differ from the window's, so we also need the aspect ratio filter. The 2048x2048 shadow map
      // stays 8 bit.
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_unorm,
         reshade::api::format::r8g8b8a8_typeless,
      };
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio;

      // 16x anisotropic filtering, and the upscalers' mip bias (see "OnPresent"). Core only upgrades samplers that are already anisotropic,
      // so we need force_upgrade_linear_samplers for the trilinear ones.
      enable_samplers_upgrade = true; // This can't change after device creation
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

#if DEVELOPMENT
      // The hashes match the CRC32 of the shaders in sysdat.cpk (win/shader)
      forced_shader_names.emplace(FINAL_PS, "Final (FXAA + Contrast)");
      forced_shader_names.emplace(UBER_PS, "Mesh (custom_ps_Prim_Flat)");
      forced_shader_names.emplace(SPRITE_PS, "Sprite");
      forced_shader_names.emplace(0x73C09769, "Swapchain Blit (ps_prim_2d_sys)");
      forced_shader_names.emplace(MOVIE_PS, "Movie");
      forced_shader_names.emplace(EFFECT_PS, "Effect");
      forced_shader_names.emplace(0xC1E8867A, "Shadow Map");
#endif

      game = new Persona4Golden();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      Persona4Golden::UnregisterEvents();
   }

   // "CoreMain" returns false when the add-on didn't register with ReShade, so don't register events either
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Persona4Golden::RegisterEvents();
   }

   return TRUE;
}
