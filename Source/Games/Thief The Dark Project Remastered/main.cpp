#define GAME_THIEF_THE_DARK_PROJECT_REMASTERED 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 0
// Optional sharpening of SMAA's output
#define ENABLE_RCAS 1
// SMAA ULTRA in place of the game's SMAA (see "RunSMAA"); Core registers its 6 passes from "Luma_SMAA_impl.hlsl"
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "Luma_SMAA_impl.hlsl")
#define SMAA_SMOOTH_U_SHAPES 0
// DarkCC draws from Luma's SMAA output when the game's antialiasing is off; the scene draws run with patched shaders
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// The motion vector draws' key (see "DrawWithMotionVectors")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h"
#include "MotionVectorPatches.h"

// The final compose (scene + bloom, game gamma) onto the swapchain, the last scene pass before the HUD. Replaced by the display map.
constexpr uint32_t DARK_CC_COPY_PS = 0xC66EFB06;
constexpr uint32_t DARK_CC_BLOOM_PS = 0x535C810E;
constexpr uint32_t DARK_CC_GAMMA_PS = 0xEC67BBFF;
constexpr uint32_t DARK_CC_BLOOM_GAMMA_PS = 0x9D142AF8;
const ShaderHashesList shader_hashes_DarkCC = {.pixel_shaders = {DARK_CC_COPY_PS, DARK_CC_BLOOM_PS, DARK_CC_GAMMA_PS, DARK_CC_BLOOM_GAMMA_PS}};
// yuvMovieDisplay R / RG: a movie or menu background frame into a 1080p target, which "default" (0x9D7C808A, shared with the UI)
// stretches onto the swapchain
const ShaderHashesList shader_hashes_Video = {.pixel_shaders = {0x15447A94, 0x89812884}};
// The game's SMAA 1x (KEX engineShaders/SMAA, "r_antialiasing" 7), one fullscreen triangle each at output resolution, after the bloom
// chain. The blend reads the scene (t0) and the weights (t1) into a temp target, which the game then
// copies back into the scene.
constexpr uint32_t SMAA_EDGE_DETECTION_PS = 0xC3AEA727;
constexpr uint32_t SMAA_BLENDING_WEIGHTS_PS = 0x859004BB;
constexpr uint32_t SMAA_NEIGHBORHOOD_BLENDING_PS = 0xD589E964;
// The lightmapped world, drawn with the scene depth bound (D24S8, the texture the SSAO reads) and the view space normals at RT1
constexpr uint32_t DARK_WORLD_REP_PS = 0x84F4FA58;
// KEX's Intel ASSAO, replaced by XeGTAO at its first pass: PrepareDepths with the standard depth (the linear depth
// permutations 0xD745B766 and 0x37D574FC stay vanilla). The rest of its chain is skipped: PrepareDepthMip, Generate (Low / Medium /
// High, masked or not), Blur, BlurWide. Its Apply multiplies XeGTAO's visibility into the scene.
constexpr uint32_t SSAO_PREPARE_DEPTHS_PS = 0x7261A809;
constexpr uint32_t SSAO_SKIPPED_PS[] = {0x678A4BD4, 0x5311D752, 0x86C996A2, 0x2EB3AC85, 0x42AFCFDC, 0x4A4356B0, 0x4F4BA8E3, 0x4E6FC0BB, 0xB18C7F06, 0x21200933, 0x5DDDCA0A};
constexpr uint32_t SSAO_APPLY_PS = 0x9D448C4F;
// DarkMD / MM / EMMModel: the world's models, and after DarkCC the HUD's (the light gem, the health shields), which draw with
// HUD_MODEL_PS instead
constexpr uint32_t DARK_MODEL_PS = 0xEE699988;
// Luma's shaders ("native_shaders_definitions")
constexpr uint32_t DEPTH_EDGES_CS = CompileTimeStringHash("Thief Remastered Depth Edges CS");
constexpr uint32_t MOTION_VECTOR_FILL_CS = CompileTimeStringHash("Thief Remastered Motion Vector Fill CS");
constexpr uint32_t XEGTAO_PREFILTER_DEPTHS_CS = CompileTimeStringHash("Thief Remastered XeGTAO Prefilter Depths CS");
constexpr uint32_t XEGTAO_MAIN_PASS_CS = CompileTimeStringHash("Thief Remastered XeGTAO Main Pass CS");
constexpr uint32_t GTVBAO_MAIN_PASS_CS = CompileTimeStringHash("Thief Remastered GT-VBAO Main Pass CS");
constexpr uint32_t XEGTAO_DENOISE_CS = CompileTimeStringHash("Thief Remastered XeGTAO Denoise Pass CS");
constexpr uint32_t XEGTAO_FINAL_DENOISE_CS = CompileTimeStringHash("Thief Remastered XeGTAO Final Denoise Pass CS");
constexpr uint32_t XEGTAO_APPLY_PS = CompileTimeStringHash("Thief Remastered XeGTAO Apply PS");
constexpr uint32_t HUD_MODEL_PS = CompileTimeStringHash("Thief Remastered HUD Model PS");
constexpr uint32_t READBACK_PACK_CS = CompileTimeStringHash("Thief Remastered Readback Pack CS");
constexpr uint32_t SMAA_T2X_WEIGHTS_PS = CompileTimeStringHash("Thief Remastered SMAA T2x Blending Weight Calculation PS");
constexpr uint32_t SMAA_T2X_BLEND_PS = CompileTimeStringHash("Thief Remastered SMAA T2x Neighborhood Blending PS");
constexpr uint32_t SMAA_T2X_RESOLVE_PS = CompileTimeStringHash("Thief Remastered SMAA T2x Resolve PS");
// "XE_GTAO_DEPTH_MIP_LEVELS" in "Includes/XeGTAO.hlsl"
constexpr UINT GTAO_DEPTH_MIP_COUNT = 5;

#if DEVELOPMENT
// Predication from the scene depth, and its plane-deviation tolerance ("Luma_ThiefRemastered_DepthEdges.hlsl")
static bool g_smaa_predication = true;
static float g_smaa_pred_tolerance = 0.02f;
#else
constexpr bool g_smaa_predication = true;
constexpr float g_smaa_pred_tolerance = 0.02f;
#endif
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;      // SMAA T2x, on the motion vector draws' jitter and motion vectors. Off without SMAA, or with an upscaler
static float g_rcas_sharpness = 0.f; // RCAS on SMAA's output, 0 = off
static bool g_hide_ui = false;       // Session-only, never saved (UI-Video-Best-Practices UIV-HUI-3)
static bool g_gtao_enable = true;
static bool g_gtvbao_enable = false; // GT-VBAO's main pass in place of XeGTAO's
#if DEVELOPMENT || TEST
// XeGTAO's calibration knobs, not saved. The powers match ASSAO High's darkest contacts (0.8-0.9x) at the game's own radius,
// on its visibility maps; the native AO is faint, so higher powers read as a stronger effect, not a match.
static float g_gtao_final_value_power = 1.f;
static float g_gtvbao_final_value_power = 0.5f;
static float g_gtao_radius_override = 0.f;        // > 0 replaces the game's EffectRadius (view depth units)
static float g_gtao_thin_occluder_override = 0.f; // The shader's THIN_OCCLUDER_COMPENSATION (0 = the shared default)
#else
constexpr float g_gtao_final_value_power = 1.f;
constexpr float g_gtvbao_final_value_power = 0.5f;
constexpr float g_gtao_radius_override = 0.f;
constexpr float g_gtao_thin_occluder_override = 0.f;
#endif
#if DEVELOPMENT                   // The shader's debug blocks exist in DEVELOPMENT only
static int g_gtao_debug_view = 0; // 0 off, 1 depth gradient, 2 normals, 3 AO x8, 4 edges
#else
constexpr int g_gtao_debug_view = 0;
#endif
// SMAA's and XeGTAO's resources go after this many frames without them (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

// The first scene pass that reads the finished scene: the upscaler runs before it. DarkBloom
// reads it first; with bloom off, the game's SMAA edge detection; with both off, DarkCC.
constexpr uint32_t DARK_BLOOM_PS = 0xA5DA7667;
// The vertex shaders that project with the main view's RenderView (DarkWorldRep / DarkCompositeWorld, DarkMD / MM / EMMModel): the frame
// camera is the cb0 of the first one. A scene draw with another cb0 (another view) gets no motion vectors of its own.
constexpr uint32_t CAMERA_VERTEX_SHADERS[] = {0x236665B4, 0x02A77A1E, 0x663035D1, 0xE6CFA0FA};
// Model draws: DarkParams (cb1) nDrawIndex at byte 28 -> drawCommandsArray (t1, 80 B elements) nTransformStart at byte 72 -> nodesArray
// (t2, 64 B row vector object-to-world matrices)
constexpr size_t DARK_PARAMS_DRAW_INDEX_OFFSET = 28;
constexpr size_t DRAW_COMMAND_STRIDE = 80;
constexpr size_t DRAW_COMMAND_TRANSFORM_START_OFFSET = 72;
constexpr size_t NODE_STRIDE = 64;
// The model vertex shaders' per-frame resources (t1 draw commands, t2 nodes, t3 normal nodes / quaternions / pivots): the second run
// reads last frame's copies
constexpr UINT MODEL_RESOURCES_FIRST_SLOT = 1;
constexpr UINT MODEL_RESOURCES_COUNT = 3;

// A pixel shader's patch: the motion vector target, an alpha blended draw's motion vectors weighted by its alpha
// ("MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS"), or the reactive masks of a blended draw ("PIXEL_SHADER_MASK" plus its
// "MotionVectorPatch::ReactiveMode")
enum PixelShaderPatch : uint8_t
{
   PIXEL_SHADER_MOTION_VECTORS,
   PIXEL_SHADER_BLENDED,
   PIXEL_SHADER_MASK,
};
constexpr size_t PIXEL_SHADER_PATCH_COUNT = PIXEL_SHADER_MASK + size_t(MotionVectorPatch::ReactiveMode::ADDITIVE_ONE) + 1;

#if DEVELOPMENT
static bool g_mv_enable = false;         // Motion vectors without an upscaler
static bool g_mv_disable_jitter = false; // No projection jitter under the upscaler (A/B of jitter-dependent artifacts)
static bool g_mv_force_jitter = false;   // The projection jitter without an upscaler
static bool g_mv_alpha_enable = true;    // Alpha blended scene draws write their own motion vectors (else they keep what's behind them)
static bool g_mv_log_matches = false;    // One-shot: logs one frame's model draws, their node transform and last frame's match
static int g_mv_debug_view = 0;          // Core's debug draw of 1 the motion vector target, 2 the reactive mask (see "OnPresent")
static bool g_sr_reactive_enable = true; // FSR's and Luma TAA's masks from the blended scene draws
// Scale of the blended draws' reactivity (AMD's default is 1). We use 2 because the torch flames are LDR particles (an RGBA8 texture,
// color <= 1), whose additive reactivity x / (1 + x) stays under 0.5; scaled by 2, the 0.5 threshold catches them.
static float g_sr_reactive_scale = 2.f;
static float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9; 0: the scaled reactivity, capped (see "WriteFsrMasks")
#else
constexpr bool g_mv_enable = false;
constexpr bool g_mv_disable_jitter = false;
constexpr bool g_mv_force_jitter = false;
constexpr bool g_mv_alpha_enable = true;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 2.f;
constexpr float g_sr_reactive_threshold = 0.5f;
#endif

struct ThiefRemasteredGameDeviceData final : public GameDeviceData
{
   // The scene depth bound at this frame's first scene draw ("CaptureSceneDepth"), and the predication's view of it
   com_ptr<ID3D11Resource> scene_depth;
   com_ptr<ID3D11ShaderResourceView> scene_depth_srv;
   uint32_t scene_depth_frame = UINT32_MAX;
   // SMAA metrics CB (b1), predication edge-ness and its CB
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   com_ptr<ID3D11Buffer> cb_pred;
   com_ptr<ID3D11Texture2D> tex_pred;
   com_ptr<ID3D11UnorderedAccessView> uav_pred;
   com_ptr<ID3D11ShaderResourceView> srv_pred;
   // SMAA's output while RCAS sharpens it into the game's target
   com_ptr<ID3D11Texture2D> tex_rcas_in;
   com_ptr<ID3D11RenderTargetView> tex_rcas_in_rtv;
   com_ptr<ID3D11ShaderResourceView> tex_rcas_in_srv;
   uint32_t smaa_frame = 0; // The last frame SMAA ran, for "IDLE_RELEASE_FRAMES"
   // SMAA's output that DarkCC composes from while the game's antialiasing is off
   com_ptr<ID3D11Texture2D> tex_smaa_out;
   com_ptr<ID3D11RenderTargetView> tex_smaa_out_rtv;
   com_ptr<ID3D11ShaderResourceView> tex_smaa_out_srv;
   uint32_t smaa_out_frame = 0;
   // SMAA T2x: fixed at present for the next frame like "sr_active". The jitter phase of this frame (-1 without), the antialiased linear
   // frames (this one's and the previous one's by the frame index' parity, the velocity length in alpha) and the last frame resolved.
   bool t2x_active = false;
   int t2x_phase = -1;
   struct T2xFrame
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
   };
   std::array<T2xFrame, 2> t2x_frames;
   uint32_t t2x_frame = UINT32_MAX;
   // The last movie frame's target ("shader_hashes_Video"): Hide UI keeps the draws that stretch it onto the swapchain
   com_ptr<ID3D11Resource> video_target;
   // XeGTAO's normals: RT1 of this frame's first world draw ("CaptureSceneNormals"), and a view of it
   com_ptr<ID3D11Resource> scene_normals;
   com_ptr<ID3D11ShaderResourceView> scene_normals_srv;
   uint32_t scene_normals_frame = UINT32_MAX;
   // XeGTAO ran at this frame's PrepareDepths: the vanilla chain is skipped up to its Apply, which draws "gtao_output"
   bool gtao_chain = false;
   uint32_t gtao_frame = 0; // The last frame XeGTAO ran, for "IDLE_RELEASE_FRAMES"
   // XeGTAO's scratch, at the scene depth's size: the R32F view space depth pyramid, the R8G8 AO and edges ping-pong, the R8 visibility
   com_ptr<ID3D11Texture2D> gtao_depth_mips;
   com_ptr<ID3D11UnorderedAccessView> gtao_depth_mip_uavs[GTAO_DEPTH_MIP_COUNT];
   com_ptr<ID3D11ShaderResourceView> gtao_depth_mips_srv;
   com_ptr<ID3D11UnorderedAccessView> gtao_working_uavs[2];
   com_ptr<ID3D11ShaderResourceView> gtao_working_srvs[2];
   com_ptr<ID3D11Texture2D> gtao_output;
   com_ptr<ID3D11UnorderedAccessView> gtao_output_uav;
   com_ptr<ID3D11ShaderResourceView> gtao_output_srv;
   com_ptr<ID3D11Buffer> gtao_constants;
#if DEVELOPMENT
   // The MCP counters ("ao.*"): this frame's, and the last complete frame's
   struct AOStats
   {
      uint32_t gtao_chains = 0;    // XeGTAO replaced the SSAO
      uint32_t vanilla_chains = 0; // The SSAO's PrepareDepths ran without it (XeGTAO off or unavailable)
   };
   AOStats ao_stats;
   AOStats last_ao_stats;
   // The MCP counters ("aa.*"): this frame's, and the last complete frame's
   struct AAStats
   {
      uint32_t smaa_ran = 0;              // Luma's SMAA replaced the game's blend
      uint32_t smaa_injected = 0;         // Luma's SMAA ran before DarkCC (the game's antialiasing off)
      uint32_t smaa_vanilla_fallback = 0; // The game's blend ran (Luma's SMAA off or unavailable)
      uint32_t smaa_depth_missing = 0;    // Luma's SMAA ran without predication: no usable scene depth this frame
      uint32_t smaa_t2x_resolved = 0;     // Luma's SMAA ran as T2x (with the previous frame, or seeding it)
   };
   AAStats aa_stats;
   AAStats last_aa_stats;
   // The MCP counter "ui.hidden_draws": the draws Hide UI skipped this frame, and in the last complete frame
   uint32_t ui_hidden_draws = 0;
   uint32_t last_ui_hidden_draws = 0;
#endif

   // Super resolution, fixed for the whole frame at present ("LatchSRFrame"), and the projection jitter it takes (pixels, +y down)
   bool sr_active = false;
   std::array<float, 2> jitter = {};
   com_ptr<ID3D11Buffer> jitter_buffer;
   // The upscaler's output view (RCAS's input) and the scene's target view (RCAS's output)
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   com_ptr<ID3D11RenderTargetView> scene_rtv;
   bool sr_output_recreated = false;

   // Motion vectors and jitter this frame: an upscaler is active, or the DEV toggle (set at present)
   std::atomic<bool> mv_active = false;
   // The scene: opened by its first draw (scene color, normals and depth bound), closed before its first post pass ("CloseScene") or
   // at present. Its draws are depth tested against "scene_depth" and draw into "scene_color".
   bool scene_open = false;
   uint32_t scene_frame = UINT32_MAX; // The frame the scene last opened
   com_ptr<ID3D11Texture2D> scene_color;
   // Per-draw lookups kept for the next draw (reset when the scene opens: views and states can be recreated between scenes)
   ID3D11RenderTargetView* accepted_rtv = nullptr; // An RTV of "scene_color"
   ID3D11DepthStencilView* accepted_dsv = nullptr; // A DSV of "scene_depth"
   ID3D11BlendState* blend_state = nullptr;
   bool blend_opaque = true;
   std::optional<MotionVectorPatch::ReactiveMode> reactive_mode; // See "ClassifyBoundBlend"
   // The game's blend and depth stencil states and cb0 as last bound, and whether the jitter buffer is still bound at VS
   // "MotionVectorPatches::jitter_slot"
   PatchedDraws::BoundStates<MotionVectorPatches::object_slot, MotionVectorPatches::jitter_slot> bound_states;

   // Shaders patched on first use, by original hash (null on failure, never erased), and the last ones looked up
   struct VertexShaderInfo
   {
      bool model = false; // Reads drawCommandsArray (t1) and nodesArray (t2)
      // The bytes of cb0 / cb1 it reads ("DXBC::ConstantBufferBytes": the previous frame's copies upload only those)
      std::array<UINT, std::size(MotionVectorPatches::previous_slots)> read_sizes = {};
   };
   std::unordered_map<uint32_t, com_ptr<ID3D11VertexShader>> mv_vertex_shaders;
   std::unordered_map<uint32_t, VertexShaderInfo> mv_vertex_shader_infos;
   std::array<std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>>, PIXEL_SHADER_PATCH_COUNT> mv_pixel_shaders; // By "PixelShaderPatch"
   uint32_t last_vertex_shader_hash = 0;
   ID3D11VertexShader* last_vertex_shader = nullptr;
   VertexShaderInfo last_vertex_shader_info;
   struct LastPixelShader
   {
      uint32_t hash = 0;
      ID3D11PixelShader* shader = nullptr;
   };
   std::array<LastPixelShader, PIXEL_SHADER_PATCH_COUNT> last_pixel_shaders;
   PatchedDraws::BoundShader<ID3D11VertexShader> bound_vertex_shader;
   PatchedDraws::BoundShader<ID3D11PixelShader> bound_pixel_shader;

   // The motion vector target (output sized; alpha blended states blend it by the alpha, every other state writes it unblended, see
   // "PatchedDraws::OnCreateBlendState"), cleared to the fill's marker at the scene start. The UAV is null without typed UAV loads of
   // its format (then no fill). The SRV is SMAA T2x's velocity.
   com_ptr<ID3D11Texture2D> mv_texture;
   com_ptr<ID3D11RenderTargetView> mv_rtv;
   com_ptr<ID3D11UnorderedAccessView> mv_uav;
   com_ptr<ID3D11ShaderResourceView> mv_srv;
   bool mv_fill_pending = false;
   uint32_t mv_fill_frame = UINT32_MAX; // The frame the fill last ran: this one, no marker is left (SMAA T2x's velocity)
   bool markers_filled = false;         // The marker texels got their camera motion before the scene's first alpha blended motion vector draw
   com_ptr<ID3D11Buffer> mv_fill_buffer;
   // FSR's and Luma TAA's masks: what the blended scene draws wrote (x reactive, y transparency & composition, max blended), and the
   // fill's split of it
   com_ptr<ID3D11Texture2D> mask_target;
   com_ptr<ID3D11RenderTargetView> mask_target_rtv;
   com_ptr<ID3D11ShaderResourceView> mask_target_srv;
   com_ptr<ID3D11Texture2D> reactive_mask;
   com_ptr<ID3D11UnorderedAccessView> reactive_mask_uav;
   com_ptr<ID3D11Texture2D> transparency_mask;
   com_ptr<ID3D11UnorderedAccessView> transparency_mask_uav;
   bool masks_written = false; // This scene's fill wrote the masks (for "DrawUpscaler")

   // CPU copies of the buffers the motion vector draws read (cb0 RenderView, cb1 DarkParams, the models' t1 / t2), at every upload.
   // Every call but "MayBeRegistered" under "mv_constants_mutex": a destroyed buffer's release can come from another thread.
   using ConstantsCopy = PatchedDraws::ObjectConstants::Copy;
   std::shared_mutex mv_constants_mutex;
   PatchedDraws::ObjectConstants mv_constants;
   PatchedDraws::PreviousConstants mv_previous_constants;
   // The frame's camera (the main view's RenderView, see "CAMERA_VERTEX_SHADERS") and the previous frame's
   ConstantsCopy camera;
   ConstantsCopy previous_camera;
   // The models' t1-t3 views the motion vector draws bound, by view, and a copy of their buffer taken when the scene closes: last
   // frame's draw commands, nodes and quaternions for this frame's second runs
   struct PreviousResource
   {
      com_ptr<ID3D11ShaderResourceView> game_view;
      com_ptr<ID3D11Buffer> copy;
      com_ptr<ID3D11ShaderResourceView> copy_view;
      uint32_t seen_frame = UINT32_MAX;
      uint32_t copied_frame = UINT32_MAX;
   };
   std::unordered_map<ID3D11ShaderResourceView*, PreviousResource> previous_resources;
   // Model draws by draw key (shaders, buffers, arguments) with their node transform, DarkParams and t1-t3 views (compared only): a
   // draw takes the previous frame's of its key's nearest draw (same object, a frame earlier)
   struct MotionVectorObject
   {
      PatchedDraws::ObjectTransform transform;
      ConstantsCopy params;
      std::array<ID3D11ShaderResourceView*, MODEL_RESOURCES_COUNT> resources = {};
   };
   PatchedDraws::FrameObjects<MotionVectorObject, PatchedDraws::KeyHash> mv_objects;

#if DEVELOPMENT
   // The MCP counters ("mv.*", "sr.*"): this frame's, and the last complete frame's
   struct MVStats
   {
      uint32_t draws = 0;               // Drawn with motion vectors
      uint32_t alpha_draws = 0;         // ... alpha blended, weighted by their alpha
      uint32_t matched = 0;             // ... model draws with last frame's object (object motion)
      uint32_t unmatched = 0;           // ... model draws without (camera motion only)
      uint32_t no_transform = 0;        // ... model draws without a node transform to tell their key's objects apart (draw order)
      uint32_t jitter_draws = 0;        // Drawn jittered only (blended, another view, refused shaders)
      uint32_t reactive_draws = 0;      // ... with the reactive mask
      uint32_t refused_vs = 0;          // Scene draws left untouched: no patched vertex shader
      uint32_t refused_ps = 0;          // Scene draws jittered only: no patched pixel shader (opaque: motion vectors; blended: masks)
      uint32_t other_view = 0;          // Opaque scene draws jittered only: their cb0 isn't the frame camera's
      uint32_t flat_cameras = 0;        // Camera candidates without a perspective
      uint32_t tiebreak_collisions = 0; // See "PatchedDraws::CountTieBreakCollisions"
      uint32_t sr_ran = 0;              // The upscaler drew
      // Opaque scene draws without their own motion vectors after the pre-fill: their texels keep the pre-fill's camera motion
      uint32_t stale_draws = 0;
   };
   MVStats mv_stats;
   MVStats last_mv_stats;
#endif

   void ReleaseMotionVectorTargets()
   {
      mv_texture.reset();
      mv_rtv.reset();
      mv_uav.reset();
      mv_srv.reset();
      ReleaseMasks();
   }
   void ReleaseMasks()
   {
      mask_target.reset();
      mask_target_rtv.reset();
      mask_target_srv.reset();
      reactive_mask.reset();
      reactive_mask_uav.reset();
      transparency_mask.reset();
      transparency_mask_uav.reset();
   }

   void ReleaseRCASInput()
   {
      tex_rcas_in.reset();
      tex_rcas_in_rtv.reset();
      tex_rcas_in_srv.reset();
   }
   void ReleaseSMAAOutput()
   {
      tex_smaa_out.reset();
      tex_smaa_out_rtv.reset();
      tex_smaa_out_srv.reset();
   }
   void ReleasePredication()
   {
      tex_pred.reset();
      uav_pred.reset();
      srv_pred.reset();
   }
   void ReleaseGTAOScratch()
   {
      gtao_depth_mips.reset();
      for (auto& uav : gtao_depth_mip_uavs)
      {
         uav.reset();
      }
      gtao_depth_mips_srv.reset();
      for (size_t i = 0; i < std::size(gtao_working_uavs); i++)
      {
         gtao_working_uavs[i].reset();
         gtao_working_srvs[i].reset();
      }
      gtao_output.reset();
      gtao_output_uav.reset();
      gtao_output_srv.reset();
      gtao_constants.reset();
   }
};

static ThiefRemasteredGameDeviceData& GetGameDeviceData(DeviceData& device_data)
{
   return *static_cast<ThiefRemasteredGameDeviceData*>(device_data.game);
}

// KEX's texture readbacks, all through a staging copy of the texture's desc (CPU read), mapped, its rows
// copied into a buffer sized with the game's own format (4 bytes per pixel for every format we upgrade):
// - "kexRHIRenderTargetD3D11" +0x20 (the save thumbnail) and "kexRHIStateD3D11" +0xA8 (the bound target) size the rows with the bytes
//   per pixel of the texture's current format. Of a texture we upgraded to fp16 they overflowed the buffer (the save crashed): while
//   they read one, "BytesPerPixel" returns 4.
// - "kexRHITextureD3D11" +0x08 sizes them with the game's format already.
// "OverrideCopyResource" packs an upgraded texture's pixels as the vanilla 4 bytes at the start of each staging row for all three.
namespace TextureReadback
{
   using BytesPerPixelFunction = uint32_t (*)(uint32_t format);
   using ReadRenderTargetFunction = void (*)(std::byte* render_target, int32_t index, void* output);
   using ReadStateTargetFunction = void (*)(std::byte* state, void* output);
   MinHook::HookedFunction<BytesPerPixelFunction> bytes_per_pixel;
   MinHook::HookedFunction<ReadRenderTargetFunction> read_render_target;
   MinHook::HookedFunction<ReadStateTargetFunction> read_state_target;
   thread_local bool reading_upgraded_texture = false;

   uint32_t BytesPerPixelDetour(uint32_t format)
   {
      return (reading_upgraded_texture ? 4 : bytes_per_pixel.original(format));
   }

   // Whether Luma changed the format of a KEX render target's texture ("+0x58"): an upgraded texture or an upgraded swapchain's buffer
   bool IsUpgradedTarget(const std::byte* target, const char* reader)
   {
      if (!target)
         return false;
      const uint64_t texture = *reinterpret_cast<const uint64_t*>(target + 0x58);
      bool upgraded = false;
      bool back_buffer = false;
      {
         const std::shared_lock lock_device(s_mutex_device);
         for (DeviceData* device_data : global_devices_data)
         {
            const std::shared_lock lock(device_data->mutex);
            back_buffer |= device_data->back_buffers.contains(texture);
            upgraded |= device_data->resource_upgrades.original_upgraded_resources_formats.contains(texture);
         }
      }
      upgraded |= back_buffer && swapchain_upgrade_type > SwapchainUpgradeType::None;
#if DEVELOPMENT
      if (texture)
      {
         D3D11_TEXTURE2D_DESC desc = {};
         reinterpret_cast<ID3D11Texture2D*>(texture)->GetDesc(&desc);
         reshade::log::message(reshade::log::level::info, std::format("Thief Remastered: {} reads a {}x{} {} texture (upgraded {}, back buffer {})", reader, desc.Width, desc.Height, GetFormatNameSafe(desc.Format), upgraded, back_buffer).c_str());
      }
#endif
      return upgraded;
   }

   void ReadRenderTargetDetour(std::byte* render_target, int32_t index, void* output)
   {
      const std::byte* const target = *reinterpret_cast<std::byte* const*>(render_target + 0x38 + index * sizeof(void*));
      reading_upgraded_texture = IsUpgradedTarget(target, "kexRHIRenderTargetD3D11");
      read_render_target.original(render_target, index, output);
      reading_upgraded_texture = false;
   }

   void ReadStateTargetDetour(std::byte* state, void* output)
   {
      const std::byte* const bound = *reinterpret_cast<std::byte* const*>(state + 0x858);
      reading_upgraded_texture = bound && IsUpgradedTarget(*reinterpret_cast<std::byte* const*>(bound + 0x38), "kexRHIStateD3D11");
      read_state_target.original(state, output);
      reading_upgraded_texture = false;
   }

   // Once per process. Without them (another build) an upgraded texture's readback overflows the game's buffer, as before.
   void Install()
   {
      static const bool installed = []()
      {
         // Inside each reader: GetDesc of the texture, then mov ecx, [rsp+0x80] (its Format); call BytesPerPixel
         // clang-format off
         constexpr std::array<System::BytePattern, 20> render_target_pattern = {{
            0x8B, 0x8C, 0x24, 0x80, 0x00, 0x00, 0x00, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0x0F, 0xAF, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x36
         }};
         constexpr std::array<System::BytePattern, 22> state_target_pattern = {{
            0xFF, 0x50, 0x50, 0x8B, 0x8C, 0x24, 0x80, 0x00, 0x00, 0x00, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0x8B, 0xF8, 0x4C, 0x8D, 0x44, 0x24, 0x40
         }};
         // clang-format on
         const std::vector<std::byte*> render_target_matches = System::ScanModuleForPattern(render_target_pattern);
         const std::vector<std::byte*> state_target_matches = System::ScanModuleForPattern(state_target_pattern);
         if (render_target_matches.size() != 1 || state_target_matches.size() != 1)
            return false;
         const auto call_target = [](std::byte* call)
         { return call + 5 + *reinterpret_cast<const int32_t*>(call + 1); };
         std::byte* const bytes_per_pixel_target = call_target(render_target_matches[0] + 7);
         std::byte* const read_render_target_target = render_target_matches[0] - 0x7B;
         std::byte* const read_state_target_target = state_target_matches[0] - 0x148;
         // add ecx, -2; cmp ecx, 0x59; ja: the DXGI format's switch. mov r11, rsp; mov [r11+0x10], rbx. mov [rsp+0x10], rbx; mov [rsp+0x18], rbp
         constexpr uint8_t bytes_per_pixel_prologue[] = {0x83, 0xC1, 0xFE, 0x83, 0xF9, 0x59, 0x77};
         constexpr uint8_t read_render_target_prologue[] = {0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x10};
         constexpr uint8_t read_state_target_prologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18};
         if (call_target(state_target_matches[0] + 10) != bytes_per_pixel_target || std::memcmp(bytes_per_pixel_target, bytes_per_pixel_prologue, sizeof(bytes_per_pixel_prologue)) != 0 ||
             std::memcmp(read_render_target_target, read_render_target_prologue, sizeof(read_render_target_prologue)) != 0 || std::memcmp(read_state_target_target, read_state_target_prologue, sizeof(read_state_target_prologue)) != 0)
            return false;
         return MinHook::Attach(&bytes_per_pixel, bytes_per_pixel_target, &BytesPerPixelDetour) && MinHook::Attach(&read_render_target, read_render_target_target, &ReadRenderTargetDetour) &&
                MinHook::Attach(&read_state_target, read_state_target_target, &ReadStateTargetDetour);
      }();
      if (!installed)
      {
         reshade::log::message(reshade::log::level::warning, "Thief Remastered: the texture readbacks weren't found, saving can crash with the texture upgrades");
      }
   }

   void Uninstall()
   {
      MinHook::Detach(&read_state_target);
      MinHook::Detach(&read_render_target);
      MinHook::Detach(&bytes_per_pixel);
   }
} // namespace TextureReadback

// Nightdive KEX engine (NewDark renderer), x64, D3D11 RHI only (the Vulkan RHI bypasses ReShade's D3D11 path).
class ThiefTheDarkProjectRemastered final : public Game
{
   // SMAA 1x ULTRA of "scene_srv" (the gamma encoded scene canvas) into "target_rtv" (the game's blend target, or DarkCC's input with the
   // game's antialiasing off): the predication CS, "DrawSMAA", then RCAS, with the game's state restored. False if it didn't draw.
   static bool RunSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* scene_srv, ID3D11RenderTargetView* target_rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 size = GetViewTextureSize(scene_srv);
      if (size.x == 0 || size.y == 0 || GetViewTextureSize(target_rtv) != size)
         return false;

      // "DrawSMAA" looks its passes up with ".at()": a shader reload must not release them mid-chain
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasSMAAShaders(device_data))
         return false;

      bool sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);
      if (sharpen && GetViewTextureSize(gd.tex_rcas_in_srv.get()) != size)
      {
         gd.ReleaseRCASInput();
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         sharpen = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &gd.tex_rcas_in)) && SUCCEEDED(native_device->CreateRenderTargetView(gd.tex_rcas_in.get(), nullptr, &gd.tex_rcas_in_rtv)) &&
                   SUCCEEDED(native_device->CreateShaderResourceView(gd.tex_rcas_in.get(), nullptr, &gd.tex_rcas_in_srv));
      }

      // Predication from this frame's scene depth, which maps 1:1 only at the same size. Plain ULTRA when any input is missing (never
      // scale 2.0 with a null texture)
      auto* const pred_cs = FindShader(device_data.native_compute_shaders, DEPTH_EDGES_CS);
      const bool depth_ready = gd.scene_depth_srv && gd.scene_depth_frame == cb_luma_global_settings.FrameIndex && GetViewTextureSize(gd.scene_depth_srv.get()) == size;
#if DEVELOPMENT
      gd.aa_stats.smaa_depth_missing += g_smaa_predication && !depth_ready;
#endif
      bool predication_ready = g_smaa_predication && pred_cs && depth_ready;
      if (predication_ready)
      {
         const CB::DepthEdgesConstants constants = {.tolerance = g_smaa_pred_tolerance};
         predication_ready = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), &constants, sizeof(constants));
         if (GetViewTextureSize(gd.srv_pred.get()) != size)
         {
            gd.ReleasePredication();
            // Edge-ness in [0,1] (saturated), only tested against SMAA_PREDICATION_THRESHOLD 0.5: 8 bits keep that test
            const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R8_UNORM, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &gd.tex_pred)))
            {
               native_device->CreateUnorderedAccessView(gd.tex_pred.get(), nullptr, &gd.uav_pred);
               native_device->CreateShaderResourceView(gd.tex_pred.get(), nullptr, &gd.srv_pred);
            }
         }
         predication_ready = predication_ready && gd.uav_pred && gd.srv_pred;
      }

      // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the target. It
      // needs this frame's whole motion vectors (the fill ran) at the same size, once per frame (a second SMAA in a frame stays 1x).
      // Without them this frame is 1x and the next one doesn't jitter.
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      ID3D11ShaderResourceView* const velocity_srv = ((gd.t2x_active && gd.mv_fill_frame == frame_index && gd.t2x_frame != frame_index && GetViewTextureSize(gd.mv_srv.get()) == size) ? gd.mv_srv.get() : nullptr);
      ID3D11VertexShader* const copy_vs = (velocity_srv ? FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS")) : nullptr);
      const SMAAT2xPasses t2x_passes = {
         .blending_weight_calculation_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_WEIGHTS_PS),
         .neighborhood_blending_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_BLEND_PS),
         .velocity = velocity_srv,
      };
      ID3D11PixelShader* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, SMAA_T2X_RESOLVE_PS);
      bool t2x = velocity_srv && copy_vs && t2x_passes.blending_weight_calculation_ps && t2x_passes.neighborhood_blending_ps && t2x_resolve_ps;
      const int t2x_current = int(frame_index & 1);
      bool t2x_history = gd.t2x_frames[0].texture && gd.t2x_frame + 1 == frame_index;
      if (t2x && GetViewTextureSize(gd.t2x_frames[0].srv.get()) != size)
      {
         t2x_history = false;
         gd.t2x_frames = {};
         // Linear, past 1 in highlights, with the velocity length in alpha
         const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         for (auto& frame : gd.t2x_frames)
         {
            if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &frame.texture)) || FAILED(native_device->CreateRenderTargetView(frame.texture.get(), nullptr, &frame.rtv)) ||
                FAILED(native_device->CreateShaderResourceView(frame.texture.get(), nullptr, &frame.srv)))
            {
               gd.t2x_frames = {};
               break;
            }
         }
         t2x = gd.t2x_frames[0].texture != nullptr;
      }

      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         // y: T2x's subsample indices for this frame's jitter phase ("OpenScene"), 0 for 1x
         .predication = {(predication_ready ? 2.f : 1.f), ((t2x && gd.t2x_phase >= 0) ? float(gd.t2x_phase + 1) : 0.f), 0.f, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_smaa_metrics), &metrics, sizeof(metrics)))
         return false;

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The depth may still be bound (an SRV of a bound target reads as null)
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      // Unbinding the mask's UAV before "DrawSMAA" is what makes it readable: an SRV of a resource still bound as a UAV reads as null
      if (predication_ready)
      {
         ID3D11ShaderResourceView* const cs_srv = gd.scene_depth_srv.get();
         ID3D11UnorderedAccessView* const cs_uav = gd.uav_pred.get();
         ID3D11Buffer* const cs_cb = gd.cb_pred.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &cs_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &cs_srv);
         native_device_context->CSSetConstantBuffers(0, 1, &cs_cb);
         native_device_context->CSSetShader(pred_cs, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         ID3D11ShaderResourceView* const null_srv = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &null_srv);
      }

      ID3D11RenderTargetView* const smaa_rtv = (sharpen ? gd.tex_rcas_in_rtv.get() : target_rtv);
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames[t2x_current].rtv.get() : smaa_rtv), scene_srv /* neighborhood blend (decodes it) */,
         scene_srv /* edge detection (encoded) */, (predication_ready ? gd.srv_pred.get() : nullptr), gd.cb_smaa_metrics.get(), (t2x ? &t2x_passes : nullptr));
      if (t2x)
      {
         // The resolve: t0 this frame, t1 the previous one or this one again without a history, t2 the motion vectors, t3 the scene (its
         // alpha, see "Luma_SMAA_impl.hlsl"), b1 the metrics, s0 linear and s1 point
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11ShaderResourceView* const resolve_srvs[3] = {gd.t2x_frames[t2x_history ? (t2x_current ^ 1) : t2x_current].srv.get(), velocity_srv, scene_srv};
         native_device_context->PSSetShaderResources(1, UINT(std::size(resolve_srvs)), resolve_srvs);
         ID3D11Buffer* const metrics_buffer = gd.cb_smaa_metrics.get();
         native_device_context->PSSetConstantBuffers(1, 1, &metrics_buffer);
         ID3D11SamplerState* const resolve_samplers[2] = {device_data.sampler_state_linear.get(), device_data.sampler_state_point.get()};
         native_device_context->PSSetSamplers(0, UINT(std::size(resolve_samplers)), resolve_samplers);
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, t2x_resolve_ps, gd.t2x_frames[t2x_current].srv.get(), smaa_rtv, size.x, size.y, false);
         gd.t2x_frame = frame_index;
#if DEVELOPMENT
         gd.aa_stats.smaa_t2x_resolved++;
#endif
      }
      if (sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.tex_rcas_in_srv.get(), target_rtv, g_rcas_sharpness);
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      gd.smaa_frame = cb_luma_global_settings.FrameIndex;
      return true;
   }

   // The scene depth bound at this frame's first scene draw, and an R24 view of it for the SMAA predication and the motion vector fill
   // (kept while it's the same resource)
   static void CaptureSceneDepth(ID3D11Device* native_device, ThiefRemasteredGameDeviceData* gd, ID3D11DepthStencilView* dsv)
   {
      gd->scene_depth_frame = cb_luma_global_settings.FrameIndex;
      com_ptr<ID3D11Resource> depth;
      if (dsv)
      {
         dsv->GetResource(&depth);
      }
      if (depth.get() == gd->scene_depth.get())
         return;
      gd->scene_depth = depth;
      gd->scene_depth_srv.reset();
      // Only a single sampled R24G8 texture with the shader resource bind (the SSAO's view) gets a view
      com_ptr<ID3D11Texture2D> depth_texture;
      if (!depth || FAILED(depth->QueryInterface(&depth_texture)))
         return;
      D3D11_TEXTURE2D_DESC desc;
      depth_texture->GetDesc(&desc);
      if (desc.Format == DXGI_FORMAT_R24G8_TYPELESS && desc.SampleDesc.Count == 1 && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
         native_device->CreateShaderResourceView(depth.get(), &srv_desc, &gd->scene_depth_srv);
      }
   }

   // XeGTAO's normals: RT1 of this frame's first world draw (R8G8B8A8_SNORM view space normals, what the SSAO reads), and a view of it
   // (kept while it's the same resource)
   static void CaptureSceneNormals(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ThiefRemasteredGameDeviceData* gd)
   {
      gd->scene_normals_frame = cb_luma_global_settings.FrameIndex;
      com_ptr<ID3D11RenderTargetView> rtvs[2];
      native_device_context->OMGetRenderTargets(2, &rtvs[0], nullptr);
      com_ptr<ID3D11Resource> normals;
      if (rtvs[1])
      {
         rtvs[1]->GetResource(&normals);
      }
      if (normals.get() == gd->scene_normals.get())
         return;
      gd->scene_normals = normals;
      gd->scene_normals_srv.reset();
      // Only a single sampled texture with the shader resource bind gets a view (with the console MSAA modes the AO stays vanilla)
      com_ptr<ID3D11Texture2D> normals_texture;
      if (!normals || FAILED(normals->QueryInterface(&normals_texture)))
         return;
      D3D11_TEXTURE2D_DESC desc;
      normals_texture->GetDesc(&desc);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtvs[1]->GetDesc(&rtv_desc);
      if (desc.SampleDesc.Count == 1 && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format);
         native_device->CreateShaderResourceView(normals.get(), &srv_desc, &gd->scene_normals_srv);
      }
   }

   // XeGTAO (or GT-VBAO) in place of KEX's ASSAO, at its PrepareDepths draw and on its inputs: t0 the full resolution scene depth, cb0
   // the AO constants (depth unpack, NDC to view, effect radius, rebound at CS b0), and this frame's scene normals. Always at full
   // resolution, into "gtao_output", which the Apply draws. False if it didn't run (the vanilla chain then runs).
   static bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.scene_normals_srv || gd.scene_normals_frame != cb_luma_global_settings.FrameIndex)
         return false;
      // Held through the dispatches so a shader reload can't release them mid-use. The Apply's shader is checked too: without it the
      // skipped chain would leave the Apply nothing to draw.
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data.native_compute_shaders;
      if (!HasShaders(shaders, XEGTAO_PREFILTER_DEPTHS_CS, XEGTAO_MAIN_PASS_CS, XEGTAO_DENOISE_CS, XEGTAO_FINAL_DENOISE_CS) || !HasShaders(device_data.native_pixel_shaders, XEGTAO_APPLY_PS))
         return false;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Buffer> ao_constants;
      native_device_context->PSGetShaderResources(0, 1, &depth_srv);
      native_device_context->PSGetConstantBuffers(0, 1, &ao_constants);
      if (!depth_srv || !ao_constants)
         return false;
      const uint2 size = GetViewTextureSize(depth_srv.get());
      if (size.x == 0 || size.y == 0 || GetViewTextureSize(gd.scene_normals_srv.get()) != size)
         return false;

      if (GetViewTextureSize(gd.gtao_output_srv.get()) != size)
      {
         gd.ReleaseGTAOScratch();
         CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, GTAO_DEPTH_MIP_COUNT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         bool created = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &gd.gtao_depth_mips)) && SUCCEEDED(native_device->CreateShaderResourceView(gd.gtao_depth_mips.get(), nullptr, &gd.gtao_depth_mips_srv));
         for (UINT mip = 0; created && mip < GTAO_DEPTH_MIP_COUNT; mip++)
         {
            const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_TEXTURE2D, desc.Format, mip);
            created = SUCCEEDED(native_device->CreateUnorderedAccessView(gd.gtao_depth_mips.get(), &uav_desc, &gd.gtao_depth_mip_uavs[mip]));
         }
         desc.MipLevels = 1;
         desc.Format = DXGI_FORMAT_R8G8_UNORM;
         for (size_t i = 0; created && i < std::size(gd.gtao_working_uavs); i++)
         {
            com_ptr<ID3D11Texture2D> working;
            created = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &working)) && SUCCEEDED(native_device->CreateUnorderedAccessView(working.get(), nullptr, &gd.gtao_working_uavs[i])) &&
                      SUCCEEDED(native_device->CreateShaderResourceView(working.get(), nullptr, &gd.gtao_working_srvs[i]));
         }
         desc.Format = DXGI_FORMAT_R8_UNORM;
         created = created && SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &gd.gtao_output)) && SUCCEEDED(native_device->CreateUnorderedAccessView(gd.gtao_output.get(), nullptr, &gd.gtao_output_uav)) &&
                   SUCCEEDED(native_device->CreateShaderResourceView(gd.gtao_output.get(), nullptr, &gd.gtao_output_srv));
         if (!created)
         {
            gd.ReleaseGTAOScratch();
            return false;
         }
      }

      // The upscaler accumulates the lit scene the AO multiplies into: the noise cycles and XeGTAO denoises once (Intel's "XeGTAO.h"
      // with TAA). Without it a moving pattern would boil, so it stays frozen and denoises twice. GT-VBAO always denoises twice: its
      // bitmask noise is coarser.
      const bool temporal = gd.sr_active;
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, GTVBAO_MAIN_PASS_CS);
      const bool single_denoise = temporal && !gtvbao;
      const CB::XeGTAOConstants constants = {
         .final_value_power = (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power),
         .radius_override = g_gtao_radius_override,
         .debug_view = float(g_gtao_debug_view),
         .noise_index = (temporal ? float(cb_luma_global_settings.FrameIndex % 64) : 0.f),
         .thin_occluder_compensation = g_gtao_thin_occluder_override,
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.gtao_constants), &constants, sizeof(constants)))
         return false;

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      ID3D11Buffer* const cbs[2] = {ao_constants.get(), gd.gtao_constants.get()};
      native_device_context->CSSetConstantBuffers(0, UINT(std::size(cbs)), cbs);
      ID3D11SamplerState* const point_sampler = device_data.sampler_state_point.get();
      native_device_context->CSSetSamplers(0, 1, &point_sampler);
      // Each pass binds its destination UAV before its source SRVs: D3D11 otherwise nulls an SRV that still aliases the previous pass's
      // bound UAV
      ID3D11ShaderResourceView* const null_srvs[2] = {};
      ID3D11UnorderedAccessView* const null_uavs[GTAO_DEPTH_MIP_COUNT] = {};
      const auto pass = [&](uint32_t shader_name, UINT uav_count, ID3D11UnorderedAccessView* const* uavs, ID3D11ShaderResourceView* const(&srvs)[2], UINT groups_x, UINT groups_y)
      {
         native_device_context->CSSetShaderResources(0, 2, null_srvs);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, uavs, nullptr);
         native_device_context->CSSetShaderResources(0, 2, srvs);
         native_device_context->CSSetShader(FindShader(shaders, shader_name), nullptr, 0);
         native_device_context->Dispatch(groups_x, groups_y, 1);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, null_uavs, nullptr);
      };
      ID3D11UnorderedAccessView* mip_uavs[GTAO_DEPTH_MIP_COUNT];
      for (UINT mip = 0; mip < GTAO_DEPTH_MIP_COUNT; mip++)
      {
         mip_uavs[mip] = gd.gtao_depth_mip_uavs[mip].get();
      }
      ID3D11UnorderedAccessView* const working_uavs[2] = {gd.gtao_working_uavs[0].get(), gd.gtao_working_uavs[1].get()};
      ID3D11UnorderedAccessView* const output_uav = gd.gtao_output_uav.get();
      pass(XEGTAO_PREFILTER_DEPTHS_CS, GTAO_DEPTH_MIP_COUNT, mip_uavs, {depth_srv.get(), nullptr}, (size.x + 15) / 16, (size.y + 15) / 16);
      pass((gtvbao ? GTVBAO_MAIN_PASS_CS : XEGTAO_MAIN_PASS_CS), 1, &working_uavs[0], {gd.gtao_depth_mips_srv.get(), gd.scene_normals_srv.get()}, (size.x + 7) / 8, (size.y + 7) / 8);
      if (!single_denoise)
      {
         pass(XEGTAO_DENOISE_CS, 1, &working_uavs[1], {gd.gtao_working_srvs[0].get(), nullptr}, (size.x + 15) / 16, (size.y + 7) / 8);
      }
      pass(XEGTAO_FINAL_DENOISE_CS, 1, &output_uav, {gd.gtao_working_srvs[single_denoise ? 0 : 1].get(), nullptr}, (size.x + 15) / 16, (size.y + 7) / 8);
#if DEVELOPMENT
      QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), output_uav);
#endif
      compute_state.Restore(native_device_context);
      gd.gtao_frame = cb_luma_global_settings.FrameIndex;
      return true;
   }

   // The projection jitter from pixels (+y down) to NDC (y up)
   static float2 JitterNdc(const std::array<float, 2>& jitter, UINT width, UINT height)
   {
      return {jitter[0] * 2.f / float(width), jitter[1] * -2.f / float(height)};
   }

   // The blended scene draws write the reactive masks for FSR and Luma TAA (DLSS's current presets ignore them)
   static bool IsReactiveMaskUsed(DeviceData& device_data)
   {
      return g_sr_reactive_enable && GetGameDeviceData(device_data).sr_active && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   // The row vector view projection of a RenderView copy (cb0: uProjectionMatrix in rows 0-3, uModelViewMatrix in rows 4-7; the vertex
   // shaders compute clip = position * model view * projection)
   static Math::Matrix44D GetRowVectorViewProjection(const std::vector<uint8_t>& render_view)
   {
      const auto* const rows = reinterpret_cast<const float*>(render_view.data());
      Math::Matrix44D projection;
      Math::Matrix44D model_view;
      for (int i = 0; i < 16; i++)
      {
         projection.GetData()[i] = rows[i];
         model_view.GetData()[i] = rows[16 + i];
      }
      return model_view * projection;
   }

   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game || access != reshade::api::map_access::write_discard || offset != 0 || !data || !*data)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      // Lock free: the Map hooks see every Map of the game, most of them other buffers
      if (!gd.mv_active || !gd.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(gd.mv_constants_mutex);
      gd.mv_constants.OnMap(resource.handle, offset, access, data);
   }

   // Not gated on "mv_active": the present that turns it off can fall between the Map and its Unmap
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

   // The buffers updated with UpdateSubresource rather than mapped (whichever the game uses for its constants and structured buffers)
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

   // A destroyed registered buffer leaves the registry (its address can come back as another buffer, of another size)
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

   // The tracked bindings the "PatchedDraws::BoundStates" events update: the immediate context's
   static auto* GetBoundStates(reshade::api::command_list* cmd_list)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      const CommandListData* const cmd_list_data = cmd_list->get_private_data<CommandListData>();
      return ((device_data && device_data->game && cmd_list_data && cmd_list_data->is_primary) ? &GetGameDeviceData(*device_data).bound_states : nullptr);
   }

   // The bound shader's motion vector version (a pixel shader's: of "pixel_shader_patch"), patched from Core's bytecode copy on first use
   // (null if it can't be). Only the immediate context's draws ask (see "OnDrawOrDispatch"): no lock.
   template <typename T>
   static T* GetMotionVectorShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, uint8_t pixel_shader_patch = PIXEL_SHADER_MOTION_VECTORS)
   {
      constexpr bool vertex = std::is_same_v<T, ID3D11VertexShader>;
      auto& gd = GetGameDeviceData(device_data);
      auto& shaders = [&]() -> auto&
      {
         if constexpr (vertex)
            return gd.mv_vertex_shaders;
         else
            return gd.mv_pixel_shaders[pixel_shader_patch];
      }();
      if (const auto it = shaders.find(hash); it != shaders.end())
         return it->second.get();
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      bool not_scene = false; // A vertex shader that doesn't project with RenderView: refused without a warning
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            const auto* code = static_cast<const uint8_t*>(desc->code);
            if constexpr (vertex)
            {
               // Only the scene's projecting shaders read RenderView's projection (some post vertex shaders bind cb0 as their inline
               // constants)
               com_ptr<ID3D11ShaderReflection> reflection;
               D3D11_SHADER_VARIABLE_DESC projection_desc;
               if (!Shader::d3d_reflect || FAILED(Shader::d3d_reflect(code, desc->code_size, IID_PPV_ARGS(&reflection))) || FAILED(reflection->GetVariableByName("uProjectionMatrix")->GetDesc(&projection_desc)) ||
                   (projection_desc.uFlags & D3D_SVF_USED) == 0)
               {
                  error = "no RenderView projection";
                  not_scene = true;
               }
               else
               {
                  patched = MotionVectorPatch::PatchVertexShader(code, desc->code_size, MotionVectorPatches::layout, &error);
                  D3D11_SHADER_INPUT_BIND_DESC commands_desc;
                  D3D11_SHADER_INPUT_BIND_DESC nodes_desc;
                  ThiefRemasteredGameDeviceData::VertexShaderInfo info = {
                     .model = SUCCEEDED(reflection->GetResourceBindingDescByName("drawCommandsArray", &commands_desc)) && commands_desc.BindPoint == MODEL_RESOURCES_FIRST_SLOT &&
                              SUCCEEDED(reflection->GetResourceBindingDescByName("nodesArray", &nodes_desc)) && nodes_desc.BindPoint == MODEL_RESOURCES_FIRST_SLOT + 1,
                  };
                  for (size_t i = 0; i < info.read_sizes.size(); i++)
                  {
                     info.read_sizes[i] = DXBC::ConstantBufferBytes(code, desc->code_size, MotionVectorPatches::previous_slots[i].first);
                  }
                  gd.mv_vertex_shader_infos[hash] = info;
               }
            }
            else
            {
               switch (pixel_shader_patch)
               {
               case PIXEL_SHADER_MOTION_VECTORS:
                  patched = MotionVectorPatch::PatchPixelShader(code, desc->code_size, MotionVectorPatches::layout, &error);
                  break;
               // No mask: FSR's masks are for content without motion vectors (AMD's FSR manual). Both keep the water's and windows' oDepth.
               case PIXEL_SHADER_BLENDED:
                  patched = MotionVectorPatch::PatchPixelShaderReactive(code, desc->code_size, MotionVectorPatches::layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, &error, /* targets_only */ false);
                  break;
               default:
                  patched = MotionVectorPatch::PatchPixelShaderReactive(code, desc->code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode(pixel_shader_patch - PIXEL_SHADER_MASK), &error, /* targets_only */ false);
                  break;
               }
            }
         }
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
      // Failures in every build (bug reports), every patched shader only in development
      if (!not_scene && (DEVELOPMENT || !shader))
      {
         constexpr const char* pixel_shader_patch_names[] = {"PS", "PS blended", "PS mask"}; // By "PixelShaderPatch", every mask mode last
         const char* const patch_kind = (vertex ? "VS" : pixel_shader_patch_names[std::min<size_t>(pixel_shader_patch, PIXEL_SHADER_MASK)]);
         reshade::log::message(shader ? reshade::log::level::info : reshade::log::level::warning, std::format("[Thief Remastered MV] {} 0x{:08X} {}", patch_kind, hash, shader ? "patched" : error).c_str());
      }
      return shaders.try_emplace(hash, shader).first->second.get();
   }

   // The bound vertex shader's patched version (null if refused) and its "VertexShaderInfo", looked up again only when the game's
   // shader changes
   static ID3D11VertexShader* GetPatchedVertexShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (hash != gd.last_vertex_shader_hash)
      {
         gd.last_vertex_shader = GetMotionVectorShader<ID3D11VertexShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_vertex_shader);
         const auto info = gd.mv_vertex_shader_infos.find(hash);
         gd.last_vertex_shader_info = (info != gd.mv_vertex_shader_infos.end() ? info->second : ThiefRemasteredGameDeviceData::VertexShaderInfo{});
         gd.last_vertex_shader_hash = hash;
      }
      return gd.last_vertex_shader;
   }

   // The bound pixel shader's patched version of a kind, looked up again only when the game's shader changes
   static ID3D11PixelShader* GetPatchedPixelShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash, uint8_t pixel_shader_patch)
   {
      auto& last = GetGameDeviceData(device_data).last_pixel_shaders[pixel_shader_patch];
      if (hash != last.hash)
      {
         last.shader = GetMotionVectorShader<ID3D11PixelShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_pixel_shader, pixel_shader_patch);
         last.hash = hash;
      }
      return last.shader;
   }

   // Classifies the bound blend state (cached in "blend_state"): "blend_opaque" for the motion vectors (blended draws keep the motion
   // vectors of what's behind them, and so do draws that write no color), and "reactive_mode" for the masks: ALPHA (SRC_ALPHA /
   // INV_SRC_ALPHA), ADDITIVE (SRC_ALPHA / ONE), ADDITIVE_ONE (ONE or INV_DEST_COLOR / ONE), PREMULTIPLIED (ONE / INV_SRC_ALPHA), else none
   static void ClassifyBoundBlend(ID3D11DeviceContext* native_device_context, ThiefRemasteredGameDeviceData* gd)
   {
      ID3D11BlendState* const blend_state = gd->bound_states.BlendState(native_device_context);
      if (blend_state == gd->blend_state)
         return;
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      if (blend_state)
      {
         blend_state->GetDesc(&blend_desc);
      }
      const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
      gd->blend_opaque = rt0_blend.RenderTargetWriteMask != 0 && (!rt0_blend.BlendEnable || (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_ZERO && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD));
      gd->reactive_mode.reset();
      if (rt0_blend.RenderTargetWriteMask != 0 && rt0_blend.BlendEnable && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD)
      {
         if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            gd->reactive_mode = MotionVectorPatch::ReactiveMode::ALPHA;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_ONE)
         {
            gd->reactive_mode = MotionVectorPatch::ReactiveMode::ADDITIVE;
         }
         // Screen (INV_DEST_COLOR / ONE: the torch flames' particles) adds like ONE / ONE, scaled by the inverse of what's behind
         else if ((rt0_blend.SrcBlend == D3D11_BLEND_ONE || rt0_blend.SrcBlend == D3D11_BLEND_INV_DEST_COLOR) && rt0_blend.DestBlend == D3D11_BLEND_ONE)
         {
            gd->reactive_mode = MotionVectorPatch::ReactiveMode::ADDITIVE_ONE;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            gd->reactive_mode = MotionVectorPatch::ReactiveMode::PREMULTIPLIED;
         }
      }
      gd->blend_state = blend_state;
   }

   // The jitter buffer at VS "MotionVectorPatches::jitter_slot", bound once per scene (no game shader reads that slot; a game bind over
   // it resets "jitter_bound", see "PatchedDraws::OnPushConstantBuffers")
   static void BindJitter(ID3D11DeviceContext* native_device_context, ThiefRemasteredGameDeviceData* gd)
   {
      if (std::exchange(gd->bound_states.jitter_bound, true) && gd->bound_states.tracking)
         return;
      ID3D11Buffer* const jitter = gd->jitter_buffer.get();
      native_device_context->VSSetConstantBuffers(MotionVectorPatches::jitter_slot, 1, &jitter);
   }

   // Whether "view" is a view of "resource", the last accepted one cached in "accepted"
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
   // A draw into the scene color
   static bool IsSceneColor(ThiefRemasteredGameDeviceData* gd, ID3D11RenderTargetView* rtv)
   {
      return IsViewOf(rtv, gd->scene_color.get(), &gd->accepted_rtv);
   }
   // A draw depth tested against the scene
   static bool IsSceneDepth(ThiefRemasteredGameDeviceData* gd, ID3D11DepthStencilView* dsv)
   {
      return IsViewOf(dsv, gd->scene_depth.get(), &gd->accepted_dsv);
   }

   // The game's targets (the slots before "MotionVectorPatches::target_slot"), plus "luma_rtv" at "luma_slot" when given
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

   // Unbinds the motion vector and mask targets a patched draw left bound, for a draw that writes neither, so their contents never
   // depend on an output its pixel shader doesn't write
   static void UnbindLumaTargets(ID3D11DeviceContext* native_device_context, const ThiefRemasteredGameDeviceData& gd, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      const bool motion_vectors_bound = gd.mv_rtv && rtvs[MotionVectorPatches::target_slot] == gd.mv_rtv;
      const bool masks_bound = gd.mask_target_rtv && rtvs[MotionVectorPatches::reactive_slot] == gd.mask_target_rtv;
      if (!motion_vectors_bound && !masks_bound)
         return;
      BindSceneTargets(native_device_context, rtvs, dsv);
   }

   // The scene's first draw opens it: scene color and normals bound, the color being the upgraded fp16 output sized target, an output
   // sized depth, depth testing on. Writes the jitter buffer, clears the motion vector target to the fill's
   // marker and the masks, and makes last frame's camera and objects the previous ones.
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!rtvs[0] || !rtvs[1] || !dsv)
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
      if (color_desc.Width != UINT(device_data.output_resolution.x) || color_desc.Height != UINT(device_data.output_resolution.y) || color_desc.SampleDesc.Count != 1 ||
          (color_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && color_desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS) || depth_size.x != color_desc.Width || depth_size.y != color_desc.Height)
         return;
      // A released state's address can come back as another state
      gd.bound_states.ResetDepthTest();
      if (!gd.bound_states.DepthTested(native_device_context))
         return;

      const bool previous_scene = gd.scene_frame == cb_luma_global_settings.FrameIndex - 1;
      gd.scene_open = true;
      gd.scene_frame = cb_luma_global_settings.FrameIndex;
      gd.scene_color = color;
      CaptureSceneDepth(native_device, &gd, dsv);
      gd.accepted_rtv = nullptr;
      gd.accepted_dsv = nullptr;
      gd.blend_state = nullptr;
      gd.blend_opaque = true;
      gd.reactive_mode.reset();
      gd.bound_states.jitter_bound = false; // Rewritten (or recreated) below
      gd.masks_written = false;

      // SMAA T2x: the sample offsets (0.25, 0.25) then (-0.25, -0.25) in y down pixels, for "SMAA.hlsl"'s T2x subsample indices 1 and 2
      // (its table read with y up, as SR4). The projection moves the other way. Only right after a resolved frame: the first one, or
      // one after a gap, is unjittered and seeds the history.
      gd.t2x_phase = ((gd.t2x_active && !g_mv_disable_jitter && gd.t2x_frames[0].texture && gd.t2x_frame + 1 == cb_luma_global_settings.FrameIndex) ? int(cb_luma_global_settings.FrameIndex & 1) : -1);
      if (gd.t2x_phase >= 0)
      {
         const float shift = (gd.t2x_phase == 0 ? -0.25f : 0.25f);
         gd.jitter = {shift, shift};
      }
      const float2 jitter_ndc = JitterNdc(gd.jitter, color_desc.Width, color_desc.Height);
      const float jitter_constants[4] = {jitter_ndc.x, jitter_ndc.y, 0.f, 0.f};
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.jitter_buffer), jitter_constants, sizeof(jitter_constants)))
      {
         // No stale jitter on the scene draws either: none of them is patched this frame
         gd.jitter = {};
         gd.jitter_buffer.reset();
         gd.t2x_phase = -1;
      }

      D3D11_TEXTURE2D_DESC mv_desc = {};
      if (gd.mv_texture)
      {
         gd.mv_texture->GetDesc(&mv_desc);
      }
      if (mv_desc.Width != color_desc.Width || mv_desc.Height != color_desc.Height)
      {
         gd.ReleaseMotionVectorTargets();
         // R16G16_FLOAT: the patched draws' motion is analytic, float16 keeps it within 0.05 %. The fill reads it back through its UAV.
         constexpr DXGI_FORMAT mv_format = DXGI_FORMAT_R16G16_FLOAT;
         D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {mv_format};
         const bool typed_uav_load = SUCCEEDED(native_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
         mv_desc = CD3D11_TEXTURE2D_DESC(mv_format, color_desc.Width, color_desc.Height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (typed_uav_load ? D3D11_BIND_UNORDERED_ACCESS : 0u));
         if (SUCCEEDED(native_device->CreateTexture2D(&mv_desc, nullptr, &gd.mv_texture)) && SUCCEEDED(native_device->CreateRenderTargetView(gd.mv_texture.get(), nullptr, &gd.mv_rtv)))
         {
            native_device->CreateShaderResourceView(gd.mv_texture.get(), nullptr, &gd.mv_srv);
            if (typed_uav_load)
            {
               native_device->CreateUnorderedAccessView(gd.mv_texture.get(), nullptr, &gd.mv_uav);
            }
         }
         else
         {
            gd.ReleaseMotionVectorTargets();
         }
      }
      if (gd.mv_rtv)
      {
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            gd.mv_fill_pending = gd.mv_uav && gd.scene_depth_srv && HasShaders(device_data.native_compute_shaders, MOTION_VECTOR_FILL_CS);
         }
         gd.markers_filled = false;
         // The fill's marker: the largest float16 (see "Includes/MotionVectorFill.hlsl"), else no motion
         const FLOAT clear_value = (gd.mv_fill_pending ? 65504.f : 0.f);
         const FLOAT clear[4] = {clear_value, clear_value, 0.f, 0.f};
         native_device_context->ClearRenderTargetView(gd.mv_rtv.get(), clear);
      }
      // The masks: what the blended scene draws write, from zero
      if (IsReactiveMaskUsed(device_data) && gd.mv_texture)
      {
         if (!gd.mask_target_rtv || !gd.reactive_mask_uav || !gd.transparency_mask_uav)
         {
            gd.ReleaseMasks();
            const CD3D11_TEXTURE2D_DESC target_desc(DXGI_FORMAT_R8G8_UNORM, mv_desc.Width, mv_desc.Height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            const CD3D11_TEXTURE2D_DESC mask_desc(DXGI_FORMAT_R8_UNORM, mv_desc.Width, mv_desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(native_device->CreateTexture2D(&target_desc, nullptr, &gd.mask_target)) && SUCCEEDED(native_device->CreateRenderTargetView(gd.mask_target.get(), nullptr, &gd.mask_target_rtv)))
            {
               native_device->CreateShaderResourceView(gd.mask_target.get(), nullptr, &gd.mask_target_srv);
            }
            if (SUCCEEDED(native_device->CreateTexture2D(&mask_desc, nullptr, &gd.reactive_mask)))
            {
               native_device->CreateUnorderedAccessView(gd.reactive_mask.get(), nullptr, &gd.reactive_mask_uav);
            }
            if (SUCCEEDED(native_device->CreateTexture2D(&mask_desc, nullptr, &gd.transparency_mask)))
            {
               native_device->CreateUnorderedAccessView(gd.transparency_mask.get(), nullptr, &gd.transparency_mask_uav);
            }
         }
         if (gd.mask_target_rtv)
         {
            const FLOAT zero[4] = {};
            native_device_context->ClearRenderTargetView(gd.mask_target_rtv.get(), zero);
         }
      }

      // Last frame's camera and objects are the previous ones, unless frames without a scene (menus, videos, loading) came between (the
      // camera is only taken while its frame's scene is open)
      gd.previous_camera = (previous_scene ? gd.camera : nullptr);
      gd.camera.reset();
#if DEVELOPMENT
      gd.mv_stats.tiebreak_collisions = PatchedDraws::CountTieBreakCollisions(gd.mv_objects.Current(), [](const auto& a, const auto& b)
         { return PatchedDraws::SameBytes(a.params, b.params); });
#endif
      gd.mv_objects.EndFrame(previous_scene);
   }

   // An opaque scene draw (into the scene color and depth, with the frame camera's RenderView) with the patched shaders, adding the
   // motion vector target ("target_slot", past the game's) and the previous frame's RenderView and DarkParams ("previous_slots"). A model
   // draw matched to last frame's (draw key, then nearest node transform) also reads last frame's t1-t3 copies. False if it can't (the
   // draw then goes to "DrawWithJitter").
   static bool DrawWithMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      // Only the scene color and normals may be bound, plus the motion vector and mask targets the last draws left bound
      for (UINT slot = 2; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         if (rtvs[slot] && (slot != MotionVectorPatches::target_slot || rtvs[slot] != gd.mv_rtv) && (slot != MotionVectorPatches::reactive_slot || rtvs[slot] != gd.mask_target_rtv))
            return false;
      }
      if (!gd.mv_rtv || !gd.jitter_buffer || cmd_list_data.pipeline_state_original_pixel_shader.handle == 0 || !IsSceneColor(&gd, rtvs[0].get()) || !IsSceneDepth(&gd, dsv) || !gd.bound_states.DepthTested(native_device_context))
         return false;
      ClassifyBoundBlend(native_device_context, &gd);
      // Alpha blended draws (SRC_ALPHA / INV_SRC_ALPHA, the states whose motion vector target "PatchedDraws::OnCreateBlendState" blends)
      // write their own motion vectors too, weighted by their alpha: opaque texels move with the draw, empty ones keep what's behind
      const bool alpha_blended = g_mv_alpha_enable && gd.reactive_mode == MotionVectorPatch::ReactiveMode::ALPHA;
      if (!gd.blend_opaque && !alpha_blended)
         return false;
      const uint32_t vertex_shader_hash = original_shader_hashes.vertex_shaders[0];
      ID3D11VertexShader* const vertex_shader = GetPatchedVertexShader(native_device, cmd_list_data, device_data, vertex_shader_hash);
      if (!vertex_shader)
         return false;
      ID3D11PixelShader* const pixel_shader = GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], (alpha_blended ? PIXEL_SHADER_BLENDED : PIXEL_SHADER_MOTION_VECTORS));
      if (!pixel_shader)
      {
#if DEVELOPMENT
         // A blended draw's refusal is counted by "DrawWithJitter" (its mask patch)
         gd.mv_stats.refused_ps += !alpha_blended;
#endif
         return false;
      }
      ID3D11Buffer* const camera_buffer = gd.bound_states.ObjectBuffer(native_device_context);
      if (!camera_buffer)
         return false;
      const bool model = gd.last_vertex_shader_info.model;
      com_ptr<ID3D11Buffer> params_buffer;
      native_device_context->VSGetConstantBuffers(MotionVectorPatches::previous_slots[1].first, 1, &params_buffer);
      com_ptr<ID3D11ShaderResourceView> resources[MotionVectorPatches::resource_slots];
      native_device_context->VSGetShaderResources(0, MotionVectorPatches::resource_slots, &resources[0]);

      // The CPU copies (null until their buffer's first upload since it was registered): the draw's RenderView, and a model's DarkParams
      // and node transform
      ThiefRemasteredGameDeviceData::ConstantsCopy draw_camera;
      ThiefRemasteredGameDeviceData::ConstantsCopy params;
      // DarkParams' nDrawIndex, -1 without it
      const auto draw_index_of = [](const ThiefRemasteredGameDeviceData::ConstantsCopy& copy)
      {
         int32_t draw_index = -1;
         if (copy && copy->size() >= DARK_PARAMS_DRAW_INDEX_OFFSET + sizeof(draw_index))
         {
            std::memcpy(&draw_index, copy->data() + DARK_PARAMS_DRAW_INDEX_OFFSET, sizeof(draw_index));
         }
         return draw_index;
      };
      PatchedDraws::ObjectTransform transform = {};
      bool has_transform = false;
      {
         const std::lock_guard lock(gd.mv_constants_mutex);
         draw_camera = gd.mv_constants.Snapshot(gd.mv_constants.Register(camera_buffer));
         if (model && params_buffer)
         {
            params = gd.mv_constants.Snapshot(gd.mv_constants.Register(params_buffer.get()));
         }
         // A structured buffer view's latest upload, and the byte its first element starts at
         const auto latest = [&](ID3D11ShaderResourceView* view, size_t stride, uint64_t* first_byte) -> const std::vector<uint8_t>*
         {
            if (!view)
               return nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
            view->GetDesc(&view_desc);
            if (view_desc.ViewDimension != D3D11_SRV_DIMENSION_BUFFER && view_desc.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX)
               return nullptr;
            *first_byte = uint64_t(view_desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ? view_desc.Buffer.FirstElement : view_desc.BufferEx.FirstElement) * stride;
            com_ptr<ID3D11Resource> resource;
            view->GetResource(&resource);
            com_ptr<ID3D11Buffer> buffer;
            if (!resource || FAILED(resource->QueryInterface(&buffer)))
               return nullptr;
            return gd.mv_constants.Latest(gd.mv_constants.Register(buffer.get()));
         };
         // The model's first node: t2[t1[nDrawIndex].nTransformStart], its object-to-world matrix
         if (const int32_t draw_index = draw_index_of(params); draw_index >= 0)
         {
            uint64_t commands_first_byte = 0;
            uint64_t nodes_first_byte = 0;
            const std::vector<uint8_t>* const commands = latest(resources[MODEL_RESOURCES_FIRST_SLOT].get(), DRAW_COMMAND_STRIDE, &commands_first_byte);
            const std::vector<uint8_t>* const nodes = latest(resources[MODEL_RESOURCES_FIRST_SLOT + 1].get(), NODE_STRIDE, &nodes_first_byte);
            const uint64_t command = commands_first_byte + uint64_t(draw_index) * DRAW_COMMAND_STRIDE + DRAW_COMMAND_TRANSFORM_START_OFFSET;
            if (commands && nodes && command + sizeof(uint32_t) <= commands->size())
            {
               uint32_t transform_start;
               std::memcpy(&transform_start, commands->data() + command, sizeof(transform_start));
               const uint64_t node = nodes_first_byte + uint64_t(transform_start) * NODE_STRIDE;
               if (node + NODE_STRIDE <= nodes->size())
               {
                  transform = PatchedDraws::ReadRowVectorTransform(nodes->data() + node);
                  has_transform = true;
               }
            }
         }
      }

      // The frame camera: the first world or model draw's RenderView, with a perspective (clip w, the projection's 4th column in row
      // vectors, depends on the view position)
      constexpr size_t camera_size = 32 * sizeof(float); // uProjectionMatrix, uModelViewMatrix
      if (!gd.camera && draw_camera && draw_camera->size() >= camera_size && std::ranges::contains(CAMERA_VERTEX_SHADERS, vertex_shader_hash))
      {
         const auto* const projection = reinterpret_cast<const float*>(draw_camera->data());
         if (std::abs(projection[3]) + std::abs(projection[7]) + std::abs(projection[11]) >= 0.5f)
         {
            gd.camera = draw_camera;
         }
#if DEVELOPMENT
         else
         {
            gd.mv_stats.flat_cameras++;
         }
#endif
      }
      // Another view's draws would take the wrong previous camera. The models' RenderView differs from the world's only in the
      // projection's clip z column (row vectors: elements 2, 6, 10, 14; their depth range), which motion vectors don't use, and by
      // rounding: a projection rebuilt for a nearer plane can be 1 ULP off in its y scale.
      const auto same_view = [&]()
      {
         if (draw_camera == gd.camera)
            return true;
         if (draw_camera->size() < camera_size)
            return false;
         const auto* const a = reinterpret_cast<const float*>(draw_camera->data());
         const auto* const b = reinterpret_cast<const float*>(gd.camera->data());
         for (size_t i = 0; i < camera_size / sizeof(float); i++)
         {
            if (i < 16 && i % 4 == 2)
               continue;
            if (!(std::abs(a[i] - b[i]) <= 1e-5f * (std::max)(1.f, std::abs(b[i]))))
               return false;
         }
         return true;
      };
      if (!gd.camera || !draw_camera || !same_view())
      {
#if DEVELOPMENT
         gd.mv_stats.other_view++;
#endif
         return false;
      }

      // An alpha blended draw blends its motion vector with what's under it: texels no opaque draw wrote still hold the fill's marker
      // (65504), which the blend would turn into a huge motion. They get their camera motion first (the depth is read: no target bound).
      // Opaque draws after it that write no motion vectors keep its camera motion, not their own depth's ("mv.stale_draws").
      if (alpha_blended && gd.mv_fill_pending && !std::exchange(gd.markers_filled, true))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         FillMotionVectors(native_device, native_device_context, device_data, /*masks*/ false);
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
      }

      // The second run's RenderView and DarkParams: last frame's camera (none on the first frame: the current one, zero motion), and a
      // matched model's DarkParams (else the current ones: camera motion only; NewSky and Star read theirs as inline constants)
      const std::vector<uint8_t>* uploads[std::size(MotionVectorPatches::previous_slots)] = {gd.previous_camera.get(), nullptr};
      // The second run's resources: the current ones, except a matched model's t1-t3, which are last frame's copies
      ID3D11ShaderResourceView* previous_resources[MotionVectorPatches::resource_slots] = {};
      for (UINT slot = 0; slot < MotionVectorPatches::resource_slots; slot++)
      {
         previous_resources[slot] = resources[slot].get();
      }
      if (model)
      {
         // Draw key: same mesh size, same shaders, same pass (an alpha blended layer of an opaque draw is another object list, or it would
         // shift the opaque ones' draw order). Not the buffers or their offsets: KEX moves meshes between its buffers every frame, so they
         // don't identify an object. Objects sharing the key are told apart by their first node's transform (a model's submeshes, sharing
         // it, by their draw order).
         const DrawDispatchData& draw_data = last_draw_dispatch_data;
         uint64_t key = 0;
         for (const uint64_t value : {uint64_t(vertex_shader_hash), uint64_t(original_shader_hashes.pixel_shaders[0]), uint64_t(draw_data.index_count), uint64_t(draw_data.vertex_count), uint64_t(alpha_blended)})
         {
            HashCombine(key, value);
         }
         const ThiefRemasteredGameDeviceData::MotionVectorObject* const nearest = gd.mv_objects.FindNearest(key, transform, [&](const auto& candidate)
            { return candidate.params && params && candidate.params->size() == params->size(); });
         // Farther than this (squared, world units) the nearest candidate is another copy of the mesh (e.g. one just culled in), not the
         // same object a frame later: a walking guard moves ~0.1 a frame, the closest copies are ~6 apart
         constexpr float max_match_distance = 2.f * 2.f;
         const ThiefRemasteredGameDeviceData::MotionVectorObject* const match = ((nearest && (!has_transform || PatchedDraws::TransformDistance(nearest->transform, transform) <= max_match_distance)) ? nearest : nullptr);
         // The match's views' copies, taken when last frame's scene closed
         bool matched = match != nullptr;
         ID3D11ShaderResourceView* previous_views[MODEL_RESOURCES_COUNT] = {};
         for (UINT i = 0; matched && i < MODEL_RESOURCES_COUNT; i++)
         {
            if (!match->resources[i])
               continue;
            const auto previous = gd.previous_resources.find(match->resources[i]);
            matched = previous != gd.previous_resources.end() && previous->second.copy_view && previous->second.copied_frame == cb_luma_global_settings.FrameIndex - 1;
            previous_views[i] = (matched ? previous->second.copy_view.get() : nullptr);
         }
         if (matched)
         {
            uploads[1] = match->params.get();
            for (UINT i = 0; i < MODEL_RESOURCES_COUNT; i++)
            {
               previous_resources[MODEL_RESOURCES_FIRST_SLOT + i] = previous_views[i];
            }
         }
#if DEVELOPMENT
         gd.mv_stats.matched += matched;
         gd.mv_stats.unmatched += !matched;
         gd.mv_stats.no_transform += !has_transform;
         if (g_mv_log_matches)
         {
            const std::string found = (nearest ? std::format("draw index {} at ({:.3f}, {:.3f}, {:.3f}), distance {:.5f}, {}", draw_index_of(nearest->params), nearest->transform[9], nearest->transform[10], nearest->transform[11], PatchedDraws::TransformDistance(nearest->transform, transform), !match ? "too far" : (matched ? "copies ok" : "copies missing")) : std::string("none"));
            reshade::log::message(reshade::log::level::info, std::format("[Thief Remastered MV] key {:016X} VS 0x{:08X} indices {} draw index {} transform {} at ({:.3f}, {:.3f}, {:.3f}) -> {}", key, vertex_shader_hash, draw_data.index_count, draw_index_of(params), has_transform, transform[9], transform[10], transform[11], found).c_str());
         }
#endif
         // Kept as drawn for the next frame, its views' buffers copied when the scene closes
         std::array<ID3D11ShaderResourceView*, MODEL_RESOURCES_COUNT> views = {};
         for (UINT i = 0; i < MODEL_RESOURCES_COUNT; i++)
         {
            views[i] = resources[MODEL_RESOURCES_FIRST_SLOT + i].get();
            if (!views[i])
               continue;
            auto& previous = gd.previous_resources[views[i]];
            if (!previous.game_view)
            {
               previous.game_view = resources[MODEL_RESOURCES_FIRST_SLOT + i];
            }
            previous.seen_frame = cb_luma_global_settings.FrameIndex;
         }
         gd.mv_objects.Push(key, {transform, params, views});
      }

      ID3D11Buffer* const current[] = {camera_buffer, params_buffer.get()};
      gd.mv_previous_constants.Bind(native_device, native_device_context, MotionVectorPatches::previous_slots, uploads, current, "Thief Remastered", gd.last_vertex_shader_info.read_sizes);
      BindJitter(native_device_context, &gd);
      native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, previous_resources);
      // Left bound after the draw (set directly, bypassing Core's state tracking): the game's next draws either bind their own targets
      // and shaders, are motion vector draws too, or unbind it ("UnbindLumaTargets")
      if (rtvs[MotionVectorPatches::target_slot] != gd.mv_rtv || rtvs[MotionVectorPatches::reactive_slot])
      {
         BindSceneTargets(native_device_context, rtvs, dsv, MotionVectorPatches::target_slot, gd.mv_rtv.get());
      }
      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &gd.bound_vertex_shader);
      PatchedDraws::BindPatchedShader(native_device_context, pixel_shader, &gd.bound_pixel_shader);

      draw();

      ID3D11ShaderResourceView* const null_resources[MotionVectorPatches::resource_slots] = {};
      native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, null_resources);
#if DEVELOPMENT
      gd.mv_stats.draws++;
      gd.mv_stats.alpha_draws += alpha_blended;
#endif
      return true;
   }

   // Jitter for the scene draws without motion vectors (patched vertex shader): every draw depth tested against the scene takes the same
   // jitter, or jittered and unjittered depths of the same surface fail each other's test. The blended draws into the scene color also
   // write FSR's and Luma TAA's masks. False if it can't (the draw runs untouched).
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
      // A blended draw that writes depth is a layer of a multipass material over the geometry it just drew (same indices, LESS_EQUAL:
      // the torch holders' ONE / ONE glow, the DEST_COLOR / SRC_COLOR detail passes): an opaque surface with its own motion vectors,
      // not reactive
      const auto writes_depth = [&]()
      {
         ID3D11DepthStencilState* const depth_state = gd.bound_states.DepthStencilState(native_device_context);
         if (!depth_state)
            return true; // The default state writes depth
         D3D11_DEPTH_STENCIL_DESC depth_desc;
         depth_state->GetDesc(&depth_desc);
         return depth_desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
      };
      std::optional<MotionVectorPatch::ReactiveMode> reactive_mode;
      if (IsReactiveMaskUsed(device_data) && gd.mask_target_rtv && cmd_list_data.pipeline_state_original_pixel_shader.handle != 0 && IsSceneColor(&gd, rtvs[0].get()) && !writes_depth())
      {
         ClassifyBoundBlend(native_device_context, &gd);
         reactive_mode = gd.reactive_mode;
      }
      ID3D11PixelShader* const mask_pixel_shader = (reactive_mode ? GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], uint8_t(PIXEL_SHADER_MASK + uint8_t(*reactive_mode))) : nullptr);
#if DEVELOPMENT
      gd.mv_stats.refused_ps += reactive_mode && !mask_pixel_shader;
#endif

      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &gd.bound_vertex_shader);
      BindJitter(native_device_context, &gd);
      if (mask_pixel_shader)
      {
         PatchedDraws::BindPatchedShader(native_device_context, mask_pixel_shader, &gd.bound_pixel_shader);
         if (rtvs[MotionVectorPatches::reactive_slot] != gd.mask_target_rtv || rtvs[MotionVectorPatches::target_slot])
         {
            BindSceneTargets(native_device_context, rtvs, dsv, MotionVectorPatches::reactive_slot, gd.mask_target_rtv.get());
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

   // Camera motion for the motion vector pixels no patched draw wrote, from the scene depth; and (with "masks", the scene's last fill)
   // the masks from what the blended draws wrote. The caller caches and restores the state, with no target bound (the depth is read).
   static void FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool masks)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.mv_fill_pending)
         return;
      if (masks)
      {
         gd.mv_fill_pending = false;
      }
      const bool write_masks = masks && IsReactiveMaskUsed(device_data) && gd.mask_target_srv && gd.reactive_mask_uav && gd.transparency_mask_uav;
      // Without masks to write, the scene's last fill has nothing left: the fill before its first alpha blended draw replaced every marker
      if (masks && gd.markers_filled && !write_masks)
         return;
      // Current clip space to the previous frame's: previous view projection * inverse(current), column vectors, in double
      Math::Matrix44D reprojection;
      reprojection.SetIdentity();
      if (gd.camera && gd.previous_camera)
      {
         Math::Matrix44D current = GetRowVectorViewProjection(*gd.camera).GetTransposed();
         current.Invert();
         reprojection = GetRowVectorViewProjection(*gd.previous_camera).GetTransposed() * current;
      }
      D3D11_TEXTURE2D_DESC mv_desc;
      gd.mv_texture->GetDesc(&mv_desc);
      const CB::MotionVectorFillConstants constants = {
         .reprojection = reprojection,
         // As the jitter buffer holds it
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
      ID3D11ShaderResourceView* const srvs[2] = {gd.scene_depth_srv.get(), (write_masks ? gd.mask_target_srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[3] = {gd.mv_uav.get(), (write_masks ? gd.reactive_mask_uav.get() : nullptr), (write_masks ? gd.transparency_mask_uav.get() : nullptr)};
      native_device_context->CSSetConstantBuffers(0, 1, &buffer);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
      native_device_context->CSSetShader(fill_cs, nullptr, 0);
      native_device_context->Dispatch((mv_desc.Width + 7) / 8, (mv_desc.Height + 7) / 8, 1);
      ID3D11UnorderedAccessView* const null_uavs[3] = {};
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(null_uavs)), null_uavs, nullptr);
      gd.mv_fill_frame = cb_luma_global_settings.FrameIndex;
      if (masks)
      {
         gd.masks_written = write_masks;
      }
   }

   // The upscaler on the jittered scene, its depth and motion vectors (DLAA: render = output); its output goes back into the scene,
   // sharpened by RCAS when that's on. False if it didn't draw (it then stays suppressed until picked again: SMAA takes over). The
   // caller caches and restores the state.
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      D3D11_TEXTURE2D_DESC scene_desc;
      gd.scene_color->GetDesc(&scene_desc);
      D3D11_TEXTURE2D_DESC output_desc = {};
      if (device_data.sr_output_color)
      {
         device_data.sr_output_color->GetDesc(&output_desc);
      }
      if (output_desc.Width != scene_desc.Width || output_desc.Height != scene_desc.Height)
      {
         device_data.sr_output_color.reset();
         gd.sr_output_srv.reset();
         output_desc = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R16G16B16A16_FLOAT, scene_desc.Width, scene_desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         if (SUCCEEDED(native_device->CreateTexture2D(&output_desc, nullptr, &device_data.sr_output_color)))
         {
            native_device->CreateShaderResourceView(device_data.sr_output_color.get(), nullptr, &gd.sr_output_srv);
         }
         gd.sr_output_recreated = true;
      }
      if (!device_data.sr_output_color || !gd.sr_output_srv)
      {
         device_data.sr_suppressed = true;
         return false;
      }

      // FSR needs the camera (DLSS ignores it)
      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(GetRowVectorViewProjection(*gd.camera).GetData(), /*row_vectors*/ true);
      bool drawn = false;
      {
         const SRDrawLock sr = LockSRForDraw(device_data);
         if (!sr.implementation)
            return false;
         const SR::SettingsData settings_data = {
            .output_width = scene_desc.Width,
            .output_height = scene_desc.Height,
            .render_width = scene_desc.Width,
            .render_height = scene_desc.Height,
            // The scene canvas before DarkCC: fp16, gamma encoded (1 = paper white), with the flames above 1
            .hdr = true,
            // The motion vectors are UV deltas, previous minus current
            .mvs_x_scale = float(scene_desc.Width),
            .mvs_y_scale = float(scene_desc.Height),
            .auto_exposure = sr.type != SR::Type::FSR,
            .render_preset = dlss_render_preset,
         };
         sr.implementation->UpdateSettings(sr.instance_data, native_device_context, settings_data);
         const SR::SuperResolutionImpl::DrawData draw_data = {
            .reset = device_data.force_reset_sr,
            .output_recreated = gd.sr_output_recreated,
            .output_color = device_data.sr_output_color.get(),
            .source_color = gd.scene_color.get(),
            .motion_vectors = gd.mv_texture.get(),
            .depth_buffer = gd.scene_depth.get(),
            .bias_mask = (gd.masks_written ? gd.reactive_mask.get() : nullptr),
            .transparency_alpha = (gd.masks_written ? gd.transparency_mask.get() : nullptr),
            .render_width = scene_desc.Width,
            .render_height = scene_desc.Height,
            // As applied (pixels, +y down)
            .jitter_x = gd.jitter[0],
            .jitter_y = gd.jitter[1],
            // FSR needs one on every frame
            .vert_fov = float(camera.vert_fov > 0.0 ? camera.vert_fov : (60.0 * M_PI / 180.0)),
            .near_plane = (camera.near_plane > 0.0 ? float(camera.near_plane) : SR::SuperResolutionImpl::DrawData{}.near_plane),
            .far_plane = (camera.near_plane > 0.0 ? float(camera.far_plane) : SR::SuperResolutionImpl::DrawData{}.far_plane),
         };
         drawn = sr.implementation->Draw(sr.instance_data, native_device_context, draw_data);
         // Back to SMAA until the upscaler is picked again
         device_data.sr_suppressed = !drawn;
         device_data.has_drawn_sr = drawn;
      }
      if (!drawn)
         return false;
      gd.sr_output_recreated = false;
      device_data.render_resolution = {float(scene_desc.Width), float(scene_desc.Height)};

      bool sharpened = false;
      if (g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data))
      {
         com_ptr<ID3D11Resource> rtv_resource;
         if (gd.scene_rtv)
         {
            gd.scene_rtv->GetResource(&rtv_resource);
         }
         if (rtv_resource.get() != gd.scene_color.get())
         {
            gd.scene_rtv.reset();
            const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R16G16B16A16_FLOAT);
            native_device->CreateRenderTargetView(gd.scene_color.get(), &rtv_desc, &gd.scene_rtv);
         }
         if (gd.scene_rtv)
         {
            DrawRCAS(native_device_context, device_data, gd.sr_output_srv.get(), gd.scene_rtv.get(), g_rcas_sharpness);
            sharpened = true;
         }
      }
      if (!sharpened)
      {
         native_device_context->CopySubresourceRegion(gd.scene_color.get(), 0, 0, 0, 0, device_data.sr_output_color.get(), 0, nullptr);
      }
      return true;
   }

   // The models' t1-t3 buffers this frame's motion vector draws read, copied for next frame's second runs once the scene's draws are done
   static void CopyPreviousResources(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ThiefRemasteredGameDeviceData* gd)
   {
      for (auto& [view, previous] : gd->previous_resources)
      {
         if (previous.seen_frame != cb_luma_global_settings.FrameIndex)
            continue;
         com_ptr<ID3D11Resource> resource;
         previous.game_view->GetResource(&resource);
         com_ptr<ID3D11Buffer> buffer;
         if (!resource || FAILED(resource->QueryInterface(&buffer)))
            continue;
         if (!previous.copy)
         {
            D3D11_BUFFER_DESC desc;
            buffer->GetDesc(&desc);
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags &= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
            D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
            previous.game_view->GetDesc(&view_desc);
            if (FAILED(native_device->CreateBuffer(&desc, nullptr, &previous.copy)) || FAILED(native_device->CreateShaderResourceView(previous.copy.get(), &view_desc, &previous.copy_view)))
            {
               previous.copy.reset();
               previous.copy_view.reset();
               continue;
            }
         }
         native_device_context->CopyResource(previous.copy.get(), buffer.get());
         previous.copied_frame = cb_luma_global_settings.FrameIndex;
      }
   }

   // Before the first pass reading the finished scene (immediate context): the camera motion fill, the upscaler, and the copies of
   // the models' resources for the next frame. The scene is closed after it: the HUD's model draws (the health shields) stay unjittered.
   static void CloseScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.scene_open = false;
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The depth may be bound as the depth target, the motion vectors and masks as render targets
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      if (gd.mv_texture)
      {
         FillMotionVectors(native_device, native_device_context, device_data, /*masks*/ true);
      }
      if (gd.sr_active && gd.camera && gd.mv_texture && gd.scene_depth && gd.scene_depth_frame == cb_luma_global_settings.FrameIndex && DrawUpscaler(native_device, native_device_context, device_data))
      {
#if DEVELOPMENT
         gd.mv_stats.sr_ran++;
#endif
      }
      CopyPreviousResources(native_device, native_device_context, &gd);
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

public:
   void OnInit(bool async) override
   {
      // The scene stays gamma encoded (1 = paper white) up to DarkCC's display map, pre-scaled by Game/UI paper white
      // (UI_DRAW_TYPE 2); the composition encodes scRGB.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // Scene and UI paper white sliders (the UI one needs UI_DRAW_TYPE >= 1 and no OS reference white)
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.Dithering = 1.f;
      // The videos bypass the scene: without AutoHDR they sit flat at paper white
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      // Game shaders use cbuffer slots 0-7 (offline scan of all 288 shipped blobs).
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Core registers the 6 SMAA passes and RCAS. SMAA predication: the scene depth -> R8 plane-deviation edge-ness
      native_shaders_definitions.emplace(DEPTH_EDGES_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_DepthEdges", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // The camera motion of the motion vector pixels no patched draw wrote, and the reactive masks
      native_shaders_definitions.emplace(MOTION_VECTOR_FILL_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // XeGTAO's passes and the SSAO Apply's pixel shader ("RunXeGTAO"); the two denoisers differ only by "XE_GTAO_FINAL_APPLY"
      shader_defines_data.append_range(std::vector<ShaderDefineData>{
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clipped reference)\n1 - HDR: C-infinity display map + MacLeod-Boynton hue emulation; SDR: rolloff to white from 0.8", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      });
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);
      native_shaders_definitions.emplace(XEGTAO_PREFILTER_DEPTHS_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(XEGTAO_MAIN_PASS_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "main_pass_cs"});
      native_shaders_definitions.emplace(GTVBAO_MAIN_PASS_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(XEGTAO_DENOISE_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "denoise_pass_cs", .defines_data = {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(XEGTAO_FINAL_DENOISE_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "denoise_pass_cs", .defines_data = {{"XE_GTAO_FINAL_APPLY", "1"}}});
      native_shaders_definitions.emplace(XEGTAO_APPLY_PS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_XeGTAO", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "apply_ps", .defines_data = {{"XE_GTAO_APPLY_PS", "1"}}});
      native_shaders_definitions.emplace(HUD_MODEL_PS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_HudModel", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // The texture readbacks' pack of an upgraded texture ("TextureReadback")
      native_shaders_definitions.emplace(READBACK_PACK_CS,
         ShaderDefinition{.file_name = "Luma_ThiefRemastered_ReadbackPack", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // SMAA T2x's passes in place of Core's blending weight and neighborhood blend PS, and its resolve (see "RunSMAA")
      native_shaders_definitions.emplace(SMAA_T2X_WEIGHTS_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SMAA_T2X_BLEND_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SMAA_T2X_RESOLVE_PS,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});

#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, {"mv_enable", &g_mv_enable}, {"mv_disable_jitter", &g_mv_disable_jitter}, {"mv_force_jitter", &g_mv_force_jitter}, {"mv_alpha_enable", &g_mv_alpha_enable}, {"mv_log_matches", &g_mv_log_matches}, {"sr_reactive_enable", &g_sr_reactive_enable},
         {"gtao_enable", &g_gtao_enable}, { "gtvbao_enable",
            &g_gtvbao_enable }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f},
         {"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.3f, 4.5f}, {"gtao_radius_override", &g_gtao_radius_override, 0.f, 10.f},
         {"gtao_thin_occluder_override", &g_gtao_thin_occluder_override, 0.f, 1.f}});
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, 0, 2}, {"gtao_debug_view", &g_gtao_debug_view, 0, 4}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.pred_mask", tex_pred), MCP_GAME_TEXTURE("smaa.rcas_input", tex_rcas_in), MCP_GAME_TEXTURE("smaa.output", tex_smaa_out), MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames[0].texture), MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames[1].texture), MCP_GAME_TEXTURE("scene.depth", scene_depth),
         MCP_GAME_TEXTURE("mv.velocity", mv_texture), MCP_GAME_TEXTURE("mv.reactive_target", mask_target), MCP_GAME_TEXTURE("mv.reactive", reactive_mask), MCP_GAME_TEXTURE("mv.transparency", transparency_mask),
         MCP_GAME_TEXTURE("sr.output", sr_output_srv), MCP_GAME_TEXTURE("gtao.depth_mips", gtao_depth_mips), MCP_GAME_TEXTURE("gtao.output", gtao_output), MCP_GAME_TEXTURE("gtao.normals", scene_normals)});
#endif
   }

   // A texture readback's copy of a texture we upgraded into its CPU read staging texture (see "TextureReadback"). Without the pack the
   // game reads the fp16 bytes (no overflow: "TextureReadback" keeps its rows at 4 bytes per pixel).
   bool OverrideCopyResource(ID3D11Device* native_device, DeviceData& device_data, uint64_t& dst_resource, uint64_t& src_resource) override
   {
      com_ptr<ID3D11Texture2D> staging;
      com_ptr<ID3D11Texture2D> source;
      if (FAILED(reinterpret_cast<ID3D11Resource*>(dst_resource)->QueryInterface(&staging)) || FAILED(reinterpret_cast<ID3D11Resource*>(src_resource)->QueryInterface(&source)))
         return false;
      D3D11_TEXTURE2D_DESC staging_desc;
      staging->GetDesc(&staging_desc);
      if (staging_desc.Usage != D3D11_USAGE_STAGING || (staging_desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) == 0)
         return false;
      reshade::api::format original_format;
      {
         const std::shared_lock lock(device_data.mutex);
         // A swapchain buffer holds scRGB, not the vanilla encoding: no pack (development builds list them with their original format)
         if (device_data.back_buffers.contains(src_resource))
            return false;
         original_format = MapFindOrDefaultValue(device_data.resource_upgrades.original_upgraded_resources_formats, src_resource, reshade::api::format::unknown);
      }
      // The pack writes R8G8B8A8_UNORM, the KEX targets' format
      if (original_format != reshade::api::format::r8g8b8a8_unorm && original_format != reshade::api::format::r8g8b8a8_typeless)
         return false;
      D3D11_TEXTURE2D_DESC source_desc;
      source->GetDesc(&source_desc);
      if (source_desc.Width != staging_desc.Width || source_desc.Height != staging_desc.Height || source_desc.MipLevels != 1 || source_desc.ArraySize != 1 || source_desc.SampleDesc.Count != 1 ||
          (staging_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && staging_desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS))
         return false;

      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      ID3D11ComputeShader* const pack_cs = FindShader(device_data.native_compute_shaders, READBACK_PACK_CS);
      if (!pack_cs)
         return false;
      // A copy to read from (the target may still be bound as a render target), and the packed texels, in the staging texture's
      // typeless group
      const CD3D11_TEXTURE2D_DESC copy_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, source_desc.Width, source_desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
      const CD3D11_TEXTURE2D_DESC packed_desc(DXGI_FORMAT_R16G16B16A16_UINT, source_desc.Width, source_desc.Height, 1, 1, D3D11_BIND_UNORDERED_ACCESS);
      com_ptr<ID3D11Texture2D> copy;
      com_ptr<ID3D11ShaderResourceView> copy_srv;
      com_ptr<ID3D11Texture2D> packed;
      com_ptr<ID3D11UnorderedAccessView> packed_uav;
      if (FAILED(native_device->CreateTexture2D(&copy_desc, nullptr, &copy)) || FAILED(native_device->CreateShaderResourceView(copy.get(), nullptr, &copy_srv)) ||
          FAILED(native_device->CreateTexture2D(&packed_desc, nullptr, &packed)) || FAILED(native_device->CreateUnorderedAccessView(packed.get(), nullptr, &packed_uav)))
         return false;

      // The readback's Map needs the immediate context, so it made the copy there too
      com_ptr<ID3D11DeviceContext> native_device_context;
      native_device->GetImmediateContext(&native_device_context);
      native_device_context->CopyResource(copy.get(), source.get());
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context.get(), device_data.uav_max_count);
      ID3D11ShaderResourceView* const cs_srv = copy_srv.get();
      ID3D11UnorderedAccessView* const cs_uav = packed_uav.get();
      native_device_context->CSSetUnorderedAccessViews(0, 1, &cs_uav, nullptr);
      native_device_context->CSSetShaderResources(0, 1, &cs_srv);
      native_device_context->CSSetShader(pack_cs, nullptr, 0);
      native_device_context->Dispatch(((source_desc.Width + 1) / 2 + 7) / 8, (source_desc.Height + 7) / 8, 1);
      compute_state.Restore(native_device_context.get());
      native_device_context->CopyResource(staging.get(), packed.get());
#if DEVELOPMENT
      reshade::log::message(reshade::log::level::info, std::format("Thief Remastered: packed a {}x{} readback", source_desc.Width, source_desc.Height).c_str());
#endif
      return true;
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      TextureReadback::Install();
      auto* const gd = new ThiefRemasteredGameDeviceData;
      device_data.game = gd;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      const auto& stats = gd->last_aa_stats;
      Mcp::RegisterCounters({{"aa.smaa_ran", &stats.smaa_ran}, {"aa.smaa_injected", &stats.smaa_injected}, {"aa.smaa_vanilla_fallback", &stats.smaa_vanilla_fallback}, {"aa.smaa_depth_missing", &stats.smaa_depth_missing}, { "aa.smaa_t2x_resolved",
                                &stats.smaa_t2x_resolved }},
         &device_data);
      const auto& ao_stats = gd->last_ao_stats;
      Mcp::RegisterCounters({{"ao.gtao_chains", &ao_stats.gtao_chains}, { "ao.vanilla_chains",
                                &ao_stats.vanilla_chains }},
         &device_data);
      Mcp::RegisterCounters({{ "ui.hidden_draws",
         &gd->last_ui_hidden_draws }},
         &device_data);
      const auto& mv_stats = gd->last_mv_stats;
      Mcp::RegisterCounters({{"mv.draws", &mv_stats.draws}, {"mv.alpha_draws", &mv_stats.alpha_draws}, {"mv.matched", &mv_stats.matched}, {"mv.unmatched", &mv_stats.unmatched}, {"mv.no_transform", &mv_stats.no_transform},
                               {"mv.jitter_draws", &mv_stats.jitter_draws}, {"mv.reactive_draws", &mv_stats.reactive_draws}, {"mv.refused_vs", &mv_stats.refused_vs}, {"mv.refused_ps", &mv_stats.refused_ps},
                               {"mv.other_view", &mv_stats.other_view}, {"mv.stale_draws", &mv_stats.stale_draws}, {"mv.flat_cameras", &mv_stats.flat_cameras}, {"mv.tiebreak_collisions", &mv_stats.tiebreak_collisions}, { "sr.ran",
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

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint32_t pixel_shader_hash = uint32_t(original_shader_hashes.pixel_shaders[0]);
      const bool dark_cc = original_shader_hashes.Contains(shader_hashes_DarkCC);
      // Before the scene's draws, which return early under an upscaler
      if (g_gtao_enable && pixel_shader_hash == DARK_WORLD_REP_PS && gd.scene_normals_frame != cb_luma_global_settings.FrameIndex)
      {
         CaptureSceneNormals(native_device, native_device_context, &gd);
      }
      // The scene closes, with the upscaler, before the first pass reading the finished scene (Luma's replacements included)
      if (gd.scene_open && cmd_list_data.is_primary && (pixel_shader_hash == DARK_BLOOM_PS || pixel_shader_hash == SMAA_EDGE_DETECTION_PS || dark_cc))
      {
         CloseScene(native_device, native_device_context, device_data);
      }
      // The scene's draws, on the immediate context, from its first draw on
      else if (gd.mv_active && (gd.scene_open || gd.scene_frame != cb_luma_global_settings.FrameIndex) && !is_custom_pass && cmd_list_data.is_primary && original_draw_dispatch_func && *original_draw_dispatch_func &&
               (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex)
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
               gd.mv_stats.stale_draws += gd.blend_opaque;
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
      // Every draw without a patched shader: the game's own, if the last patched draw's are still bound
      PatchedDraws::RestoreGameShader(native_device_context, &gd.bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &gd.bound_pixel_shader);

      // KEX's ASSAO: XeGTAO at its first pass, the rest of its chain skipped, and its Apply drawing XeGTAO's visibility
      if (pixel_shader_hash == SSAO_PREPARE_DEPTHS_PS)
      {
         if (g_gtao_enable && !is_custom_pass && cmd_list_data.is_primary && RunXeGTAO(native_device, native_device_context, device_data))
         {
            gd.gtao_chain = true;
#if DEVELOPMENT
            gd.ao_stats.gtao_chains++;
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
#if DEVELOPMENT
         gd.ao_stats.vanilla_chains++;
#endif
      }
      else if (gd.gtao_chain && std::ranges::contains(SSAO_SKIPPED_PS, pixel_shader_hash))
      {
         return DrawOrDispatchOverrideType::Skip;
      }
      else if (pixel_shader_hash == SSAO_APPLY_PS && std::exchange(gd.gtao_chain, false))
      {
         // The game's vertex shader, blend (multiply) and target, our pixel shader and visibility at t0. Skipped if our shader is gone
         // (a reload since "RunXeGTAO"): the game's AO arrays hold no AO this frame.
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         ID3D11PixelShader* const apply_ps = FindShader(device_data.native_pixel_shaders, XEGTAO_APPLY_PS);
         if (!apply_ps || !original_draw_dispatch_func || !*original_draw_dispatch_func)
            return DrawOrDispatchOverrideType::Skip;
         com_ptr<ID3D11PixelShader> game_ps;
         com_ptr<ID3D11ShaderResourceView> game_srv;
         native_device_context->PSGetShader(&game_ps, nullptr, nullptr);
         native_device_context->PSGetShaderResources(0, 1, &game_srv);
         ID3D11ShaderResourceView* const output_srv = gd.gtao_output_srv.get();
         native_device_context->PSSetShader(apply_ps, nullptr, 0);
         native_device_context->PSSetShaderResources(0, 1, &output_srv);
         (*original_draw_dispatch_func)();
         // The game may track its bindings as still bound
         ID3D11ShaderResourceView* const game_srv_raw = game_srv.get();
         native_device_context->PSSetShader(game_ps.get(), nullptr, 0);
         native_device_context->PSSetShaderResources(0, 1, &game_srv_raw);
         return DrawOrDispatchOverrideType::Replaced;
      }

      if (dark_cc)
      {
         device_data.has_drawn_main_post_processing = true;
         // With the game's antialiasing off (its SMAA blend didn't run Luma's this frame) and no upscaler: SMAA the scene (t0) into our
         // target, the same input the game's SMAA takes after the bloom chain, and compose from it
         com_ptr<ID3D11ShaderResourceView> scene_srv;
         if (g_smaa_enable && !device_data.has_drawn_sr && gd.smaa_frame != cb_luma_global_settings.FrameIndex && original_draw_dispatch_func)
         {
            native_device_context->PSGetShaderResources(0, 1, &scene_srv);
         }
         if (!scene_srv)
            return DrawOrDispatchOverrideType::None;
         const uint2 size = GetViewTextureSize(scene_srv.get());
         if (GetViewTextureSize(gd.tex_smaa_out_srv.get()) != size)
         {
            gd.ReleaseSMAAOutput();
            const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R16G16B16A16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
            if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &gd.tex_smaa_out)) || FAILED(native_device->CreateRenderTargetView(gd.tex_smaa_out.get(), nullptr, &gd.tex_smaa_out_rtv)) ||
                FAILED(native_device->CreateShaderResourceView(gd.tex_smaa_out.get(), nullptr, &gd.tex_smaa_out_srv)))
            {
               gd.ReleaseSMAAOutput();
               return DrawOrDispatchOverrideType::None;
            }
         }
         gd.smaa_out_frame = cb_luma_global_settings.FrameIndex;

         if (!RunSMAA(native_device, native_device_context, device_data, scene_srv.get(), gd.tex_smaa_out_rtv.get()))
            return DrawOrDispatchOverrideType::None;

         // Core binds the replaced DarkCC's Luma cbuffers only after this hook returns
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData);
         updated_cbuffers = true;
         ID3D11ShaderResourceView* const smaa_out_srv = gd.tex_smaa_out_srv.get();
         native_device_context->PSSetShaderResources(0, 1, &smaa_out_srv);
         (*original_draw_dispatch_func)();
         // The game may track t0 as still holding the scene
         ID3D11ShaderResourceView* const scene_srv_raw = scene_srv.get();
         native_device_context->PSSetShaderResources(0, 1, &scene_srv_raw);
#if DEVELOPMENT
         gd.aa_stats.smaa_injected++;
#endif
         return DrawOrDispatchOverrideType::Replaced;
      }

      if (shader_hashes_Video.Contains(pixel_shader_hash, reshade::api::shader_stage::pixel))
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         gd.video_target = nullptr;
         if (rtv)
         {
            rtv->GetResource(&gd.video_target);
         }
      }
      // Every other draw onto the swapchain is UI: the HUD (3D shields included), the RmlUi menus and text (UIV-HUI-1, 4, 5). Offscreen UI
      // targets still draw.
      else if (g_hide_ui && !is_custom_pass && cmd_list_data.is_primary && (stages & reshade::api::shader_stage::pixel) == reshade::api::shader_stage::pixel)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         com_ptr<ID3D11Resource> target;
         if (rtv)
         {
            rtv->GetResource(&target);
         }
         bool back_buffer = false;
         if (target)
         {
            const std::shared_lock lock(device_data.mutex);
            back_buffer = device_data.back_buffers.contains(reinterpret_cast<uint64_t>(target.get()));
         }
         if (back_buffer)
         {
            com_ptr<ID3D11ShaderResourceView> source_srv;
            native_device_context->PSGetShaderResources(0, 1, &source_srv);
            com_ptr<ID3D11Resource> source;
            if (source_srv)
            {
               source_srv->GetResource(&source);
            }
            if (!source || source.get() != gd.video_target.get())
            {
#if DEVELOPMENT
               gd.ui_hidden_draws++;
#endif
               return DrawOrDispatchOverrideType::Skip;
            }
         }
      }

      // The HUD's models, lit above 1 onto the fp16 back buffer (the 8 bit one clipped them): our copy of their pixel shader rolls them
      // off to 1. Told from the world's models by draw order, the hash is the same. Without our shader (a reload) the game's draws.
      if (pixel_shader_hash == DARK_MODEL_PS && device_data.has_drawn_main_post_processing && !is_custom_pass && cmd_list_data.is_primary && original_draw_dispatch_func && *original_draw_dispatch_func)
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (ID3D11PixelShader* const hud_model_ps = FindShader(device_data.native_pixel_shaders, HUD_MODEL_PS))
         {
            com_ptr<ID3D11PixelShader> game_ps;
            native_device_context->PSGetShader(&game_ps, nullptr, nullptr);
            native_device_context->PSSetShader(hud_model_ps, nullptr, 0);
            (*original_draw_dispatch_func)();
            // The game may track its shader as still bound
            native_device_context->PSSetShader(game_ps.get(), nullptr, 0);
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, "hud_rolloff");
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
      }

      switch (pixel_shader_hash)
      {
      case DARK_WORLD_REP_PS:
      {
         // Once a frame: "OpenScene" or this frame's first world draw may have taken it already
         if (!g_smaa_enable || gd.scene_depth_frame == cb_luma_global_settings.FrameIndex)
            break;
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
         CaptureSceneDepth(native_device, &gd, dsv.get());
         break;
      }
      // Skipped while Luma's SMAA can draw at the blend, or the upscaler drew. Then the game's blend reads the weights target it cleared:
      // a plain copy.
      case SMAA_EDGE_DETECTION_PS:
      case SMAA_BLENDING_WEIGHTS_PS:
      {
         if (device_data.has_drawn_sr)
            return DrawOrDispatchOverrideType::Skip;
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (g_smaa_enable && HasSMAAShaders(device_data))
            return DrawOrDispatchOverrideType::Skip;
         break;
      }
      case SMAA_NEIGHBORHOOD_BLENDING_PS:
      {
         // The upscaler antialiased the scene: the game's blend copies it (no weights)
         if (device_data.has_drawn_sr)
            break;
         com_ptr<ID3D11ShaderResourceView> scene_srv;
         com_ptr<ID3D11RenderTargetView> target_rtv;
         if (g_smaa_enable)
         {
            native_device_context->PSGetShaderResources(0, 1, &scene_srv);
            native_device_context->OMGetRenderTargets(1, &target_rtv, nullptr);
         }
         if (scene_srv && target_rtv && RunSMAA(native_device, native_device_context, device_data, scene_srv.get(), target_rtv.get()))
         {
#if DEVELOPMENT
            gd.aa_stats.smaa_ran++;
#endif
            return DrawOrDispatchOverrideType::Skip;
         }
#if DEVELOPMENT
         gd.aa_stats.smaa_vanilla_fallback++;
#endif
         break;
      }
      }
      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& gd = GetGameDeviceData(device_data);
#if DEVELOPMENT
      gd.last_aa_stats = std::exchange(gd.aa_stats, {});
      gd.last_ao_stats = std::exchange(gd.ao_stats, {});
      gd.last_mv_stats = std::exchange(gd.mv_stats, {});
      gd.last_ui_hidden_draws = std::exchange(gd.ui_hidden_draws, 0);
      // "mv_log_matches" logs from when it was set through one whole frame
      static bool log_matches_armed = false;
      if (g_mv_log_matches && std::exchange(log_matches_armed, !log_matches_armed))
      {
         g_mv_log_matches = false;
      }
#endif
      // A chain without its Apply doesn't carry over
      gd.gtao_chain = false;
      // A scene no post pass closed ends here, without the upscaler, but the models' copies for the next frame are still taken
      if (std::exchange(gd.scene_open, false))
      {
         com_ptr<ID3D11DeviceContext> native_device_context;
         native_device->GetImmediateContext(&native_device_context);
         CopyPreviousResources(native_device, native_device_context.get(), &gd);
      }
      // The upscaler's history restarts after any frame it didn't draw (menus, loading, just picked). It gets jitter only once it's ready.
      gd.sr_active = LatchSRFrame(device_data);
      gd.jitter = {};
      if ((gd.sr_active || g_mv_force_jitter) && !g_mv_disable_jitter)
      {
         const SRDrawLock sr = LockSRForDraw(device_data);
         if (g_mv_force_jitter || (sr.implementation && sr.implementation->IsReady(sr.instance_data)))
         {
            gd.jitter = GetSRJitter(device_data, sr.instance_data);
         }
      }
      // -1 at native resolution (0 with XeSS)
      SetTextureMipLodBias(nullptr, device_data, (gd.sr_active ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
      // SMAA T2x runs the motion vectors and jitter without an upscaler ("OpenScene" picks its phase)
      gd.t2x_phase = -1;
      const bool t2x_was_active = std::exchange(gd.t2x_active, g_smaa_enable && g_smaa_t2x && !gd.sr_active);
      const bool t2x_stopped = t2x_was_active && !gd.t2x_active;
      if (t2x_stopped)
      {
         gd.t2x_frames = {};
      }
      const bool mv_was_active = gd.mv_active.exchange(gd.sr_active || gd.t2x_active || g_mv_enable || g_mv_force_jitter);
      if (mv_was_active && !gd.mv_active)
      {
         // The copies stop following the uploads: a draw after the upscaler comes back must find none (zero motion) until its buffer is
         // uploaded again, not a stale one
         {
            const std::lock_guard lock(gd.mv_constants_mutex);
            gd.mv_constants.ReleaseUploads();
            gd.mv_constants.Restart();
         }
         gd.mv_objects.Reset();
         gd.camera.reset();
         gd.previous_camera.reset();
         gd.previous_resources.clear();
      }
      // None picked: Core freed its upscaler resources and output, ours go too (recreated when an upscaler is picked again), once SMAA
      // T2x doesn't use the motion vectors either
      if (device_data.sr_type == SR::Type::None && !gd.mv_active && (device_data.release_sr_resources.exchange(false) || t2x_stopped))
      {
         gd.ReleaseMotionVectorTargets();
         gd.mv_fill_buffer.reset();
         gd.jitter_buffer.reset();
         gd.bound_states.jitter_bound = false;
         gd.mv_previous_constants = {};
         gd.sr_output_srv.reset();
         gd.scene_rtv.reset();
         gd.scene_color.reset();
      }
      // DLSS, XeSS or none picked: no reader of the masks (recreated when FSR or Luma TAA is picked again)
      if (gd.mask_target && !IsReactiveMaskUsed(device_data))
      {
         gd.ReleaseMasks();
      }
      // The models' views no draw bound this frame or the last, and the pooled constant copies nobody holds anymore
      std::erase_if(gd.previous_resources, [](const auto& entry)
         {
            const auto& [view, previous] = entry;
            return cb_luma_global_settings.FrameIndex - previous.seen_frame > 1; });
      {
         const std::lock_guard lock(gd.mv_constants_mutex);
         gd.mv_constants.TrimPool(gd.mv_active);
      }
#if DEVELOPMENT
      // "mv_debug_view" through Core's debug draw: the motion vector target (absolute values in pixels), or the reactive mask
      ID3D11Texture2D* const debug_texture = (g_mv_debug_view == 1 ? gd.mv_texture.get() : (g_mv_debug_view == 2 ? gd.reactive_mask.get() : nullptr));
      if (debug_texture)
      {
         D3D11_TEXTURE2D_DESC desc;
         debug_texture->GetDesc(&desc);
         debug_draw_auto_clear_texture = false;
         if (g_mv_debug_view == 1)
         {
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace;
            debug_draw_options &= ~(uint32_t)DebugDrawTextureOptionsMask::RedOnly;
         }
         else
         {
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
         }
         device_data.debug_draw_texture = debug_texture;
         device_data.debug_draw_texture_format = desc.Format;
         device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
      }
      else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == gd.mv_texture.get() || device_data.debug_draw_texture.get() == gd.reactive_mask.get()))
      {
         device_data.debug_draw_texture = nullptr;
      }
#endif
      // SMAA's resources go once it stops running (turned off, or replaced by the upscaler), the RCAS input once sharpening is off
      const bool smaa_idle = cb_luma_global_settings.FrameIndex - gd.smaa_frame > IDLE_RELEASE_FRAMES;
      if (gd.tex_rcas_in && (smaa_idle || g_rcas_sharpness <= 0.f))
      {
         gd.ReleaseRCASInput();
      }
      // Unused while the game's antialiasing is on
      if (gd.tex_smaa_out && cb_luma_global_settings.FrameIndex - gd.smaa_out_frame > IDLE_RELEASE_FRAMES)
      {
         gd.ReleaseSMAAOutput();
      }
      // The scene depth (the game's texture, re-taken every frame SMAA is on) stays: releasing it would recreate its view every frame
      if (gd.cb_smaa_metrics && smaa_idle)
      {
         gd.cb_smaa_metrics.reset();
         gd.cb_pred.reset();
         gd.ReleasePredication();
         gd.t2x_frames = {};
         ReleaseSMAAIntermediates(device_data);
      }
      // XeGTAO's scratch goes once it stops running (turned off, or the game's ambient occlusion off), the normals' view once it's off
      if (gd.gtao_output && cb_luma_global_settings.FrameIndex - gd.gtao_frame > IDLE_RELEASE_FRAMES)
      {
         gd.ReleaseGTAOScratch();
      }
      if (!g_gtao_enable && gd.scene_normals)
      {
         gd.scene_normals.reset();
         gd.scene_normals_srv.reset();
      }
   }

   // Once per DLL load, after "CoreMain" registered the add-on: "OnInit" can run more than once, and a second registration of the same
   // callback would run it twice per event
   static void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MotionVectorPatches::target_slot, MotionVectorPatches::reactive_slot, false, true>);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates>);
      reshade::register_event<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates>);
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
   }

   void LoadConfigs() override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "GTAOEnable", g_gtao_enable);
      reshade::get_config_value(nullptr, NAME, "GTVBAOEnable", g_gtvbao_enable);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;

      ImGui::SeparatorText("Anti-Aliasing");
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept
      const bool sr_active = GetGameDeviceData(device_data).sr_active;
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's SMAA with Luma's (works with the game's Antialiasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable && !sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

      ImGui::SeparatorText("Ambient Occlusion");
      DrawSettingCheckbox("XeGTAO Enable", "GTAOEnable", &g_gtao_enable, true, "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires the game's Ambient Occlusion at any level but Off in its video settings).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT || TEST
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Primary darkness dial (higher = darker AO).");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 10.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("0 = the game's EffectRadius (r_ao_effectRadius); > 0 overrides it, in the same view depth units.");
      }
      ImGui::SliderFloat("GTAO Thin Occluder Compensation", &g_gtao_thin_occluder_override, 0.f, 1.f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("0 = the shader's THIN_OCCLUDER_COMPENSATION (0); > 0 overrides it (Intel: 0-0.7). Higher = samples behind the center\nstop occluding sooner: thin occluders darken what is behind them less.");
      }
#if DEVELOPMENT
      ImGui::Combo("GTAO Debug View", &g_gtao_debug_view, "Off\0Depth gradient\0Normals\0AO x8\0Edges\0");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Draws diagnostics through the game's SSAO apply (multiplied into the scene). Depth gradient flat or blocky = wrong input;\nNormals: camera-facing surfaces bright, black everywhere = NORMAL_Z_SIGN inverted; AO x8 = spot broad over-occlusion.");
      }
#endif
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");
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
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/XeSS/Luma TAA)");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler. The image must not change; the debug view is\nblack with a static camera and lights up only what moves. ReShade.log: patched/refused shaders. Not saved.");
      }
      ImGui::Combo("MV Debug View", &g_mv_debug_view, "Off\0Motion vectors\0Reactive mask\0");
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      ImGui::Checkbox("MV Disable Jitter", &g_mv_disable_jitter);
      ImGui::Checkbox("MV Alpha Blended", &g_mv_alpha_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Alpha blended scene draws write their own motion vectors, weighted by their alpha (else they keep what's behind them).");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      const auto& stats = GetGameDeviceData(device_data).last_mv_stats;
      ImGui::Text("Last frame: %u motion vector draws (%u alpha blended, %u matched, %u unmatched, %u other view, %u stale), %u jitter draws (%u reactive), refused %u VS / %u PS", stats.draws, stats.alpha_draws, stats.matched, stats.unmatched,
         stats.other_view, stats.stale_draws, stats.jitter_draws, stats.reactive_draws, stats.refused_vs, stats.refused_ps);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Thief: The Dark Project Remastered\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, improves SMAA anti-aliasing and replaces the ambient occlusion with XeGTAO or GT-VBAO.\n"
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
                  "\nMacLeod-Boynton hue emulation (RenoDX)"
                  "\nSMAA (Iryoku)"
                  "\nAMD FidelityFX (RCAS + FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS"
                  "\nXeGTAO (Intel)"
                  "\nGT-VBAO (Mirko Salm)");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Thief: The Dark Project Remastered Luma mod", "", 1);

      // The scene RT and the 1080p bloom chain upgrade to fp16 cleanly.
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_unorm,
         reshade::api::format::r8g8b8a8_unorm_srgb,
         reshade::api::format::r8g8b8a8_typeless,
         reshade::api::format::b8g8r8a8_unorm,
         reshade::api::format::b8g8r8a8_unorm_srgb,
         reshade::api::format::b8g8r8a8_typeless,
         reshade::api::format::r10g10b10a2_unorm,
         reshade::api::format::r10g10b10a2_typeless,
         reshade::api::format::r11g11b10_float,
      };
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio;
      enable_samplers_upgrade = true; // For the upscaler's mip bias (see "OnPresent")

#if DEVELOPMENT
      // Offline CRC32 of the KSDR blobs in base.kpf (progs/hlsl), unconfirmed at runtime.
      forced_shader_names.emplace(DARK_CC_COPY_PS, "DarkCC Copy");
      forced_shader_names.emplace(DARK_CC_BLOOM_PS, "DarkCC Bloom");
      forced_shader_names.emplace(DARK_CC_GAMMA_PS, "DarkCC Gamma");
      forced_shader_names.emplace(DARK_CC_BLOOM_GAMMA_PS, "DarkCC Bloom Gamma");
      forced_shader_names.emplace(DARK_BLOOM_PS, "DarkBloom");
      forced_shader_names.emplace(std::stoul("3283E5C2", nullptr, 16), "DarkGaussian");
      forced_shader_names.emplace(std::stoul("2C0D3D0F", nullptr, 16), "KEX Color Correction");
      forced_shader_names.emplace(std::stoul("7B7D5B33", nullptr, 16), "FXAA");
      forced_shader_names.emplace(std::stoul("AA03D4BE", nullptr, 16), "FXAA Fast");
      forced_shader_names.emplace(SMAA_EDGE_DETECTION_PS, "SMAA Edge Detection");
      forced_shader_names.emplace(SMAA_BLENDING_WEIGHTS_PS, "SMAA Blend Weights");
      forced_shader_names.emplace(SMAA_NEIGHBORHOOD_BLENDING_PS, "SMAA Neighborhood Blending");
      forced_shader_names.emplace(SSAO_APPLY_PS, "SSAO Apply");
      forced_shader_names.emplace(SSAO_PREPARE_DEPTHS_PS, "SSAO Prepare Depths");
      forced_shader_names.emplace(std::stoul("4926DCFE", nullptr, 16), "Velocity Pack");
#endif

      game = new ThiefTheDarkProjectRemastered();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      ThiefTheDarkProjectRemastered::UnregisterEvents();
      TextureReadback::Uninstall();
   }

   // FALSE when the add-on didn't register with ReShade: then no events either
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      ThiefTheDarkProjectRemastered::RegisterEvents();
   }

   return TRUE;
}
